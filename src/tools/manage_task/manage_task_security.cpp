#include "tools/manage_task/manage_task.h"

#include <algorithm>
#include "agentlib/tool_registry.h"
#include "fs_utils.h"

namespace tools
{

std::string manage_task_validator::get_description() const
{
	return "Lists, inspects, tails live logs of, waits for, or cancels background tasks started by long-running tools. "
	       "Call with no arguments (or action='list') for an instant table of all queued, running, and recent tasks. "
	       "Pass task_id to inspect/wait for a specific task (defaults to 30s in native TUI or 90s over MCP; pass wait_sec=0 for an instant check), "
	       "action='log' (alias 'tail') with task_id to sneak-peek the last N streamed log lines of a running or finished task, "
	       "or action='cancel' (alias 'kill') to stop a running or queued task. Full task outputs are persisted at system://tasks/<task_id>.md.";
}

nlohmann::json manage_task_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"action", {
				{"type", "string"},
				{"enum", {"list", "status", "wait_any", "log", "tail", "cancel", "kill"}},
				{"description", "Optional action: 'list' (default when task_id is omitted), 'status' (default when task_id is provided), 'wait_any' (wait until any active task finishes), 'log'/'tail' (show the last N streamed log lines of task_id without waiting), or 'cancel'/'kill' to stop task_id."}
			}},
			{"task_id", {
				{"type", "string"},
				{"description", "Task ID to inspect, tail logs for, wait for, or cancel (e.g. 'sim-1', 'formal-2', 'build-3'). Required for 'log'/'tail' and 'cancel'/'kill'."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait for task_id to finish (0..120). Defaults to 0 when task_id is omitted, or environment default (30s native / 90s MCP) when task_id is provided."}
			}},
			{"tail_lines", {
				{"type", "integer"},
				{"description", "Optional number of recent log lines to return when action is 'log'/'tail' (default: 40, range 1..200)."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> manage_task_validator::get_custom_parameter_aliases() const
{
	return {
		{"id", "task_id"},
		{"TaskId", "task_id"},
		{"Action", "action"},
		{"WaitSec", "wait_sec"},
		{"TailLines", "tail_lines"},
		{"lines", "tail_lines"},
		{"tail", "tail_lines"}
	};
}

bool manage_task_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                               const agentlib::tool_context &/*ctx*/,
                                               std::string &out_error) const
{
	args_ = manage_task_args{};

	if (untrusted_args.contains("task_id") && untrusted_args["task_id"].is_string()) {
		std::string untrusted_id = untrusted_args["task_id"].get<std::string>();
		if (!untrusted_id.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_id)) {
				out_error = "Invalid characters in 'task_id'";
				return false;
			}
			args_.task_id = untrusted_id;
		}
	}

	if (untrusted_args.contains("action") && untrusted_args["action"].is_string()) {
		std::string untrusted_action = untrusted_args["action"].get<std::string>();
		if (untrusted_action == "kill") {
			untrusted_action = "cancel";
		} else if (untrusted_action == "tail") {
			untrusted_action = "log";
		}
		if (untrusted_action != "list" && untrusted_action != "status" && untrusted_action != "wait_any" &&
		    untrusted_action != "log" && untrusted_action != "cancel") {
			out_error = "Parameter 'action' must be one of: 'list', 'status', 'wait_any', 'log', 'tail', 'cancel', 'kill'";
			return false;
		}
		args_.action = untrusted_action;
	} else {
		args_.action = args_.task_id.empty() ? "list" : "status";
	}

	if ((args_.action == "cancel" || args_.action == "log") && args_.task_id.empty()) {
		out_error = std::format("Parameter 'task_id' is required when action is '{}'", args_.action);
		return false;
	}

	if (untrusted_args.contains("wait_sec") && untrusted_args["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(untrusted_args["wait_sec"].get<int>(), 0, 120);
	}
	if (untrusted_args.contains("tail_lines") && untrusted_args["tail_lines"].is_number_integer()) {
		args_.tail_lines = static_cast<size_t>(std::clamp(untrusted_args["tail_lines"].get<int>(), 1, 200));
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> manage_task_validator::create_tool_impl(const nlohmann::json &/*untrusted_args*/) const
{
	return std::make_unique<manage_task_tool>(args_);
}

REGISTER_TOOL(manage_task_validator)

} // namespace tools
