#include "plugins/verilog/verilog_update_timing_tool.h"
#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "fs_utils.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <format>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace tools
{

verilog_update_timing_tool::verilog_update_timing_tool(verilog_update_timing_args args)
	: agentlib::llm_tool_action(std::format("Updating in-place Verilog port timing annotations in {}", args.requested_path)),
	  args_(std::move(args))
{
}

bool verilog_update_timing_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_update_timing_tool::execute(agentlib::tool_context &ctx)
{
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
		"timing", "verilog_update_timing", args_.requested_path, effective_wait, wait_is_default, ctx,
		[self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
			agentlib::tool_context worker_ctx;
			worker_ctx.fs_security = fs_sec;
			worker_ctx.is_cli_mode = is_cli;
			verilog_update_timing_tool worker_tool(self_args);
			bool ok = true;
			out_result = worker_tool.execute_with_handle(worker_ctx, handle, ok, out_summary);
			return ok;
		});

	if (!run_res.completed) {
		set_success(ctx, std::format("Background task {}", run_res.task_id));
		return run_res.status_text;
	}
	if (run_res.succeeded) {
		set_success(ctx);
	} else {
		set_failure(ctx);
	}
	return run_res.output;
}

std::string verilog_update_timing_tool::execute_with_handle(agentlib::tool_context &ctx,
                                                            agentlib::background_task_handle &handle,
                                                            bool &out_ok,
                                                            std::string &out_summary)
{
	out_ok = false;
	std::string project_root = ctx.fs_security.get_working_directory().string();
	if (project_root.empty()) {
		project_root = ".";
	}

	verilog::fpga_target_config cfg;
	std::string load_err;
	verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);

	std::string scan_dir = args_.safe_path;
	if ((args_.requested_path.empty() || args_.requested_path == ".") && !cfg.sv_path.empty()) {
		std::string cand = (std::filesystem::path(project_root) / cfg.sv_path).string();
		std::string safe_cand;
		std::string sec_err;
		if (ctx.fs_security.validate_access(cand, agentlib::access_type::read, safe_cand, sec_err)) {
			scan_dir = safe_cand;
		}
	}

	std::string target_mode = args_.target_mode;
	if (target_mode == "Generic LUT4") {
		if (cfg.target == "ice40") {
			target_mode = "iCE40";
		} else if (cfg.target == "ecp5") {
			target_mode = "ECP5";
		} else if (cfg.target == "xc7" || cfg.target == "artix7" || cfg.target == "xilinx") {
			target_mode = "XC7";
		}
	}

	std::vector<std::string> sv_files;
	try {
		sv_files = verilog::verilog_module_scanner::find_synthesizable_files(scan_dir);
	} catch (const std::exception &e) {
		set_failure(ctx, e.what());
		return std::format("Error scanning directory '{}': {}", scan_dir, e.what());
	}

	if (sv_files.empty()) {
		set_failure(ctx);
		return std::format("No Verilog/SystemVerilog files found in '{}'", scan_dir);
	}

	auto declared_modules = verilog::verilog_module_scanner::discover_modules_in_files(sv_files);
	if (declared_modules.empty()) {
		set_failure(ctx);
		return std::format("No module declarations found in {} scanned files in '{}'", sv_files.size(), scan_dir);
	}

	struct update_stat {
		std::string module_name;
		std::string source_file;
		size_t reg_depth{0};
		size_t luts{0};
		size_t ffs{0};
		size_t inputs{0};
		size_t outputs{0};
		size_t annotated_ports{0};
		bool success{false};
		std::string err;
	};

	struct synth_job_result {
		std::unique_ptr<verilog::netlist_graph_analyzer> analyzer;
		update_stat stat;
		bool loaded{false};
		bool ran{false};
	};

	const size_t total_modules = declared_modules.size();
	std::vector<synth_job_result> job_results(total_modules);
	std::atomic<size_t> next_idx{0};
	std::atomic<size_t> completed_count{0};
	std::atomic<bool> any_cancelled{false};
	std::mutex progress_mu;
	std::set<std::string> active_modules;

	// Phase 1: Synthesize and analyze all modules in parallel across host cores.
	// Synthesis only reads .sv files (no in-place writes yet), and each Yosys invocation
	// is bounded by verilog_sim_build_cache::scoped_eda_permit inside synthesize_and_load().
	// Forward cfg.no_flatten / cfg.no_abc9 to all levels so hierarchical submodules share
	// the content-addressed OOC cache and avoid flat abc9 hangs on large subsystems.
	const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
	const size_t num_workers = std::min(total_modules, hw);

	auto worker_fn = [&]() {
		while (true) {
			if (handle.is_cancelled()) {
				any_cancelled.store(true, std::memory_order_release);
				break;
			}
			const size_t mi = next_idx.fetch_add(1, std::memory_order_relaxed);
			if (mi >= total_modules) {
				break;
			}
			const auto &decl = declared_modules[mi];
			{
				std::lock_guard<std::mutex> lock(progress_mu);
				active_modules.insert(decl.module_name);
				const int64_t done_now = static_cast<int64_t>(completed_count.load(std::memory_order_acquire));
				std::string stage = (active_modules.size() == 1)
				                        ? std::format("Synthesizing {} (waiting on: {})", decl.module_name,
				                                      *active_modules.begin())
				                        : std::format("Synthesizing {} ({} active)", decl.module_name,
				                                      active_modules.size());
				handle.set_progress(done_now, static_cast<int64_t>(total_modules), stage);
			}

			auto analyzer = std::make_unique<verilog::netlist_graph_analyzer>();
			std::string err;
			bool loaded = false;

			if (!args_.safe_netlist.empty()) {
				loaded = analyzer->load_from_file(args_.safe_netlist, err, decl.module_name);
			} else {
				const auto file_pragmas =
				    verilog::fpga_project_settings::parse_synth_pragmas_from_file(decl.source_file);
				const bool mod_no_flatten = file_pragmas.no_flatten.value_or(cfg.no_flatten);
				const bool mod_no_abc9 = file_pragmas.no_abc9.value_or(cfg.no_abc9);
				loaded = analyzer->synthesize_and_load(decl.module_name, sv_files, target_mode, err,
				                                       args_.timeout_sec, [&handle]() { return handle.is_cancelled(); },
				                                       mod_no_flatten, mod_no_abc9);
			}

			update_stat st;
			st.module_name = decl.module_name;
			st.source_file = decl.source_file;
			if (!loaded) {
				st.success = false;
				st.err = err;
			} else {
				st.reg_depth = analyzer->get_max_reg_to_reg_depth();
				const auto &area = analyzer->get_area_summary();
				st.luts = (target_mode == "Generic Gates") ? (area.other_comb_count + area.lut_count) : area.lut_count;
				st.ffs = area.ff_count;
				st.inputs = analyzer->get_input_ports().size();
				st.outputs = analyzer->get_output_ports().size();
			}

			job_results[mi].analyzer = std::move(analyzer);
			job_results[mi].stat = std::move(st);
			job_results[mi].loaded = loaded;
			job_results[mi].ran = true;

			const size_t done_after = completed_count.fetch_add(1, std::memory_order_acq_rel) + 1;
			{
				std::lock_guard<std::mutex> lock(progress_mu);
				active_modules.erase(decl.module_name);
				std::string stage;
				if (active_modules.size() == 1) {
					stage = std::format("Analyzed {} (waiting on: {})", decl.module_name, *active_modules.begin());
				} else if (!active_modules.empty()) {
					stage = std::format("Analyzed {} ({} active)", decl.module_name, active_modules.size());
				} else {
					stage = std::format("Analyzed {}", decl.module_name);
				}
				handle.set_progress(static_cast<int64_t>(done_after), static_cast<int64_t>(total_modules), stage);
			}
		}
	};

	if (num_workers <= 1) {
		worker_fn();
	} else {
		std::vector<std::thread> workers;
		workers.reserve(num_workers);
		for (size_t w = 0; w < num_workers; ++w) {
			workers.emplace_back(worker_fn);
		}
		for (auto &th : workers) {
			if (th.joinable()) {
				th.join();
			}
		}
	}

	// Phase 2: Sequentially write in-place `// [timing: ...]` annotations in deterministic
	// module order. Running this after all parallel Yosys jobs finish prevents concurrent
	// writes to files declaring multiple modules and avoids rewriting a file while Yosys reads it.
	std::vector<update_stat> stats;
	stats.reserve(total_modules);
	std::vector<verilog::port_timing_change> notable_changes;
	bool cancelled = any_cancelled.load(std::memory_order_acquire) || handle.is_cancelled();

	for (size_t mi = 0; mi < total_modules; ++mi) {
		auto &jr = job_results[mi];
		if (!jr.ran) {
			continue;
		}
		if (jr.loaded && jr.analyzer) {
			std::string safe_out_path;
			std::string sec_err;
			if (ctx.fs_security.validate_access(jr.stat.source_file, agentlib::access_type::write, safe_out_path,
			                                    sec_err)) {
				std::string up_err;
				if (jr.analyzer->update_verilog_file_annotations(safe_out_path, jr.stat.annotated_ports, up_err,
				                                                 cfg.port_depth_goal, &notable_changes)) {
					jr.stat.success = true;
				} else {
					jr.stat.err = up_err;
				}
			} else {
				jr.stat.success = false;
				jr.stat.err = sec_err;
			}
		}
		stats.push_back(std::move(jr.stat));
	}

	size_t success_count = 0;
	for (const auto &st : stats) {
		if (st.success) {
			success_count++;
		}
	}

	if (handle.is_cancelled()) {
		cancelled = true;
	}

	auto sanitize_md_cell = [](std::string_view text) -> std::string {
		std::string out;
		out.reserve(text.size());
		for (char c : text) {
			if (c == '\r' || c == '\n') {
				out.push_back(' ');
			} else if (c == '|') {
				out += "\\|";
			} else {
				out.push_back(c);
			}
		}
		return out;
	};

	std::string comb_col = (target_mode == "Generic Gates") ? "Gates" : "LUTs";
	std::string report = std::format("### Timing Annotations Updated ({}/{} modules{})\n\n", success_count,
	                                 declared_modules.size(), cancelled ? ", cancelled" : "");
	report += std::format("Target: {}\n\n", target_mode);
	report += std::format("| Module | Source File | Reg -> Reg Depth | {} | FFs | Inputs | Outputs | Status |\n", comb_col);
	report += "| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- |\n";

	for (const auto &st : stats) {
		std::string disp_src = fs_utils::make_relative_to_project(st.source_file, project_root);
		if (st.success) {
			report += std::format("| `{}` | `{}` | {} | {} | {} | {} | {} | OK |\n",
			                      st.module_name, disp_src, st.reg_depth, st.luts, st.ffs, st.inputs, st.outputs);
		} else {
			report += std::format("| `{}` | `{}` | - | - | - | - | - | Failed ({}) |\n",
			                      st.module_name, disp_src, sanitize_md_cell(st.err));
		}
	}
	if (!notable_changes.empty()) {
		report += verilog::netlist_graph_analyzer::format_notable_changes_markdown(notable_changes, 5);
	}
	report += std::format("\n_Note: Port lines in each module are annotated in-place with `// [timing: ...]`. Area ({}/FFs) is for each module only; cross-module optimizations may reduce final area._\n", comb_col);

	if (cancelled) {
		out_ok = false;
		out_summary = std::format("Cancelled after updating {}/{} modules", success_count, declared_modules.size());
		set_failure(ctx, out_summary);
	} else if (success_count > 0) {
		out_ok = true;
		out_summary = std::format("Updated {}/{} modules", success_count, declared_modules.size());
		set_success(ctx);
	} else {
		out_ok = false;
		out_summary = "Failed to update any module timing annotations";
		set_failure(ctx, out_summary);
	}

	return report;
}

} // namespace tools
