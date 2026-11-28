#include <algorithm>
#include <chrono>
#include <format>
#include <thread>
#include "agentlib/ai_agent.h"
#include "agentlib/background_task_manager.h"
#include "agentlib/file_health_utils.h"
#include "codemap_utils.h"
#include "config_manager.h"
#include "crashdump_manager.h"
#include "fs_compile_file.h"
#include "fs_utils.h"
#include "tools/terminal_command_runner.h"

namespace tools
{

fs_compile_file_tool::fs_compile_file_tool(fs_compile_file_args args, std::string safe_path)
    : args_(std::move(args)), safe_path_(std::move(safe_path))
{
	interaction_ = std::make_shared<agentlib::interaction_terminal>("Compile File", "Compiling " + safe_path_ + "...");
}

std::shared_ptr<agentlib::agent_interaction> fs_compile_file_tool::get_interaction() const
{
	return interaction_;
}

bool fs_compile_file_tool::validate_runtime(const agentlib::tool_context & /*ctx*/, std::string & /*out_error*/) const
{
	return true;
}

std::string fs_compile_file_tool::execute(agentlib::tool_context &ctx)
{
	if (ctx.doc_provider) {
		ctx.doc_provider->save_all_documents();
	}

	std::string build_dir = config_manager::get_instance().get_build_directory();
	std::string cmd = fs_utils::get_compile_command_for_file(safe_path_, build_dir);

	if (cmd.empty()) {
		return "Error: Cannot find compile command for this file in compile_commands.json.";
	}

	cmd = "export LC_ALL=C.UTF-8 LANG=C.UTF-8 && " + cmd;

	bool wait_is_default = (args_.wait_sec < 0);
	int wait_sec = wait_is_default ? ctx.default_wait_sec() : std::clamp(args_.wait_sec, 0, 120);
	if (ctx.active_agent && !ctx.active_agent->is_mutation_possible()) {
		wait_sec = -1;
	}

	std::string safe_path = safe_path_;
	std::string workspace_dir = ctx.fs_security.get_working_directory().string();
	std::string notes = agentlib::get_all_file_health_attribution_notes(ctx);
	auto interaction = interaction_;
	auto trigger_ui_update = ctx.trigger_ui_update;
	int timeout = args_.timeout_sec;
	bool in_testsuite = (std::getenv("TURBOSTAR_IN_TESTSUITE") != nullptr);

	auto task_res = agentlib::background_task_manager::get_instance().run_with_wait(
	    "build", "fs_compile_file", safe_path, wait_sec, wait_is_default, ctx,
	    [cmd, safe_path, workspace_dir, notes, interaction, trigger_ui_update, timeout, in_testsuite, wait_sec](
		agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
		    handle.set_stage(std::format("Compiling {}", safe_path));
		    if (in_testsuite) {
			    if (wait_sec == 0) {
				    std::this_thread::sleep_for(std::chrono::milliseconds(50));
			    }
			    std::string formatted =
				std::format("NOTE: Single-file compilation only checks syntax and does not link or build the project binary. "
					    "To update the executable, use fs_compile_project.\n\n```bash\n$ {}\nMock compile output\n```",
					    cmd);
			    out_result = fs_utils::wrap_prompt_untrusted_data_tag("fs_compile_file_output", formatted);
			    out_summary = "Syntax check succeeded";
			    return true;
		    }

		    terminal_command_runner runner(interaction, trigger_ui_update);
		    runner.set_enable_crash_catcher(true);
		    runner.set_timeout(timeout);
		    runner.set_project_dir(workspace_dir);
		    runner.set_cancel_check([&handle]() { return handle.is_cancelled(); });

		    size_t crashes_before = crashdump_manager::get_instance().get_crashdumps().size();
		    int exit_code = runner.execute(cmd);

		    std::string output = runner.get_final_output();
		    runner.get_new_crashdumps(); // Trigger refresh in the runner to update the manager
		    size_t crashes_after = crashdump_manager::get_instance().get_crashdumps().size();

		    if (crashes_after > crashes_before) {
			    output += crashdump_manager::format_crash_notification(crashes_after - crashes_before);
		    }

		    output = augment_compiler_output_with_codemap(output, nullptr, 3);
		    if (output.length() > 10000) {
			    output = output.substr(output.length() - 10000);
			    output = "\n...[output truncated due to length]...\n" + output;
		    }

		    if (!notes.empty()) {
			    output += notes;
		    }

		    std::string final_formatted = std::format(
			"NOTE: Single-file compilation only checks syntax and does not link or build the project binary. To update the "
			"executable, use fs_compile_project.\n\n```bash\n$ {}\n{}\n```",
			cmd, output);
		    out_result = fs_utils::wrap_prompt_untrusted_data_tag("fs_compile_file_output", final_formatted);
		    out_summary = (exit_code == 0) ? "Syntax check succeeded" : std::format("Syntax check failed (exit {})", exit_code);
		    return exit_code == 0;
	    });

	return task_res.completed ? task_res.output : task_res.status_text;
}

} // namespace tools
