#include <format>
#include <nlohmann/json.hpp>
#include <numeric>
#include "agentlib/background_task_manager.h"
#include "fs_utils.h"
#include "perf_manager.h"
#include "run_executable.h"
#include "utf8.h"

namespace tools
{

static std::string sanitize_pty_output(const std::string &raw)
{
	std::string out = utf8::sanitize_terminal_output(raw);
	std::string clean;
	clean.reserve(out.size());
	for (char c : out) {
		if (c == '\n' || c == '\r' || c == '\t' || (static_cast<unsigned char>(c) >= 32 && c != 127)) {
			clean += c;
		}
	}
	return clean;
}

bool run_executable_tool::validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const
{
	if (!ctx.doc_provider) {
		out_error = "Execution Error: No document provider context available.";
		return false;
	}
	return true;
}

std::string run_executable_tool::execute(agentlib::tool_context &ctx)
{
	if (!ctx.doc_provider) {
		set_failure(ctx, "Internal Error: document provider is not available");
		return "Error: Internal engine type mismatch.";
	}

	agentlib::start_app_result res =
	    ctx.doc_provider->start_app(args_.args, args_.debugger, false, args_.collect_performance, args_.binary);
	if (res.app_run_id < 0) {
		set_failure(ctx, "Failed to start application.");
		return "Error: Failed to start application process.";
	}

	if (ctx.run_registry) {
		ctx.run_registry->register_app_run(res.app_run_id, args_.binary, res.gdb_run_id);
		if (res.gdb_run_id >= 0) {
			ctx.run_registry->register_gdb_run(res.gdb_run_id, res.app_run_id);
		}
	}

	std::string app_task_id = std::format("app-{}", res.app_run_id);
	std::string gdb_task_id = (res.gdb_run_id >= 0) ? std::format("gdb-{}", res.gdb_run_id) : "";
	std::string target_label = args_.binary.empty() ? "main application" : args_.binary;
	if (!args_.args.empty()) {
		target_label += " " + args_.args;
	}

	auto *doc_provider = ctx.doc_provider;
	auto run_registry = ctx.run_registry;
	int app_run_id = res.app_run_id;
	int gdb_run_id = res.gdb_run_id;
	auto make_cancel_cb = [doc_provider, run_registry, app_run_id, gdb_run_id, app_task_id, gdb_task_id]() {
		if (doc_provider) {
			doc_provider->terminate_run(app_run_id);
		}
		if (run_registry) {
			run_registry->mark_terminated(app_run_id);
		}
		auto &btm = agentlib::background_task_manager::get_instance();
		btm.complete_external_task(app_task_id, agentlib::background_task_status::cancelled, "Terminated");
		if (gdb_run_id >= 0 && !gdb_task_id.empty()) {
			btm.complete_external_task(gdb_task_id, agentlib::background_task_status::cancelled, "Terminated");
		}
	};

	auto &btm = agentlib::background_task_manager::get_instance();
	btm.register_external_task(app_task_id, "run_executable", target_label, make_cancel_cb);
	if (res.gdb_run_id >= 0) {
		btm.register_external_task(gdb_task_id, "run_executable (gdb)", target_label, make_cancel_cb);
	}

	if (args_.output) {
		ctx.doc_provider->set_run_recording(res.app_run_id, true);
	}

	nlohmann::json output = {{"app_run_id", res.app_run_id},
				 {"gdb_run_id", res.gdb_run_id >= 0 ? nlohmann::json(res.gdb_run_id) : nlohmann::json(nullptr)},
				 {"task_id", app_task_id}};
	if (!gdb_task_id.empty()) {
		output["gdb_task_id"] = gdb_task_id;
	}

	int wait_time = args_.wait_sec;
	if (args_.output && wait_time <= 0) {
		wait_time = 5;
	}

	bool app_exited = false;
	if (wait_time > 0) {
		agentlib::wait_for_app_result wait_res = ctx.doc_provider->wait_for_app(res.app_run_id, "ended", wait_time);
		output["status"] = wait_res.status;
		output["is_alive"] = wait_res.is_alive;
		output["age_ms"] = wait_res.age_ms;
		app_exited = !wait_res.is_alive;
		if (!wait_res.crash_notification.empty()) {
			output["crash_notification"] = wait_res.crash_notification;
		}
		set_success(ctx, std::format("Started run_id {} (status: {})", res.app_run_id, wait_res.status));
	} else {
		set_success(ctx, std::format("Started run_id {}", res.app_run_id));
	}

	std::string recorded_output_str;
	if (args_.output) {
		ctx.doc_provider->set_run_recording(res.app_run_id, false);
		std::vector<std::string> recorded = ctx.doc_provider->get_run_recorded_data(res.app_run_id);
		recorded_output_str = std::accumulate(recorded.begin(), recorded.end(), std::string{});
		recorded_output_str = sanitize_pty_output(recorded_output_str);
		if (recorded_output_str.length() > 20000) {
			recorded_output_str.resize(20000);
			recorded_output_str += "\n\n*(Output truncated at 20,000 characters)*\n";
		}
		output["output"] = recorded_output_str;
	}

	if (app_exited) {
		btm.complete_external_task(app_task_id, agentlib::background_task_status::completed, "Exited", recorded_output_str);
		if (!gdb_task_id.empty()) {
			btm.complete_external_task(gdb_task_id, agentlib::background_task_status::completed, "Exited");
		}
	}

	std::string run_id_str = std::to_string(res.app_run_id);
	std::string perf_dir = fs_utils::get_project_perf_dir();
	auto report = turbostar::perf_manager::get_instance().parse_and_resolve(perf_dir, 0, run_id_str, true);
	if (report.total_samples == 0) {
		report = turbostar::perf_manager::get_instance().get_profile_for_run(run_id_str);
	}
	if (report.total_samples > 0) {
		output["profile_notification"] = std::format("Performance profile data is available ({} samples collected). Call "
							     "agent_get_profile_summary(run_id=\"{}\") to view top bottleneck functions.",
							     report.total_samples, run_id_str);
	}

	return fs_utils::wrap_prompt_untrusted_data_tag("run_executable_result", output.dump(2));
}

} // namespace tools
