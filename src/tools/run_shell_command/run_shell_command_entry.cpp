#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include "agentlib/ai_agent.h"
#include "agentlib/background_task_manager.h"
#include "agentlib/tool_context.h"
#include "config_manager.h"
#include "fs_utils.h"
#include "tools/terminal_command_runner.h"
#include "run_shell_command.h"

namespace tools
{

// In-memory session permission manager
static std::mutex g_perms_mutex;
static std::unordered_map<std::string, char> g_command_perms; // 'A' = always allow, 'D' = deny always

/*
 * g_log_mutex protects the append-only command log file writes. The run_shell_command
 * tool can be invoked concurrently (async worker thread + multiple agents), so all appends
 * must be serialized to avoid interleaved/corrupt records and to make the shared
 * std::localtime buffer access thread-safe.
 */
static std::mutex g_log_mutex;

// Returns the path of the dedicated, append-only shell-command log file. Commands are
// logged here (when cfg.is_log_shell_commands() is enabled) so that over time we can
// build a corpus for the "you could have used <tool>" hint analysis.
static std::filesystem::path get_shell_command_log_path()
{
	const char *home = std::getenv("HOME");
	std::filesystem::path base = home ? std::filesystem::path(home) / ".cache" / "turbostar"
					: std::filesystem::path(".cache") / "turbostar";
	std::error_code ec;
	std::filesystem::create_directories(base, ec); // best-effort; ignore errors
	return base / "shell_commands.log";
}

// Escapes a value for the tab-separated, one-record-per-line log: tabs, newlines,
// carriage returns, and backslashes are replaced with backslash escapes so a multi-line
// command or a cwd containing these characters cannot break the record format or forge
// extra records.
static std::string escape_log_field(const std::string &value)
{
	std::string escaped;
	escaped.reserve(value.size() + 8);
	for (char c : value) {
		switch (c) {
		case '\\': escaped += "\\\\"; break;
		case '\t': escaped += "\\t"; break;
		case '\n': escaped += "\\n"; break;
		case '\r': escaped += "\\r"; break;
		default: escaped += c; break;
		}
	}
	return escaped;
}

// Appends a single executed-command record (tab-separated) to the command log file.
// Columns: date-time | approval label | working directory | command.
// All fields are escaped so the corpus the "you could have used <tool>" analysis builds
// stays well-formed. This is a best-effort telemetry side effect and must never throw: it
// runs on the already-approved path, so any failure here must not abort the real command.
static void append_command_to_log(const std::string &approval_label, const std::string &command)
{
	std::lock_guard<std::mutex> lock(g_log_mutex);

	const std::time_t now = std::time(nullptr);
	char time_buf[32];
	if (const std::tm *tm_ptr = std::localtime(&now); tm_ptr != nullptr) {
		std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", tm_ptr);
	} else {
		std::snprintf(time_buf, sizeof(time_buf), "unknown");
	}

	// current_path() can throw if the CWD was deleted; never let a logging side effect
	// fail an approved command.
	std::error_code ec;
	std::filesystem::path cwd = std::filesystem::current_path(ec);
	std::string cwd_str = ec ? std::string("(unknown)") : cwd.string();

	std::ofstream log(get_shell_command_log_path(), std::ios::app);
	if (!log.is_open()) {
		return;
	}
	log << time_buf << '\t' << escape_log_field(approval_label) << '\t' << escape_log_field(cwd_str) << '\t'
	    << escape_log_field(command) << '\n';
}

run_shell_command_tool::run_shell_command_tool(run_shell_command_args args) : args_(std::move(args))
{
	interaction_ = std::make_shared<agentlib::interaction_terminal>("Shell Command", "Executing...");
}

std::shared_ptr<agentlib::agent_interaction> run_shell_command_tool::get_interaction() const
{
	return interaction_;
}

bool run_shell_command_tool::validate_runtime(const agentlib::tool_context & /*ctx*/, std::string & /*out_error*/) const
{
	return true;
}

std::string run_shell_command_tool::execute(agentlib::tool_context &ctx)
{
	if (ctx.doc_provider) {
		ctx.doc_provider->save_all_documents();
	}

	char rule = '?';
	{
		std::lock_guard<std::mutex> lock(g_perms_mutex);
		auto it = g_command_perms.find(args_.command);
		if (it != g_command_perms.end()) {
			rule = it->second;
		}
	}

	if (rule == 'D') {
		return "Error: Permission denied by user to run this command (Blacklisted).";
	}

	// Measure how long the user takes to approve, so we can report it back to the LLM.
	// We only time an actual prompt; a pre-approved ("Always") command skips the prompt.
	std::string approval_label = "pre-approved";
	std::string approval_note;
	if (rule != 'A') {
		if (!ctx.queue) {
			return "Error: No event queue available to prompt the user for permission.";
		}

		auto promise = std::make_shared<std::promise<std::string>>();
		auto future = promise->get_future();

		editor_event ev;
		ev.type = event_type::prompt_user;
		ev.payload = "Agent wants to execute the following shell command:\n\n" + args_.command + "\n\nAllow execution?";
		ev.prompt_options = {"Once", "Always", "Deny Always", "Deny"};
		ev.prompt_promise = promise;

		const auto t0 = std::chrono::steady_clock::now();
		ctx.queue->push(ev);

		std::string response;
		try {
			response = future.get();
		} catch (const std::exception &e) {
			return std::string("Error: Failed to get user response - ") + e.what();
		}
		const auto t1 = std::chrono::steady_clock::now();
		const double approve_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

		if (response == "Deny") {
			return "Error: Permission denied by user for this request.";
		} else if (response == "Deny Always") {
			std::lock_guard<std::mutex> lock(g_perms_mutex);
			g_command_perms[args_.command] = 'D';
			return "Error: Permission denied by user (Blacklisted).";
		} else if (response == "Always") {
			std::lock_guard<std::mutex> lock(g_perms_mutex);
			g_command_perms[args_.command] = 'A';
			approval_label = "approved";
		} else if (response != "Once") {
			return "Error: Unknown response from user.";
		} else {
			approval_label = "approved";
		}

		// Report approval latency back to the LLM so it learns how disruptive a
		// run_shell_command approval round-trip is (encouraging use of direct tools).
		approval_note = std::format(" (approved by user in {:.1f}s)", approve_ms / 1000.0);
	}

	// Permission granted
	if (config_manager::get_instance().is_log_shell_commands()) {
		append_command_to_log(approval_label, args_.command);
	}

	auto runner = std::make_shared<terminal_command_runner>(interaction_, ctx.trigger_ui_update);
	runner->apply_strict_agent_profile();
	if (config_manager::get_instance().is_allow_code_execution_network()) {
		runner->set_network_access(true);
	}
	runner->set_allow_display(config_manager::get_instance().is_shell_display_access());
	runner->set_enable_crash_catcher(true);
	runner->set_project_dir(ctx.fs_security.get_working_directory().string());
	runner->set_timeout(args_.timeout_sec);

	bool wait_is_default = (args_.wait_sec < 0);
	int wait_sec = wait_is_default ? ctx.default_wait_sec() : std::clamp(args_.wait_sec, 0, 120);
	if (ctx.active_agent && !ctx.active_agent->is_mutation_possible()) {
		wait_sec = -1;
	}

	std::string cmd = args_.command;
	std::string target_summary = cmd.size() > 60 ? cmd.substr(0, 60) + "..." : cmd;
	auto interaction = interaction_;
	auto trigger_ui_update = ctx.trigger_ui_update;

	auto task_res = agentlib::background_task_manager::get_instance().run_with_wait(
	    "cmd", "run_shell_command", target_summary, wait_sec, wait_is_default, ctx,
	    [runner, cmd, interaction, trigger_ui_update, approval_note](
		agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
		    handle.set_stage("Running shell command");
		    runner->set_cancel_check([&handle]() { return handle.is_cancelled(); });
		    runner->set_line_callback([&handle](std::string_view line) {
			    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
				    line.remove_prefix(1);
			    }
			    if (!line.empty()) {
				    handle.set_stage(line.size() > 60 ? line.substr(0, 60) : line);
			    }
		    });

		    // Execute directly: command_runner automatically escapes and wraps it via systemd-run ... -- bash -c '...'
		    int exit_code = runner->execute(cmd);

		    std::string output = runner->get_final_output();
		    if (output.empty()) {
			    output = "Command finished successfully with no output.";
			    if (interaction) {
				    interaction->set_text(output);
				    if (trigger_ui_update) {
					    trigger_ui_update();
				    }
			    }
		    }

		    // Cap output at 20,000 characters to protect context window
		    if (output.length() > 20000) {
			    output = output.substr(output.length() - 20000);
			    output = "\n...[output truncated due to length]...\n" + output;
		    }

		    out_result = fs_utils::wrap_prompt_untrusted_data_tag("shell_output", output) + approval_note;
		    out_summary = (exit_code == 0) ? "Command succeeded" : std::format("Command exited {}", exit_code);
		    return exit_code == 0;
	    });

	if (task_res.completed) {
		return task_res.output;
	}
	return approval_note.empty() ? task_res.status_text : (task_res.status_text + approval_note);
}

} // namespace tools