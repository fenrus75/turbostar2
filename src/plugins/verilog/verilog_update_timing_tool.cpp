#include "plugins/verilog/verilog_update_timing_tool.h"
#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "fs_utils.h"

#include <filesystem>
#include <fstream>
#include <format>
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

	std::vector<update_stat> stats;
	std::vector<verilog::port_timing_change> notable_changes;
	bool cancelled = false;

	for (size_t mi = 0; mi < declared_modules.size(); ++mi) {
		if (handle.is_cancelled()) {
			cancelled = true;
			break;
		}
		const auto &decl = declared_modules[mi];
		handle.set_progress(static_cast<int64_t>(mi), static_cast<int64_t>(declared_modules.size()),
		                    std::format("Synthesizing {}", decl.module_name));
		verilog::netlist_graph_analyzer analyzer;
		std::string err;
		bool loaded = false;

		if (!args_.safe_netlist.empty()) {
			loaded = analyzer.load_from_file(args_.safe_netlist, err, decl.module_name);
		} else {
			loaded = analyzer.synthesize_and_load(decl.module_name, sv_files, target_mode, err,
			                                      args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
		}

		update_stat st;
		st.module_name = decl.module_name;
		st.source_file = decl.source_file;

		if (!loaded) {
			st.success = false;
			st.err = err;
		} else {
			st.reg_depth = analyzer.get_max_reg_to_reg_depth();
			const auto &area = analyzer.get_area_summary();
			st.luts = (target_mode == "Generic Gates") ? (area.other_comb_count + area.lut_count) : area.lut_count;
			st.ffs = area.ff_count;
			st.inputs = analyzer.get_input_ports().size();
			st.outputs = analyzer.get_output_ports().size();

			std::string safe_out_path;
			std::string sec_err;
			if (ctx.fs_security.validate_access(st.source_file, agentlib::access_type::write, safe_out_path, sec_err)) {
				std::string up_err;
				if (analyzer.update_verilog_file_annotations(safe_out_path, st.annotated_ports, up_err,
				                                             cfg.port_depth_goal, &notable_changes)) {
					st.success = true;
				} else {
					st.err = up_err;
				}
			} else {
				st.success = false;
				st.err = sec_err;
			}
		}

		stats.push_back(std::move(st));
		handle.set_progress(static_cast<int64_t>(mi + 1), static_cast<int64_t>(declared_modules.size()),
		                    std::format("Annotated {}", decl.module_name));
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
