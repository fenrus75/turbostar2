#include "plugins/verilog/verilog_area_info_tool.h"

#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_area_analyzer.h"
#include "plugins/verilog/verilog_design_vfs.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/yosys_ooc_synthesizer.h"

#include <atomic>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <unistd.h>
#include <vector>

namespace tools {

namespace fs = std::filesystem;

namespace {

std::string sanitize_tag(std::string_view s)
{
	std::string out(s);
	for (char &c : out) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
			c = '_';
		}
	}
	return out.empty() ? "top" : out;
}

fs::path get_sandbox_safe_tmp_dir(std::string_view project_root)
{
	std::error_code ec;
	fs::path base_tmp = fs_utils::get_project_tmp_dir();
	if (base_tmp.empty() || base_tmp.string().starts_with("/tmp/")) {
		std::string root = project_root.empty() ? "." : std::string(project_root);
		base_tmp = fs::absolute(root, ec) / ".turbostar_tmp";
	}
	fs::create_directories(base_tmp, ec);
	return base_tmp;
}

} // namespace

verilog_area_info_tool::verilog_area_info_tool(verilog_area_info_args args)
    : agentlib::llm_tool_action("verilog_area_info"), args_(std::move(args))
{
}

bool verilog_area_info_tool::validate_runtime(const agentlib::tool_context &/*ctx*/,
                                              std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_area_info_tool::execute(agentlib::tool_context &ctx)
{
	if (!args_.safe_netlist.empty()) {
		agentlib::background_task_handle noop;
		bool ok = false;
		std::string summary;
		std::string out = execute_with_handle(ctx, noop, ok, summary);
		if (ok) {
			set_success(ctx, summary);
		} else {
			set_failure(ctx, summary);
		}
		return out;
	}

	std::string target_label = args_.requested_module.empty()
	                               ? (args_.requested_file.empty() ? "top module" : args_.requested_file)
	                               : args_.requested_module;
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
	    "area", "verilog_area_info", target_label, effective_wait, wait_is_default, ctx,
	    [self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result,
	                                std::string &out_summary) -> bool {
		    agentlib::tool_context worker_ctx;
		    worker_ctx.fs_security = fs_sec;
		    worker_ctx.is_cli_mode = is_cli;
		    verilog_area_info_tool worker_tool(self_args);
		    bool ok = true;
		    out_result = worker_tool.execute_with_handle(worker_ctx, handle, ok, out_summary);
		    return ok;
	    },
	    agentlib::task_concurrency_hint::dynamic());

	if (!run_res.completed) {
		set_success(ctx, std::format("Background task {}", run_res.task_id));
		return run_res.status_text;
	}
	if (run_res.succeeded) {
		set_success(ctx);
	} else {
		set_failure(ctx, run_res.status_text.empty() ? "Area analysis failed" : run_res.status_text);
	}
	return run_res.output;
}

std::string verilog_area_info_tool::execute_with_handle(agentlib::tool_context &ctx,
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

	const std::string effective_target =
	    !args_.target_override.empty() ? args_.target_override
	                                   : (!cfg.target.empty() ? cfg.target : "ecp5");

	verilog::area_analysis_report report;
	report.target = effective_target;
	report.device = cfg.device;
	report.capacity = verilog::verilog_area_analyzer::lookup_device_capacity(effective_target, cfg.device);

	std::string primary_src_file;

	// Mode 1: Direct netlist inspection (no synthesis)
	if (!args_.safe_netlist.empty()) {
		std::string err;
		if (!verilog::verilog_area_analyzer::analyze_mapped_netlist_file(
		        args_.safe_netlist, args_.requested_module, project_root, report, err)) {
			out_summary = err;
			set_failure(ctx, err);
			return std::format("Error analyzing netlist '{}': {}", args_.requested_netlist, err);
		}
	} else {
		// Mode 2: On-demand synthesis (with no_flatten=true by default so OOC + exact instance attribution runs)
		const auto sys_tools = verilog::fpga_project_settings::detect_system_tools(cfg.sby_path, /*probe_versions=*/false);
		std::string yosys_bin = !sys_tools.yosys_path.empty() ? sys_tools.yosys_path : "yosys";
		if (fs_utils::find_executable(yosys_bin).empty()) {
			out_summary = "Yosys not found on PATH";
			set_failure(ctx, out_summary);
			return "Error: `yosys` executable not found. Configure PATH or install OSS CAD Suite.";
		}

		// Gather synthesizable RTL sources
		fs::path scan_root = project_root;
		if (!cfg.sv_path.empty() && fs::exists(fs::path(project_root) / cfg.sv_path)) {
			scan_root = fs::path(project_root) / cfg.sv_path;
		}
		std::vector<std::string> all_sources =
		    verilog::verilog_module_scanner::find_synthesizable_files(scan_root.string());
		if (all_sources.empty() && scan_root != fs::path(project_root)) {
			all_sources = verilog::verilog_module_scanner::find_synthesizable_files(project_root);
		}
		if (!args_.safe_file.empty()) {
			if (std::find(all_sources.begin(), all_sources.end(), args_.safe_file) == all_sources.end()) {
				all_sources.push_back(args_.safe_file);
			}
		}
		if (all_sources.empty()) {
			out_summary = "No synthesizable RTL files found";
			set_failure(ctx, out_summary);
			return "Error: No synthesizable SystemVerilog/Verilog source files found in workspace.";
		}

		auto discovered = verilog::verilog_module_scanner::discover_modules_in_files(all_sources);
		std::string target_mod = args_.requested_module;
		if (target_mod.empty() && !args_.safe_file.empty()) {
			target_mod = verilog::verilog_module_scanner::resolve_module_name("", args_.safe_file, all_sources);
		}
		if (target_mod.empty()) {
			target_mod = cfg.top_module;
		}
		if (!target_mod.empty()) {
			std::string resolved = verilog::verilog_module_scanner::resolve_module_name(
			    target_mod, args_.safe_file, all_sources);
			if (!resolved.empty()) {
				target_mod = resolved;
			}
		}
		if (target_mod.empty() && !discovered.empty()) {
			target_mod = discovered.front().module_name;
		}
		if (target_mod.empty() || !verilog::fpga_project_settings::is_valid_verilog_identifier(target_mod)) {
			out_summary = "Could not determine valid target module";
			set_failure(ctx, out_summary);
			return "Error: Could not determine target RTL module. Pass `module=\"<name>\"` or configure `top_module` via `verilog_project_settings`.";
		}

		// Record primary source file for per-module VFS sidecar
		for (const auto &d : discovered) {
			if (d.module_name == target_mod) {
				primary_src_file = d.source_file;
				break;
			}
		}
		if (primary_src_file.empty() && !args_.safe_file.empty()) {
			primary_src_file = args_.safe_file;
		}

		// Scope sources to target module hierarchy
		std::vector<std::string> active_sources =
		    verilog::verilog_module_scanner::collect_hierarchy_sources(target_mod, all_sources, discovered);
		if (active_sources.empty()) {
			active_sources = all_sources;
		}
		verilog::verilog_module_scanner::order_sources_packages_first(active_sources);

		std::string safe_yosys_args;
		if (!cfg.yosys_synth_args.empty()) {
			std::string ys_err;
			if (!verilog::fpga_project_settings::format_safe_yosys_args(cfg.yosys_synth_args, safe_yosys_args, ys_err)) {
				out_summary = std::format("Invalid yosys_synth_args: {}", ys_err);
				set_failure(ctx, out_summary);
				return std::format("Error: {}", out_summary);
			}
		}

		const auto include_dirs =
		    verilog::fpga_project_settings::collect_include_dirs(project_root, cfg.sv_path, active_sources);
		const std::string yosys_inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(include_dirs);
		const bool use_slang = verilog::fpga_project_settings::yosys_supports_slang(yosys_bin);

		// Default no_flatten=true for verilog_area_info so OOC parallel synthesis + exact
		// post-flatten per-instance prefix attribution always runs unless explicitly disabled
		// via tool arg or `// synth: flatten` file pragma.
		const auto file_pragmas =
		    verilog::fpga_project_settings::parse_synth_pragmas_for_module(target_mod, active_sources);
		const bool effective_no_flatten = args_.no_flatten.value_or(file_pragmas.no_flatten.value_or(true));
		const bool effective_no_abc9 = args_.no_abc9.value_or(file_pragmas.no_abc9.value_or(cfg.no_abc9));

		static std::atomic<uint64_t> area_seq{0};
		const fs::path work_tmp = get_sandbox_safe_tmp_dir(project_root);
		const std::string mod_tag = sanitize_tag(target_mod);
		const uint64_t seq = area_seq.fetch_add(1, std::memory_order_relaxed);
		const fs::path mapped_json =
		    work_tmp / std::format("area_mapped_{}_{}_{}.json", mod_tag, static_cast<long>(getpid()), seq);
		const fs::path pre_abc_json =
		    work_tmp / std::format("area_preabc_{}_{}_{}.json", mod_tag, static_cast<long>(getpid()), seq);

		struct scoped_files_cleanup {
			fs::path a, b;
			~scoped_files_cleanup()
			{
				std::error_code ec;
				if (!a.empty()) fs::remove(a, ec);
				if (!b.empty()) fs::remove(b, ec);
			}
		} cleanup{mapped_json, pre_abc_json};

		std::string quoted_mapped_json, qerr;
		if (!verilog::fpga_project_settings::quote_yosys_path(mapped_json.string(), quoted_mapped_json, qerr)) {
			out_summary = qerr;
			set_failure(ctx, qerr);
			return std::format("Error: {}", qerr);
		}

		std::string yosys_file_args;
		for (const auto &src : active_sources) {
			std::string qsrc;
			if (!verilog::fpga_project_settings::quote_yosys_path(src, qsrc, qerr)) {
				out_summary = qerr;
				set_failure(ctx, qerr);
				return std::format("Error: {}", qerr);
			}
			yosys_file_args += " " + qsrc;
		}

		std::string slang_param_flags;
		std::string chparam_cmds;
		for (const auto &[pk, pv] : args_.parameters) {
			slang_param_flags += std::format(" -G {}={}", pk, pv);
			chparam_cmds += std::format("; chparam -set {} {} {}", pk, pv, target_mod);
		}

		// Step 1: Mapped FPGA synthesis (OOC parallel + cached when effective_no_flatten=true)
		handle.set_stage(std::format("Area synthesis ({})", target_mod));
		bool ran_ooc = false;
		if (effective_no_flatten) {
			verilog::yosys_ooc_result ooc_res;
			verilog::yosys_ooc_synthesizer::synthesize(
			    verilog::yosys_ooc_options{
			        .yosys_bin = yosys_bin,
			        .use_slang = use_slang,
			        .yosys_inc_flags = yosys_inc_flags,
			        .source_files = active_sources,
			        .target = effective_target,
			        .top_module = target_mod,
			        .out_json_path = mapped_json.string(),
			        .safe_yosys_args = safe_yosys_args,
			        .parameters = args_.parameters,
			        .no_abc9 = effective_no_abc9,
			        .run_check = false,
			        .timeout_sec = args_.timeout_sec,
			        .min_ooc_cells = 10,
			        .cache_dir = "",
			        .is_cancelled = [&handle]() { return handle.is_cancelled(); },
			        .on_progress = [&handle](int64_t done, int64_t total, std::string_view stage) {
				        handle.set_progress(done, total, stage);
			        },
			    },
			    ooc_res);
			if (ooc_res.used_ooc) {
				ran_ooc = true;
				if (!ooc_res.ok) {
					out_summary = ooc_res.failed_module.empty()
					                  ? ooc_res.error
					                  : std::format("OOC synthesis failed on '{}'", ooc_res.failed_module);
					set_failure(ctx, out_summary);
					return std::format("Error: {}:\n{}", out_summary, ooc_res.combined_log);
				}
			}
		}

		if (!ran_ooc) {
			std::string synth_pass = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
			    .target = effective_target,
			    .top_module = target_mod,
			    .quoted_out_json = quoted_mapped_json,
			    .safe_yosys_args = safe_yosys_args,
			    .no_flatten = effective_no_flatten,
			    .no_abc9 = effective_no_abc9,
			    .run_check = false,
			});
			if (synth_pass.empty()) {
				synth_pass = std::format(
				    "hierarchy -check -top {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; "
				    "abc -lut 4 -dress; flatten; opt_clean; write_json {}",
				    target_mod, quoted_mapped_json);
			}
			const std::string read_cmd =
			    use_slang
			        ? std::format("read_slang --single-unit{}{}{} --top {}{}",
			                      effective_no_flatten ? " --keep-hierarchy" : "", yosys_inc_flags,
			                      slang_param_flags, target_mod, yosys_file_args)
			        : std::format("read_verilog -sv{}{}{}", yosys_inc_flags, yosys_file_args, chparam_cmds);
			const std::string cmd = std::format(
			    "{}{} -q -p {} 2>&1",
			    fs_utils::escape_shell_arg(yosys_bin),
			    use_slang ? " -m slang" : "",
			    fs_utils::escape_shell_arg(std::format("{}; {}", read_cmd, synth_pass)));

			std::string y_out;
			{
				verilog::verilog_sim_build_cache::scoped_eda_permit permit(
				    verilog::verilog_sim_build_cache::get_instance());
				y_out = fs_utils::execute_command_sync(
				    cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
			}
			std::error_code ec;
			if (!fs::exists(mapped_json, ec) || fs::file_size(mapped_json, ec) == 0) {
				out_summary = "Yosys synthesis failed for area analysis";
				set_failure(ctx, out_summary);
				return std::format("Error: Yosys synthesis failed for `{}`:\n{}", target_mod, y_out);
			}
		}

		// Parse mapped netlist (Phase 1)
		std::string parse_err;
		if (!verilog::verilog_area_analyzer::analyze_mapped_netlist_file(
		        mapped_json.string(), target_mod, project_root, report, parse_err)) {
			out_summary = parse_err;
			set_failure(ctx, parse_err);
			return std::format("Error: {}", parse_err);
		}

		// Step 2 (Phase 2): Fast pre-ABC RTLIL smell pass ($pmux crossbars & missed RAM inference)
		if (args_.smells && !handle.is_cancelled()) {
			handle.set_stage(std::format("Scanning RTL area smells ({})", target_mod));
			std::string quoted_pre_abc;
			if (verilog::fpga_project_settings::quote_yosys_path(pre_abc_json.string(), quoted_pre_abc, qerr)) {
				const std::string read_cmd =
				    use_slang
				        ? std::format("read_slang --single-unit --keep-hierarchy{}{} --top {}{}",
				                      yosys_inc_flags, slang_param_flags, target_mod, yosys_file_args)
				        : std::format("read_verilog -sv{}{}{}", yosys_inc_flags, yosys_file_args, chparam_cmds);
				// Run opt_muxtree + opt_dff + opt_expr before dumping so `if (rst)` muxes absorb into
				// FF reset pins and identity/dead decode branches collapse before line-weight estimation.
				const std::string smell_script = std::format(
				    "{}; hierarchy -check -top {}; proc; opt_expr; opt_muxtree; opt_dff; opt_expr; opt_clean; memory_dff; opt_clean; write_json {}",
				    read_cmd, target_mod, quoted_pre_abc);
				const std::string smell_cmd = std::format(
				    "{}{} -q -p {} 2>&1",
				    fs_utils::escape_shell_arg(yosys_bin),
				    use_slang ? " -m slang" : "",
				    fs_utils::escape_shell_arg(smell_script));

				(void)fs_utils::execute_command_sync(
				    smell_cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
				(void)verilog::verilog_area_analyzer::analyze_pre_abc_smells_file(
				    pre_abc_json.string(), target_mod, project_root, report);
			}
		}
	}

	// Annotate display module name with active parameter overrides (e.g. "mem_subsystem #(NUM_SLOTS=8)")
	// and isolate per-parameter-set delta snapshots so NUM_SLOTS=8 doesn't skew deltas against NUM_SLOTS=4.
	std::string snap_tag = sanitize_tag(report.module_name);
	if (!args_.parameters.empty()) {
		std::string p_list;
		for (const auto &[pk, pv] : args_.parameters) {
			if (!p_list.empty()) p_list += ", ";
			p_list += std::format("{}={}", pk, pv);
		}
		report.module_name = std::format("{} #({})", report.module_name, p_list);
		snap_tag += "_" + verilog::yosys_ooc_synthesizer::hash_cache_key(p_list).substr(0, 8);
	}

	// Apply & update previous run snapshot for automatic Δ LUT4 / Δ FF reporting
	const fs::path proj_tmp = fs::path(fs_utils::get_project_tmp_dir());
	std::error_code ec;
	if (!proj_tmp.empty()) {
		fs::create_directories(proj_tmp, ec);
		const fs::path snap_path =
		    proj_tmp / std::format("area_prev_{}.json", snap_tag);
		verilog::verilog_area_analyzer::apply_and_update_previous_snapshot(snap_path.string(), report);
	}

	// Write full report to system://verilog/area.md and per-module sidecar
	const std::string full_md = verilog::verilog_area_analyzer::format_full_markdown(report);
	std::string vfs_per_mod;
	if (!proj_tmp.empty()) {
		std::ofstream out(proj_tmp / "verilog_area.md", std::ios::trunc);
		if (out.is_open()) {
			out << full_md;
		}
	}
	if (!primary_src_file.empty()) {
		verilog::verilog_design_vfs::write_sidecar(project_root, primary_src_file, "area.md", full_md);
		std::string stem = verilog::verilog_design_vfs::relative_design_stem(project_root, primary_src_file);
		if (!stem.empty()) {
			vfs_per_mod = std::format("system://verilog/design/{}.area.md", stem);
		}
	}

	out_ok = true;
	out_summary = std::format("Area info {}: {} LUTs, {} FFs",
	                          report.module_name, report.totals.luts, report.totals.ffs);
	return verilog::verilog_area_analyzer::format_summary_markdown(
	    report, args_.top_instances, args_.top_lines, /*max_smells=*/5, "system://verilog/area.md", vfs_per_mod);
}

} // namespace tools
