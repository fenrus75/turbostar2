#include <algorithm>
#include <format>
#include <sstream>
#include "agentlib/ai_agent.h"
#include "agentlib/background_task_manager.h"
#include "agentlib/file_health_utils.h"
#include "build_error_manager.h"
#include "codemap_utils.h"
#include "config_manager.h"
#include "crashdump_manager.h"
#include "event_logger.h"
#include "fs_utils.h"
#include "tools/fs_compile_project/fs_compile_project.h"
#include "tools/output_filter.h"
#include "tools/terminal_command_runner.h"

namespace tools
{

fs_compile_project_tool::fs_compile_project_tool(fs_compile_project_args args) : args_(std::move(args))
{
	interaction_ = std::make_shared<agentlib::interaction_terminal>("Compilation", "Compiling project...");
}

std::shared_ptr<agentlib::agent_interaction> fs_compile_project_tool::get_interaction() const
{
	return interaction_;
}

bool fs_compile_project_tool::validate_runtime(const agentlib::tool_context & /*ctx*/, std::string & /*out_error*/) const
{
	return true;
}

std::string fs_compile_project_tool::execute(agentlib::tool_context &ctx)
{
	if (ctx.doc_provider) {
		ctx.doc_provider->save_all_documents();
	}

	std::string build_system = config_manager::get_instance().get_build_system();
	std::string build_dir;
	if (!args_.build_dir.empty()) {
		build_dir = project_manager::get_instance().resolve_build_dir(args_.build_dir);
		if (build_dir.empty()) {
			build_dir = args_.build_dir;
		}
	} else {
		build_dir = config_manager::get_instance().get_build_directory();
		if (build_dir.empty()) {
			build_dir = project_manager::get_instance().resolve_build_dir();
		}
	}
	bool clean = args_.clean;

	bool wait_is_default = (args_.wait_sec < 0);
	int wait_sec = wait_is_default ? ctx.default_wait_sec() : std::clamp(args_.wait_sec, 0, 120);
	if (ctx.active_agent && !ctx.active_agent->is_mutation_possible()) {
		wait_sec = -1;
	}

	std::weak_ptr<agentlib::ai_agent> weak_agent;
	if (ctx.active_agent) {
		weak_agent = ctx.active_agent->shared_from_this();
	}
	std::string attribution_notes = agentlib::get_all_file_health_attribution_notes(ctx);
	std::string workspace_dir = ctx.fs_security.get_working_directory().string();
	std::string target_summary = clean ? std::format("{} (clean)", build_dir) : build_dir;
	auto interaction = interaction_;
	auto trigger_ui_update = ctx.trigger_ui_update;
	int timeout = args_.timeout_sec;

	auto task_res = agentlib::background_task_manager::get_instance().run_with_wait(
	    "build", "fs_compile_project", target_summary, wait_sec, wait_is_default, ctx,
	    [build_system, build_dir, clean, workspace_dir, timeout, interaction, trigger_ui_update, weak_agent, attribution_notes](
		agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
		    const size_t jobs = handle.allocated_workers();
		    std::string cmd;
		    if (build_system == "meson") {
			    cmd = std::format("meson compile -j {} -C {}", jobs, build_dir);
			    if (clean) {
				    cmd = std::format("ninja -C {} clean && {}", build_dir, cmd);
			    }
		    } else if (build_system == "cmake") {
			    cmd = std::format("cmake --build {} -j {}", build_dir, jobs);
			    if (clean) {
				    cmd = std::format("cmake --build {} --target clean && {}", build_dir, cmd);
			    }
		    } else if (build_system == "make") {
			    cmd = std::format("make -j {} -C {}", jobs, build_dir);
			    if (clean) {
				    cmd = std::format("make -C {} clean && {}", build_dir, cmd);
			    }
		    } else {
			    cmd = build_system + " " + build_dir; // Fallback
		    }
		    cmd = "export LC_ALL=C.UTF-8 LANG=C.UTF-8 && " + cmd;

		    handle.set_stage("Building project");
		    terminal_command_runner runner(interaction, trigger_ui_update);
		    runner.set_enable_crash_catcher(true);
		    runner.set_timeout(timeout);
		    runner.set_project_dir(workspace_dir);
		    runner.set_cancel_check([&handle]() { return handle.is_cancelled(); });
		    runner.set_line_callback([&handle](std::string_view line) {
			    int cur = 0;
			    int tot = 0;
			    std::string stage;
			    if (parse_ninja_progress_line(line, cur, tot, stage)) {
				    handle.set_progress(cur, tot, stage);
			    }
		    });

		    size_t crashes_before = crashdump_manager::get_instance().get_crashdumps().size();
		    int exit_code = runner.execute(cmd);

		    std::string output = runner.get_final_output();
		    build_error_manager::get_instance().set_last_raw_build_output(output);
		    runner.get_new_crashdumps(); // Trigger refresh in the runner to update the manager
		    size_t crashes_after = crashdump_manager::get_instance().get_crashdumps().size();

		    if (exit_code != 0 && !attribution_notes.empty()) {
			    output += attribution_notes;
		    }

		    // Apply output filters to summarize/prune execution logs proactively
		    std::vector<std::shared_ptr<output_filter>> filters;
		    filters.push_back(std::make_shared<meson_compile_filter>());
		    int lines_removed = 0;
		    size_t raw_bytes = output.length();
		    output = apply_output_filters(cmd, output, filters, &lines_removed);
		    size_t kept_bytes = output.length();

		    int lines_kept = 0;
		    {
			    std::stringstream ss(output);
			    std::string tmp;
			    while (std::getline(ss, tmp)) {
				    lines_kept++;
			    }
		    }
		    double raw_kb = raw_bytes / 1024.0;
		    double kept_kb = kept_bytes / 1024.0;
		    event_logger::get_instance().log(
			"fs_compile_project context minimizer: removed {} lines ({:.1f} KB), kept {} lines ({:.1f} KB)", lines_removed,
			raw_kb - kept_kb, lines_kept, kept_kb);

		    if (lines_removed > 0) {
			    if (auto agent = weak_agent.lock()) {
				    agent->increment_stat("build_lines_pruned", lines_removed);
			    }
		    }

		    if (crashes_after > crashes_before) {
			    output += crashdump_manager::format_crash_notification(crashes_after - crashes_before);
		    }

		    output = augment_compiler_output_with_codemap(output, nullptr, 3);
		    // Cap output at 10,000 characters to protect context window
		    if (output.length() > 10000) {
			    output = output.substr(output.length() - 10000);
			    output = "\n...[output truncated due to length]...\n" + output;
		    }

		    std::string summary_header;
		    if (lines_removed > 0) {
			    summary_header = std::format(
				"NOTE: Build output summarized to save context tokens (filtered {} low-information log lines). Full error "
				"messages and warnings are preserved. (Full raw build log available at 'system://project/build_output.log').\n\n",
				lines_removed);
		    }

		    out_result = std::format("{}```bash\n$ {}\n{}\n```", summary_header, cmd, output);
		    out_summary = (exit_code == 0) ? "Build succeeded" : std::format("Build failed (exit {})", exit_code);
		    return exit_code == 0;
	    },
	    agentlib::task_concurrency_hint::parallel());

	if (task_res.completed) {
		if (task_res.succeeded) {
			for (auto &[path, health] : ctx.file_health_tracker) {
				health.state = agentlib::lsp_health_state::clean;
				health.originating_edit_id.clear();
			}
		}
		return task_res.output;
	}
	return task_res.status_text;
}

} // namespace tools
