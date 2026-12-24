#include "tools/manage_task/manage_task.h"

#include <algorithm>
#include <format>
#include <sstream>

#include "agentlib/background_task_manager.h"

namespace tools
{

manage_task_tool::manage_task_tool(manage_task_args args)
	: agentlib::llm_tool_action("Managing background tasks"), args_(std::move(args))
{
}

bool manage_task_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string manage_task_tool::execute(agentlib::tool_context &ctx)
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	std::ostringstream ss;

	// Action: cancel / kill
	if (args_.action == "cancel") {
		bool had_cb = false;
		if (!mgr.cancel_task(args_.task_id, had_cb)) {
			set_failure(ctx, std::format("Task '{}' not found", args_.task_id));
			return std::format("Error: Task `{}` not found.\n\n{}", args_.task_id, mgr.format_index_markdown());
		}
		ss << std::format("Task `{}` cancelled ({}).\n",
		                  args_.task_id,
		                  had_cb ? "termination signal dispatched" : "detached silently");
		std::string active_tbl = mgr.format_tasks_table(/*include_completed=*/false);
		if (!active_tbl.empty()) {
			ss << "\n### Outstanding Tasks\n\n" << active_tbl;
		}
		set_success(ctx, std::format("Cancelled {}", args_.task_id));
		return ss.str();
	}

	// Action: log / tail — instant sneak-peek of the last N streamed log lines for task_id
	if (args_.action == "log") {
		auto info_opt = mgr.get_task_info(args_.task_id);
		uint64_t total_lines = 0;
		auto lines_opt = mgr.tail_task_log(args_.task_id, args_.tail_lines, &total_lines);
		if (!info_opt.has_value() || !lines_opt.has_value()) {
			set_failure(ctx, std::format("Task '{}' not found", args_.task_id));
			return std::format("Error: Task `{}` not found.\n\n{}", args_.task_id, mgr.format_index_markdown());
		}
		const auto &info = *info_opt;
		std::string prog = agentlib::background_task_manager::format_progress(
		    info.progress_current, info.progress_total, info.progress_label);
		ss << std::format("### Task `{}` Live Log (`{}`{})\n\n",
		                  info.task_id,
		                  info.tool_name,
		                  info.target_summary.empty() ? "" : std::format(" — {}", info.target_summary));
		ss << std::format("- **Status**: **{}** | **Elapsed**: {:.1f}s",
		                  agentlib::background_task_manager::status_to_string(info.status),
		                  info.elapsed_sec);
		if (prog != "-") {
			ss << std::format(" | **Progress**: {}", prog);
		}
		ss << "\n";
		if (lines_opt->empty()) {
			ss << "\n*(No live log lines streamed yet";
			if (info.status == agentlib::background_task_status::completed ||
			    info.status == agentlib::background_task_status::failed) {
				ss << std::format(" — read completed output at `{}`", info.result_vfs_uri);
			}
			ss << ".)*\n";
		} else {
			ss << std::format("- **Log Tail**: showing last {} of {} streamed line(s)\n\n```text\n",
			                  lines_opt->size(), total_lines);
			for (const auto &l : *lines_opt) {
				ss << l << "\n";
			}
			ss << "```\n";
		}
		set_success(ctx);
		return ss.str();
	}

	// Action: wait_any — wait until any currently active task completes
	if (args_.action == "wait_any") {
		int effective_wait = 0;
		if (args_.wait_sec.has_value()) {
			effective_wait = std::clamp(*args_.wait_sec, 0, 120);
		} else {
			int def_wait = ctx.default_wait_sec();
			effective_wait = (def_wait < 0) ? 90 : std::clamp(def_wait, 0, 120);
		}

		std::string result_output;
		auto info_opt = mgr.wait_for_any_task(effective_wait, &result_output);
		if (!info_opt.has_value()) {
			std::string active_tbl = mgr.format_tasks_table(/*include_completed=*/false);
			if (active_tbl.empty()) {
				ss << "No active tasks are currently running.\n\n" << mgr.format_index_markdown();
			} else {
				ss << std::format("No task finished within {}s.\n\n#### Outstanding Tasks\n\n{}", effective_wait, active_tbl);
			}
			set_success(ctx);
			return ss.str();
		}

		const auto &info = *info_opt;
		std::string prog = agentlib::background_task_manager::format_progress(
			info.progress_current, info.progress_total, info.progress_label
		);
		ss << std::format("### Task `{}` (`{}`{})\n\n",
		                  info.task_id,
		                  info.tool_name,
		                  info.target_summary.empty() ? "" : std::format(" — {}", info.target_summary));
		ss << std::format("- **Status**: **{}**\n", agentlib::background_task_manager::status_to_string(info.status));
		if (prog != "-") {
			ss << std::format("- **Progress**: {}\n", prog);
		}
		ss << std::format("- **Elapsed**: {:.1f}s\n", info.elapsed_sec);
		ss << std::format("- **Output URI**: `{}`\n", info.result_vfs_uri);

		if (info.status == agentlib::background_task_status::completed ||
		    info.status == agentlib::background_task_status::failed) {
			constexpr size_t kInlineCap = 12000;
			if (!result_output.empty()) {
				ss << "\n#### Output\n\n";
				if (result_output.size() > kInlineCap) {
					ss << result_output.substr(0, kInlineCap)
					   << std::format("\n\n... [truncated — read full output at `{}`]\n", info.result_vfs_uri);
				} else {
					ss << result_output;
					if (!result_output.ends_with('\n')) {
						ss << "\n";
					}
				}
			}
		}

		std::string active_tbl = mgr.format_tasks_table(/*include_completed=*/false);
		if (!active_tbl.empty()) {
			ss << "\n#### Outstanding Tasks\n\n" << active_tbl;
		}
		if (info.status == agentlib::background_task_status::failed) {
			set_failure(ctx, std::format("Task '{}' failed", info.task_id));
		} else {
			set_success(ctx);
		}
		return ss.str();
	}

	// Action: list (or no task_id provided) — return instant snapshot of all tasks
	if (args_.action == "list" || args_.task_id.empty()) {
		ss << mgr.format_index_markdown();
		set_success(ctx);
		return ss.str();
	}

	// Action: status / wait on a specific task_id
	int effective_wait = 0;
	if (args_.wait_sec.has_value()) {
		effective_wait = std::clamp(*args_.wait_sec, 0, 120);
	} else {
		int def_wait = ctx.default_wait_sec();
		effective_wait = (def_wait < 0) ? 90 : std::clamp(def_wait, 0, 120);
	}

	std::string result_output;
	auto info_opt = mgr.wait_for_task(args_.task_id, effective_wait, &result_output);
	if (!info_opt.has_value()) {
		set_failure(ctx, std::format("Task '{}' not found", args_.task_id));
		return std::format("Error: Task `{}` not found.\n\n{}", args_.task_id, mgr.format_index_markdown());
	}

	const auto &info = *info_opt;
	std::string prog = agentlib::background_task_manager::format_progress(
		info.progress_current, info.progress_total, info.progress_label
	);

	ss << std::format("### Task `{}` (`{}`{})\n\n",
	                  info.task_id,
	                  info.tool_name,
	                  info.target_summary.empty() ? "" : std::format(" — {}", info.target_summary));
	ss << std::format("- **Status**: **{}**\n", agentlib::background_task_manager::status_to_string(info.status));
	if (prog != "-") {
		ss << std::format("- **Progress**: {}\n", prog);
	}
	ss << std::format("- **Elapsed**: {:.1f}s\n", info.elapsed_sec);
	ss << std::format("- **Output URI**: `{}`\n", info.result_vfs_uri);

	if (info.status == agentlib::background_task_status::completed ||
	    info.status == agentlib::background_task_status::failed) {
		constexpr size_t kInlineCap = 12000;
		if (!result_output.empty()) {
			ss << "\n#### Output\n\n";
			if (result_output.size() > kInlineCap) {
				ss << result_output.substr(0, kInlineCap)
				   << std::format("\n\n... [truncated — read full output at `{}`]\n", info.result_vfs_uri);
			} else {
				ss << result_output;
				if (!result_output.ends_with('\n')) {
					ss << "\n";
				}
			}
		}
	}

	// Always show any remaining active tasks so the agent never loses track of outstanding work
	std::string active_tbl = mgr.format_tasks_table(/*include_completed=*/false);
	if (!active_tbl.empty()) {
		ss << "\n#### Outstanding Tasks\n\n" << active_tbl;
	}

	if (info.status == agentlib::background_task_status::failed) {
		set_failure(ctx, std::format("Task '{}' failed", info.task_id));
	} else {
		set_success(ctx);
	}
	return ss.str();
}

} // namespace tools
