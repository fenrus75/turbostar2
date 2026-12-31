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
	std::string effective_device =
	    (!args_.target_override.empty() && args_.target_override != cfg.target) ? "" : cfg.device;
	if (effective_device.empty() && verilog::fpga_project_settings::is_xc7_target(effective_target)) {
		const auto cdb = verilog::fpga_project_settings::find_xilinx_chipdb("", project_root);
		if (!cdb.empty()) {
			effective_device = fs::path(cdb).stem().string();
		}
	}

	verilog::area_analysis_report report;
	report.target = effective_target;
	report.device = effective_device;
	report.capacity = verilog::verilog_area_analyzer::lookup_device_capacity(effective_target, effective_device);

	std::string primary_src_file;

	// Mode 1: Direct netlist inspection (no synthesis)
	// Track synthesis parameters needed for optional git_ref baseline comparison
	std::string synth_yosys_bin;
	std::string synth_target_mod;
	std::string synth_safe_yosys_args;
	std::string synth_quoted_liberty;
	std::string synth_liberty_path;
	double synth_clock_period_ps{0.0};
	std::string synth_slang_param_flags;
	std::string synth_chparam_cmds;
	std::string synth_scan_dir;
	bool synth_use_slang{false};
	bool synth_no_flatten{true};
	bool synth_no_abc9{false};

	if (!args_.safe_netlist.empty()) {
		std::string err;
		if (!verilog::verilog_area_analyzer::analyze_mapped_netlist_file(
		        args_.safe_netlist, args_.requested_module, project_root, report, err, "", args_.max_depth)) {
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
		for (const auto &extra : verilog::fpga_project_settings::expand_extra_sources(project_root, cfg.extra_sources)) {
			if (std::find(all_sources.begin(), all_sources.end(), extra) == all_sources.end()) {
				all_sources.push_back(extra);
			}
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

		std::string liberty_path;
		std::string quoted_liberty;
		const double clock_period_ps = (cfg.freq_mhz > 0.0) ? (1e6 / cfg.freq_mhz) : 0.0;
		if (verilog::fpga_project_settings::is_asic_target(effective_target)) {
			liberty_path = verilog::fpga_project_settings::resolve_asic_liberty_file(effective_target, cfg.liberty_file);
			if (liberty_path.empty()) {
				out_summary = std::format("No Liberty .lib found for ASIC target '{}'", effective_target);
				set_failure(ctx, out_summary);
				return std::format(
				    "Error: No standard-cell Liberty (.lib) file found for ASIC target `{}`. "
				    "Install the PDK (e.g. via `ciel` into `~/.ciel/` or set `$PDK_ROOT`) or configure `fpga.liberty_file` in `turbostar.json`.",
				    effective_target);
			}
			std::string qlib_err;
			if (!verilog::fpga_project_settings::quote_yosys_path(liberty_path, quoted_liberty, qlib_err)) {
				out_summary = qlib_err;
				set_failure(ctx, qlib_err);
				return std::format("Error: {}", qlib_err);
			}
		}

		// Helper: synthesize `src_list` for `target_mod` into `out_json_path` (OOC parallel + cached when
		// effective_no_flatten=true, falling back to single-shot Yosys for leaf/flat modules).
		auto run_mapped_synth = [&](const std::vector<std::string> &src_list,
		                            std::string_view inc_root,
		                            std::string_view stage_label,
		                            const fs::path &out_json_path,
		                            std::string &out_err) -> bool {
			const auto inc_dirs = verilog::fpga_project_settings::collect_include_dirs(inc_root, cfg.sv_path, src_list);
			const std::string inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(inc_dirs);

			std::string q_out_json, q_err;
			if (!verilog::fpga_project_settings::quote_yosys_path(out_json_path.string(), q_out_json, q_err)) {
				out_err = q_err;
				return false;
			}
			std::string file_args;
			for (const auto &src : src_list) {
				std::string qsrc;
				if (!verilog::fpga_project_settings::quote_yosys_path(src, qsrc, q_err)) {
					out_err = q_err;
					return false;
				}
				file_args += " " + qsrc;
			}

			handle.set_stage(stage_label);
			bool ran_ooc = false;
			if (effective_no_flatten) {
				verilog::yosys_ooc_result ooc_res;
				verilog::yosys_ooc_synthesizer::synthesize(
				    verilog::yosys_ooc_options{
				        .yosys_bin = yosys_bin,
				        .use_slang = use_slang,
				        .yosys_inc_flags = inc_flags,
				        .source_files = src_list,
				        .target = effective_target,
				        .top_module = target_mod,
				        .out_json_path = out_json_path.string(),
				        .safe_yosys_args = safe_yosys_args,
				        .quoted_liberty_file = quoted_liberty,
				        .clock_period_ps = clock_period_ps,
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
						out_err = ooc_res.failed_module.empty()
						              ? std::format("{}:\n{}", ooc_res.error, ooc_res.combined_log)
						              : std::format("OOC synthesis failed on '{}':\n{}", ooc_res.failed_module,
						                            ooc_res.combined_log);
						return false;
					}
				}
			}

			if (!ran_ooc) {
				std::string synth_pass = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
				    .target = effective_target,
				    .top_module = target_mod,
				    .quoted_out_json = q_out_json,
				    .safe_yosys_args = safe_yosys_args,
				    .quoted_liberty_file = quoted_liberty,
				    .clock_period_ps = clock_period_ps,
				    .no_flatten = effective_no_flatten,
				    .no_abc9 = effective_no_abc9,
				    .run_check = false,
				});
				if (synth_pass.empty()) {
					synth_pass = std::format(
					    "hierarchy -check -top {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; "
					    "abc -lut 4 -dress; flatten; opt_clean; write_json {}",
					    target_mod, q_out_json);
				}
				const std::string_view mapped_xc7_pre =
				    verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd(effective_target);
				const std::string mapped_xc7_flags =
				    verilog::fpga_project_settings::yosys_xilinx_slang_flags(effective_target, yosys_bin);
				const std::string read_cmd =
				    use_slang
				        ? std::format("{}read_slang --single-unit{}{}{}{} --top {}{}",
				                      mapped_xc7_pre, effective_no_flatten ? " --keep-hierarchy" : "", inc_flags,
				                      mapped_xc7_flags, slang_param_flags, target_mod, file_args)
				        : std::format("read_verilog -sv{}{}{}", inc_flags, file_args, chparam_cmds);
				const std::string cmd = std::format(
				    "{}{} -q -p {} 2>&1",
				    fs_utils::escape_shell_arg(yosys_bin),
				    use_slang ? verilog::fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
				    fs_utils::escape_shell_arg(std::format("{}; {}", read_cmd, synth_pass)));

				std::string y_out;
				{
					verilog::verilog_sim_build_cache::scoped_eda_permit permit(
					    verilog::verilog_sim_build_cache::get_instance());
					y_out = fs_utils::execute_command_sync(
					    cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
				}
				std::error_code ec;
				if (!fs::exists(out_json_path, ec) || fs::file_size(out_json_path, ec) == 0) {
					out_err = std::format("Yosys synthesis failed for `{}`:\n{}", target_mod, y_out);
					return false;
				}
			}
			return true;
		};

		// Step 1: Mapped FPGA/ASIC synthesis (working tree) — skipped in fast `smells_only` mode
		if (!args_.smells_only) {
			std::string synth_err;
			if (!run_mapped_synth(active_sources, project_root, std::format("Area synthesis ({})", target_mod),
			                      mapped_json, synth_err)) {
				out_summary = std::format("Yosys synthesis failed for {}", target_mod);
				set_failure(ctx, out_summary);
				return std::format("Error: {}", synth_err);
			}

			// Save synthesis metadata for optional git_ref baseline comparison below
			synth_yosys_bin = yosys_bin;
			synth_target_mod = target_mod;
			synth_safe_yosys_args = safe_yosys_args;
			synth_quoted_liberty = quoted_liberty;
			synth_liberty_path = liberty_path;
			synth_clock_period_ps = clock_period_ps;
			synth_slang_param_flags = slang_param_flags;
			synth_chparam_cmds = chparam_cmds;
			synth_scan_dir = scan_root.string();
			synth_use_slang = use_slang;
			synth_no_flatten = effective_no_flatten;
			synth_no_abc9 = effective_no_abc9;

			// Parse mapped netlist (Phase 1)
			std::string parse_err;
			if (!verilog::verilog_area_analyzer::analyze_mapped_netlist_file(
			        mapped_json.string(), target_mod, project_root, report, parse_err, liberty_path, args_.max_depth)) {
				out_summary = parse_err;
				set_failure(ctx, parse_err);
				return std::format("Error: {}", parse_err);
			}
		} else {
			report.module_name = target_mod;
		}

		// Step 2 (Phase 2): Fast pre-ABC RTLIL smell pass ($pmux crossbars & missed RAM inference)
		if ((args_.smells || args_.smells_only) && !handle.is_cancelled()) {
			handle.set_stage(std::format("Scanning RTL area smells ({})", target_mod));
			std::string quoted_pre_abc;
			if (verilog::fpga_project_settings::quote_yosys_path(pre_abc_json.string(), quoted_pre_abc, qerr)) {
				const std::string_view smell_xc7_pre =
				    verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd(effective_target);
				const std::string smell_xc7_flags =
				    verilog::fpga_project_settings::yosys_xilinx_slang_flags(effective_target, yosys_bin);
				const std::string read_cmd =
				    use_slang
				        ? std::format("{}read_slang --single-unit --keep-hierarchy{}{}{} --top {}{}",
				                      smell_xc7_pre, yosys_inc_flags, smell_xc7_flags, slang_param_flags, target_mod,
				                      yosys_file_args)
				        : std::format("read_verilog -sv{}{}{}", yosys_inc_flags, yosys_file_args, chparam_cmds);
				// Run opt_muxtree + opt_dff + opt_expr before dumping so `if (rst)` muxes absorb into
				// FF reset pins and identity/dead decode branches collapse before line-weight estimation.
				const std::string smell_script = std::format(
				    "{}; hierarchy -check -top {}; proc; opt_expr; opt_muxtree; opt_clean; opt_dff; opt_expr; opt_clean; memory_dff; opt_clean; write_json {}",
				    read_cmd, target_mod, quoted_pre_abc);
				const std::string smell_cmd = std::format(
				    "{}{} -q -p {} 2>&1",
				    fs_utils::escape_shell_arg(yosys_bin),
				    use_slang ? verilog::fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
				    fs_utils::escape_shell_arg(smell_script));

				(void)fs_utils::execute_command_sync(
				    smell_cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
				(void)verilog::verilog_area_analyzer::analyze_pre_abc_smells_file(
				    pre_abc_json.string(), target_mod, project_root, report);
			}
		}
	}
	report.smells_only = args_.smells_only;

	// Annotate display module name with active parameter overrides (e.g. "mem_subsystem #(NUM_SLOTS=8)")
	// and isolate per-parameter-set delta snapshots so NUM_SLOTS=8 doesn't skew deltas against NUM_SLOTS=4.
	std::string snap_tag = sanitize_tag(report.module_name);
	if (report.is_asic) {
		snap_tag += "_" + sanitize_tag(effective_target);
	}
	if (args_.max_depth > 1) {
		snap_tag += std::format("_d{}", args_.max_depth);
	}
	if (!args_.parameters.empty()) {
		std::string p_list;
		for (const auto &[pk, pv] : args_.parameters) {
			if (!p_list.empty()) p_list += ", ";
			p_list += std::format("{}={}", pk, pv);
		}
		report.module_name = std::format("{} #({})", report.module_name, p_list);
		snap_tag += "_" + verilog::yosys_ooc_synthesizer::hash_cache_key(p_list).substr(0, 8);
	}

	// Apply baseline delta: either against an explicit git_ref (cached per commit SHA) or against previous run
	const fs::path proj_tmp = fs::path(fs_utils::get_project_tmp_dir());
	std::error_code ec;
	if (!proj_tmp.empty()) {
		fs::create_directories(proj_tmp, ec);
	}
	const fs::path prev_snap_path = proj_tmp.empty() ? fs::path{} : (proj_tmp / std::format("area_prev_{}.json", snap_tag));

	if (!args_.git_ref.empty() && args_.safe_netlist.empty() && !synth_target_mod.empty()) {
		auto trim_first_line = [](std::string_view s) -> std::string {
			size_t nl = s.find('\n');
			std::string line = (nl == std::string_view::npos) ? std::string(s) : std::string(s.substr(0, nl));
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
				line.pop_back();
			}
			return line;
		};
		std::string git_bin = fs_utils::find_executable("git");
		if (git_bin.empty()) {
			out_summary = "git executable not found on PATH";
			set_failure(ctx, out_summary);
			return "Error: `git` executable not found on PATH (required for `git_ref` area diff).";
		}

		// Resolve git toplevel and verify git_ref resolves to a commit
		std::string top_out = fs_utils::execute_command_sync(
		    std::format("{} -C {} rev-parse --show-toplevel 2>&1",
		                fs_utils::escape_shell_arg(git_bin), fs_utils::escape_shell_arg(project_root)),
		    10, [&handle]() { return handle.is_cancelled(); });
		if (top_out.find("Process exited with code 0") == std::string::npos) {
			out_summary = "Not a git repository";
			set_failure(ctx, out_summary);
			return std::format("Error: `{}` is not inside a git repository (required for `git_ref`).", project_root);
		}
		fs::path git_root(trim_first_line(top_out));

		std::string rev_out = fs_utils::execute_command_sync(
		    std::format("{} -C {} rev-parse --short --verify {} 2>&1",
		                fs_utils::escape_shell_arg(git_bin),
		                fs_utils::escape_shell_arg(git_root.string()),
		                fs_utils::escape_shell_arg(args_.git_ref + "^{commit}")),
		    10, [&handle]() { return handle.is_cancelled(); });
		if (rev_out.find("Process exited with code 0") == std::string::npos) {
			out_summary = std::format("Invalid git_ref '{}'", args_.git_ref);
			set_failure(ctx, out_summary);
			return std::format("Error: Git revision `{}` could not be resolved to a commit.\n{}",
			                   args_.git_ref, trim_first_line(rev_out));
		}
		const std::string resolved_sha = trim_first_line(rev_out);
		const std::string baseline_label = std::format("{} ({})", args_.git_ref, resolved_sha);

		const fs::path cache_root = proj_tmp.empty() ? get_sandbox_safe_tmp_dir(project_root) : proj_tmp;
		const fs::path git_snap_path =
		    cache_root / std::format("area_git_{}_{}_{}.json", snap_tag, sanitize_tag(effective_target),
		                             sanitize_tag(resolved_sha));

		if (!fs::exists(git_snap_path, ec)) {
			// Cache miss for this commit SHA: extract git_ref RTL into an isolated temp dir and
			// synthesize it using the shared OOC cache (unmodified submodules are instant cache hits).
			static std::atomic<uint64_t> git_seq{0};
			const fs::path work_tmp = get_sandbox_safe_tmp_dir(project_root);
			const fs::path git_work = work_tmp / std::format("area_git_work_{}_{}_{}", sanitize_tag(synth_target_mod),
			                                                 static_cast<long>(getpid()),
			                                                 git_seq.fetch_add(1, std::memory_order_relaxed));
			fs::path gold_tree = git_work / "tree";
			fs::create_directories(gold_tree, ec);
			struct scoped_dir_cleanup {
				fs::path dir;
				~scoped_dir_cleanup()
				{
					std::error_code rm_ec;
					if (!dir.empty()) fs::remove_all(dir, rm_ec);
				}
			} git_cleanup{git_work};

			fs::path canon_git_root = fs::weakly_canonical(git_root, ec);
			ec.clear();
			fs::path canon_scan = fs::weakly_canonical(synth_scan_dir, ec);
			ec.clear();
			fs::path scan_rel = fs::relative(canon_scan, canon_git_root, ec);
			std::string scan_rel_str = (!ec && !scan_rel.empty() && scan_rel != "." &&
			                            !scan_rel.generic_string().starts_with(".."))
			                               ? scan_rel.generic_string()
			                               : std::string(".");
			ec.clear();

			handle.set_stage(std::format("Extracting {} ({}) for area baseline", args_.git_ref, resolved_sha));
			std::string archive_cmd =
			    (scan_rel_str == ".")
			        ? std::format("{} -C {} archive {} | tar -x -C {} 2>&1",
			                      fs_utils::escape_shell_arg(git_bin),
			                      fs_utils::escape_shell_arg(canon_git_root.string()),
			                      fs_utils::escape_shell_arg(args_.git_ref),
			                      fs_utils::escape_shell_arg(gold_tree.string()))
			        : std::format("{} -C {} archive {} -- {} | tar -x -C {} 2>&1",
			                      fs_utils::escape_shell_arg(git_bin),
			                      fs_utils::escape_shell_arg(canon_git_root.string()),
			                      fs_utils::escape_shell_arg(args_.git_ref),
			                      fs_utils::escape_shell_arg(scan_rel_str),
			                      fs_utils::escape_shell_arg(gold_tree.string()));
			std::string arch_out = fs_utils::execute_command_sync(
			    archive_cmd, 30, [&handle]() { return handle.is_cancelled(); });
			if (arch_out.find("Process exited with code 0") == std::string::npos) {
				out_summary = "git archive failed";
				set_failure(ctx, out_summary);
				return std::format("Error: Failed to extract RTL from git revision `{}`:\n{}", args_.git_ref, arch_out);
			}

			fs::path gold_scan_root = (scan_rel_str == ".") ? gold_tree : (gold_tree / scan_rel_str);
			if (!fs::exists(gold_scan_root, ec)) {
				gold_scan_root = gold_tree;
				ec.clear();
			}
			std::vector<std::string> base_all =
			    verilog::verilog_module_scanner::find_synthesizable_files(gold_scan_root.string());
			auto base_disc = verilog::verilog_module_scanner::discover_modules_in_files(base_all);
			std::vector<std::string> base_sources =
			    verilog::verilog_module_scanner::collect_hierarchy_sources(synth_target_mod, base_all, base_disc);
			if (base_sources.empty()) {
				base_sources = base_all;
			}
			verilog::verilog_module_scanner::order_sources_packages_first(base_sources);

			const fs::path base_mapped_json = git_work / "base_mapped.json";
			const auto base_inc_dirs =
			    verilog::fpga_project_settings::collect_include_dirs(gold_tree.string(), cfg.sv_path, base_sources);
			const std::string base_inc_flags =
			    verilog::fpga_project_settings::format_yosys_include_flags(base_inc_dirs);

			bool base_ran_ooc = false;
			handle.set_stage(std::format("Baseline area synthesis {} ({})", synth_target_mod, resolved_sha));
			if (synth_no_flatten) {
				verilog::yosys_ooc_result ooc_res;
				verilog::yosys_ooc_synthesizer::synthesize(
				    verilog::yosys_ooc_options{
				        .yosys_bin = synth_yosys_bin,
				        .use_slang = synth_use_slang,
				        .yosys_inc_flags = base_inc_flags,
				        .source_files = base_sources,
				        .target = effective_target,
				        .top_module = synth_target_mod,
				        .out_json_path = base_mapped_json.string(),
				        .safe_yosys_args = synth_safe_yosys_args,
				        .quoted_liberty_file = synth_quoted_liberty,
				        .clock_period_ps = synth_clock_period_ps,
				        .parameters = args_.parameters,
				        .no_abc9 = synth_no_abc9,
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
					base_ran_ooc = true;
					if (!ooc_res.ok) {
						out_summary = std::format("Baseline OOC synthesis failed at {}", baseline_label);
						set_failure(ctx, out_summary);
						return std::format("Error: {}:\n{}", out_summary, ooc_res.combined_log);
					}
				}
			}

			if (!base_ran_ooc) {
				std::string q_base_json, q_err;
				if (!verilog::fpga_project_settings::quote_yosys_path(base_mapped_json.string(), q_base_json, q_err)) {
					out_summary = q_err;
					set_failure(ctx, q_err);
					return std::format("Error: {}", q_err);
				}
				std::string base_file_args;
				for (const auto &src : base_sources) {
					std::string qsrc;
					if (!verilog::fpga_project_settings::quote_yosys_path(src, qsrc, q_err)) {
						out_summary = q_err;
						set_failure(ctx, q_err);
						return std::format("Error: {}", q_err);
					}
					base_file_args += " " + qsrc;
				}
				std::string synth_pass = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
				    .target = effective_target,
				    .top_module = synth_target_mod,
				    .quoted_out_json = q_base_json,
				    .safe_yosys_args = synth_safe_yosys_args,
				    .quoted_liberty_file = synth_quoted_liberty,
				    .clock_period_ps = synth_clock_period_ps,
				    .no_flatten = synth_no_flatten,
				    .no_abc9 = synth_no_abc9,
				    .run_check = false,
				});
				if (synth_pass.empty()) {
					synth_pass = std::format(
					    "hierarchy -check -top {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; "
					    "abc -lut 4 -dress; flatten; opt_clean; write_json {}",
					    synth_target_mod, q_base_json);
				}
				const std::string_view base_xc7_pre =
				    verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd(effective_target);
				const std::string base_xc7_flags =
				    verilog::fpga_project_settings::yosys_xilinx_slang_flags(effective_target, synth_yosys_bin);
				const std::string read_cmd =
				    synth_use_slang
				        ? std::format("{}read_slang --single-unit{}{}{}{} --top {}{}",
				                      base_xc7_pre, synth_no_flatten ? " --keep-hierarchy" : "", base_inc_flags,
				                      base_xc7_flags, synth_slang_param_flags, synth_target_mod, base_file_args)
				        : std::format("read_verilog -sv{}{}{}", base_inc_flags, base_file_args, synth_chparam_cmds);
				const std::string cmd = std::format(
				    "{}{} -q -p {} 2>&1",
				    fs_utils::escape_shell_arg(synth_yosys_bin),
				    synth_use_slang ? verilog::fpga_project_settings::yosys_slang_cli_flag(synth_yosys_bin) : std::string_view{},
				    fs_utils::escape_shell_arg(std::format("{}; {}", read_cmd, synth_pass)));

				std::string y_out;
				{
					verilog::verilog_sim_build_cache::scoped_eda_permit permit(
					    verilog::verilog_sim_build_cache::get_instance());
					y_out = fs_utils::execute_command_sync(
					    cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
				}
				if (!fs::exists(base_mapped_json, ec) || fs::file_size(base_mapped_json, ec) == 0) {
					out_summary = std::format("Baseline synthesis failed at {}", baseline_label);
					set_failure(ctx, out_summary);
					return std::format("Error: Baseline Yosys synthesis for `{}` at `{}` failed:\n{}",
					                   synth_target_mod, baseline_label, y_out);
				}
			}

			verilog::area_analysis_report base_report;
			base_report.target = effective_target;
			base_report.device = cfg.device;
			base_report.capacity = report.capacity;
			std::string base_parse_err;
			if (!verilog::verilog_area_analyzer::analyze_mapped_netlist_file(
			        base_mapped_json.string(), synth_target_mod, gold_tree.string(), base_report, base_parse_err,
			        synth_liberty_path, args_.max_depth)) {
				out_summary = base_parse_err;
				set_failure(ctx, base_parse_err);
				return std::format("Error: Failed to parse baseline area netlist at `{}`: {}", baseline_label,
				                   base_parse_err);
			}
			verilog::verilog_area_analyzer::save_snapshot_file(git_snap_path.string(), base_report);
		}

		(void)verilog::verilog_area_analyzer::apply_snapshot_file(git_snap_path.string(), baseline_label, report);
		if (!prev_snap_path.empty()) {
			verilog::verilog_area_analyzer::save_snapshot_file(prev_snap_path.string(), report);
		}
	} else if (!args_.smells_only && !prev_snap_path.empty()) {
		verilog::verilog_area_analyzer::apply_and_update_previous_snapshot(prev_snap_path.string(), report);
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
	if (report.smells_only) {
		out_summary = std::format("Area smells (pre-ABC) {}: {} hotspots, {} smells",
		                          report.module_name, report.hotspots.size(),
		                          report.pmux_smells.size() + report.ram_smells.size());
	} else if (report.is_asic) {
		out_summary = std::format("ASIC area {}: {:.1f} µm² ({} cells, {} FFs)",
		                          report.module_name, report.totals.area_um2, report.totals.stdcells, report.totals.ffs);
	} else {
		out_summary = std::format("Area info {}: {} LUTs, {} FFs",
		                          report.module_name, report.totals.luts, report.totals.ffs);
	}
	return verilog::verilog_area_analyzer::format_summary_markdown(
	    report, args_.top_instances, args_.top_lines, /*max_smells=*/5, "system://verilog/area.md", vfs_per_mod);
}

} // namespace tools
