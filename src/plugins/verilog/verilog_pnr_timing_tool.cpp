#include "plugins/verilog/verilog_pnr_timing_tool.h"
#include "plugins/verilog/nextpnr_timing_analyzer.h"
#include "plugins/verilog/opensta_timing_analyzer.h"
#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "fs_utils.h"

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <vector>

namespace tools
{

namespace fs = std::filesystem;

namespace
{

bool is_headline_pnr_resource(std::string_view name) noexcept
{
	return name == "TRELLIS_COMB" || name == "TRELLIS_FF" || name == "LUT4" ||
	       name == "DP16KD" || name == "MULT18X18D" || name == "CCU2C" ||
	       name == "ICESTORM_LC" || name == "ICESTORM_RAM" || name == "SB_MAC16" ||
	       name == "TRELLIS_SLICE";
}

std::string update_and_format_pnr_delta(const std::string &module_name,
                                        const verilog::nextpnr_timing_analyzer &analyzer)
{
	if (!verilog::fpga_project_settings::is_valid_verilog_identifier(module_name)) {
		return "";
	}
	const fs::path cache_path = fs::path(fs_utils::get_project_tmp_dir()) / std::format("pnr_last_{}.json", module_name);

	// Capture current run metrics
	double cur_fmax = 0.0;
	std::string cur_domain;
	if (!analyzer.clock_domains().empty()) {
		cur_fmax = analyzer.clock_domains().front().achieved_mhz;
		cur_domain = analyzer.clock_domains().front().domain_name;
	}
	std::map<std::string, int64_t> cur_res;
	for (const auto &u : analyzer.utilization()) {
		if (is_headline_pnr_resource(u.resource_name) && u.used > 0) {
			cur_res[u.resource_name] = static_cast<int64_t>(u.used);
		}
	}

	std::string delta_banner;
	std::error_code ec;
	if (fs::is_regular_file(cache_path, ec)) {
		try {
			std::ifstream ifs(cache_path, std::ios::binary);
			if (ifs) {
				nlohmann::json prev = nlohmann::json::parse(ifs);
				std::vector<std::string> parts;
				if (prev.contains("fmax_mhz") && prev["fmax_mhz"].is_number() && cur_fmax > 0.0) {
					const double prev_fmax = prev["fmax_mhz"].get<double>();
					if (prev_fmax > 0.0) {
						const double df = cur_fmax - prev_fmax;
						parts.push_back(std::format("Fmax **{:.2f} MHz** ({:+.2f} MHz)", cur_fmax, df));
					}
				}
				if (prev.contains("resources") && prev["resources"].is_object()) {
					std::set<std::string> all_keys;
					for (const auto &[k, _] : cur_res) {
						all_keys.insert(k);
					}
					for (const auto &[k, v] : prev["resources"].items()) {
						if (v.is_number_integer()) {
							all_keys.insert(k);
						}
					}
					for (const auto &k : all_keys) {
						const int64_t cur_v = cur_res.contains(k) ? cur_res[k] : 0;
						const int64_t prev_v = (prev["resources"].contains(k) && prev["resources"][k].is_number_integer())
						                       ? prev["resources"][k].get<int64_t>()
						                       : 0;
						if (cur_v == 0 && prev_v == 0) {
							continue;
						}
						const int64_t dv = cur_v - prev_v;
						parts.push_back(std::format("`{}` {} ({:+d})", k, cur_v, dv));
					}
				}
				if (!parts.empty()) {
					delta_banner = std::format("> **Delta vs. Previous PnR (`{}`)**: ", module_name);
					for (size_t i = 0; i < parts.size(); ++i) {
						if (i > 0) {
							delta_banner += ", ";
						}
						delta_banner += parts[i];
					}
					delta_banner += "\n\n";
				}
			}
		} catch (...) {
		}
	}

	// Persist current snapshot for the next run
	try {
		nlohmann::json snap;
		snap["module"] = module_name;
		snap["clock_domain"] = cur_domain;
		snap["fmax_mhz"] = cur_fmax;
		nlohmann::json res_obj = nlohmann::json::object();
		for (const auto &[k, v] : cur_res) {
			res_obj[k] = v;
		}
		snap["resources"] = std::move(res_obj);
		std::ofstream ofs(cache_path, std::ios::binary | std::ios::trunc);
		if (ofs) {
			ofs << snap.dump(2) << "\n";
		}
	} catch (...) {
	}

	return delta_banner;
}

} // namespace

verilog_pnr_timing_tool::verilog_pnr_timing_tool(verilog_pnr_timing_args args)
	: agentlib::llm_tool_action("Analyzing physical place-and-route timing"),
	  args_(std::move(args))
{
}

bool verilog_pnr_timing_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_pnr_timing_tool::execute(agentlib::tool_context &ctx)
{
	// Fast path: pre-existing timing report parses quickly inline
	if (!args_.safe_timing_report.empty()) {
		agentlib::background_task_handle noop;
		bool ok = false;
		std::string summary;
		std::string out = execute_with_handle(ctx, noop, ok, summary);
		if (ok) set_success(ctx); else set_failure(ctx, summary);
		return out;
	}

	std::string target_label = args_.requested_module.empty() ? "top module" : args_.requested_module;
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
		"pnr", "verilog_pnr_timing", target_label, effective_wait, wait_is_default, ctx,
		[self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
			agentlib::tool_context worker_ctx;
			worker_ctx.fs_security = fs_sec;
			worker_ctx.is_cli_mode = is_cli;
			verilog_pnr_timing_tool worker_tool(self_args);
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
		set_failure(ctx, run_res.status_text.empty() ? "PnR timing failed" : run_res.status_text);
	}
	return run_res.output;
}

std::string verilog_pnr_timing_tool::execute_with_handle(agentlib::tool_context &ctx,
                                                         agentlib::background_task_handle &handle,
                                                         bool &out_ok,
                                                         std::string &out_summary)
{
	out_ok = false;
	verilog::nextpnr_timing_analyzer analyzer;
	std::string err;

	// Mode 1: Pre-existing timing report provided
	if (!args_.safe_timing_report.empty()) {
		if (!analyzer.load_from_files(args_.safe_timing_report, args_.safe_netlist, err)) {
			out_summary = err;
			set_failure(ctx, err);
			return std::format("Error loading timing report '{}': {}", args_.safe_timing_report, err);
		}
		out_ok = true;
		set_success(ctx);
		return analyzer.generate_timing_markdown(args_.reg_to_reg_only, args_.group_by_sink, args_.top_k, args_.collapse, args_.verbose, args_.show_code);
	}

	// Mode 2: On-demand place-and-route
	std::string project_root = ctx.fs_security.get_working_directory().string();
	if (project_root.empty()) {
		project_root = ".";
	}

	verilog::fpga_target_config cfg;
	std::string load_err;
	verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);
	if (!args_.target_override.empty() && args_.target_override != cfg.target) {
		cfg.target = args_.target_override;
		cfg.device.clear();
		cfg.package.clear();
		cfg.pcf_file.clear();
	}

	auto sys_tools = verilog::fpga_project_settings::detect_system_tools();
	auto pcfs = verilog::fpga_project_settings::scan_pcf_files(project_root);

	// If target is unset but only 1 nextpnr tool exists on system, auto-default
	if (cfg.target.empty() && sys_tools.available_targets.size() == 1) {
		cfg.target = sys_tools.available_targets.front();
	}
	if (verilog::fpga_project_settings::is_xc7_target(cfg.target) && cfg.device.empty()) {
		if (!sys_tools.himbaechel_xilinx_chipdbs.empty()) {
			// Prefer xc7a100t if installed, otherwise use the first discovered himbaechel chipdb
			std::string picked = fs::path(sys_tools.himbaechel_xilinx_chipdbs.front()).stem().string();
			for (const auto &cdb : sys_tools.himbaechel_xilinx_chipdbs) {
				if (cdb.find("xc7a100t") != std::string::npos) {
					picked = "xc7a100t";
					break;
				}
			}
			if (picked.starts_with("chipdb-")) {
				picked = picked.substr(7);
			}
			cfg.device = picked;
		} else if (!sys_tools.xilinx_chipdbs.empty()) {
			cfg.device = fs::path(sys_tools.xilinx_chipdbs.front()).stem().string();
		}
	}

	std::string configured_top = cfg.top_module;
	if (!args_.requested_module.empty() && cfg.top_module.empty()) {
		cfg.top_module = args_.requested_module;
	}

	const bool is_asic = verilog::fpga_project_settings::is_asic_target(cfg.target);
	std::vector<std::string> missing;
	if (!is_asic && !verilog::fpga_project_settings::is_complete(cfg, missing)) {
		out_ok = true;
		out_summary = "FPGA project settings incomplete (setup guidance)";
		set_success(ctx, out_summary);
		return verilog::fpga_project_settings::format_guidance(project_root, cfg, sys_tools, pcfs);
	}

	// If constraint file not configured, auto-pick only when a single target-matching file exists
	if (cfg.pcf_file.empty()) {
		const std::string_view want_ext =
		    (cfg.target == "ecp5") ? ".lpf" :
		    verilog::fpga_project_settings::is_xc7_target(cfg.target) ? ".xdc" : ".pcf";
		std::vector<std::string> matching_cstr;
		for (const auto &p : pcfs) {
			if (fs::path(p).extension() == want_ext) {
				matching_cstr.push_back(p);
			}
		}
		if (matching_cstr.size() == 1) {
			cfg.pcf_file = matching_cstr.front();
		}
	}
	if (!cfg.pcf_file.empty()) {
		std::string safe_pcf;
		std::string pcf_err;
		if (!ctx.fs_security.validate_access(cfg.pcf_file, agentlib::access_type::read, safe_pcf, pcf_err) ||
		    !fs_utils::is_regular_file(safe_pcf)) {
			out_summary = pcf_err.empty() ? "Invalid pcf_file" : pcf_err;
			set_failure(ctx, out_summary);
			return std::format("Error: Invalid `pcf_file` in project configuration: {}",
			                   pcf_err.empty() ? cfg.pcf_file : pcf_err);
		}
		cfg.pcf_file = safe_pcf;
	}

	// Gather synthesizable RTL files
	fs::path scan_root;
	bool can_scan_dir = true;
	if (!args_.safe_file.empty()) {
		scan_root = fs::path(args_.safe_file).parent_path();
		std::error_code ec;
		fs::path canon_proj = fs::weakly_canonical(fs::path(project_root), ec);
		fs::path canon_scan = fs::weakly_canonical(scan_root, ec);
		const bool in_proj = fs_utils::is_path_within_root(canon_scan, canon_proj);
		const bool strictly_in_proj = in_proj && canon_scan != canon_proj;
		auto is_rtl_root_dir = [&](const fs::path &d) {
			std::string fname = d.filename().string();
			std::error_code lec;
			return fname == "sv" || fname == "src" || fname == "rtl" ||
			       (!cfg.sv_path.empty() && fname == cfg.sv_path) ||
			       fs::equivalent(d, fs::path(project_root), lec);
		};
		if (strictly_in_proj && scan_root.has_parent_path() && !is_rtl_root_dir(scan_root)) {
			scan_root = scan_root.parent_path();
		}
		can_scan_dir = in_proj;
	} else if (!cfg.sv_path.empty()) {
		scan_root = fs::path(project_root) / cfg.sv_path;
	} else {
		scan_root = fs::path(project_root);
	}

	std::vector<std::string> sources = can_scan_dir ? verilog::verilog_module_scanner::find_synthesizable_files(scan_root)
	                                                : std::vector<std::string>{};
	for (const auto &extra : verilog::fpga_project_settings::expand_extra_sources(project_root, cfg.extra_sources)) {
		if (std::find(sources.begin(), sources.end(), extra) == sources.end()) {
			sources.push_back(extra);
		}
	}
	if (sources.empty() && !args_.safe_file.empty()) {
		sources.push_back(args_.safe_file);
	}

	if (sources.empty()) {
		set_failure(ctx, "No synthesizable RTL source files found");
		return "Error: No synthesizable SystemVerilog/Verilog source files found in workspace.";
	}

	std::string submodule_banner;
	if (!args_.requested_module.empty()) {
		std::string resolved_mod = verilog::verilog_module_scanner::resolve_module_name(
			args_.requested_module, args_.safe_file, sources);
		if (!resolved_mod.empty()) {
			cfg.top_module = resolved_mod;
			if (!configured_top.empty() && resolved_mod != configured_top) {
				// Out-of-context submodule PnR: omit top-level PCF pin constraints so nextpnr places submodule I/Os freely
				cfg.pcf_file.clear();
				submodule_banner = std::format(
					"> [!NOTE] **Out-of-Context Submodule PnR (`{}`)**: Analyzed submodule `{}` with unconstrained I/O placement (configured project `top_module` is `{}`).\n\n",
					resolved_mod, resolved_mod, configured_top);
			}
		}
	}

	const auto file_pragmas = verilog::fpga_project_settings::parse_synth_pragmas_for_module(cfg.top_module, sources);
	cfg.no_flatten = args_.no_flatten.value_or(file_pragmas.no_flatten.value_or(cfg.no_flatten));
	cfg.no_abc9 = args_.no_abc9.value_or(file_pragmas.no_abc9.value_or(cfg.no_abc9));

	if (is_asic) {
		if (cfg.top_module.empty()) {
			out_summary = "No target module specified";
			set_failure(ctx, out_summary);
			return "Error: No target module specified for ASIC OpenSTA timing. Pass `module=\"<name>\"` or set `top_module` in `turbostar.json`.";
		}
		verilog::opensta_timing_report sta_report;
		handle.set_stage(std::format("ASIC OpenSTA timing ({})", cfg.top_module));
		if (!verilog::opensta_timing_analyzer::synthesize_and_analyze(
		        cfg, sources, project_root, args_.top_k, args_.timeout_sec, sta_report, err,
		        [&handle]() { return handle.is_cancelled(); },
		        [&handle](int64_t done, int64_t total, std::string_view stage) {
			        handle.set_progress(done, total, stage);
		        })) {
			out_summary = err;
			set_failure(ctx, err);
			return std::format("ASIC OpenSTA timing failed: {}", err);
		}
		out_ok = true;
		out_summary = sta_report.has_timing_paths
		                  ? std::format("ASIC OpenSTA {}: {:.1f} MHz ({:.1f} µm²)", cfg.top_module,
		                                sta_report.estimated_fmax_mhz, sta_report.area.totals.area_um2)
		                  : std::format("ASIC OpenSTA {} complete", cfg.top_module);
		set_success(ctx);
		return verilog::opensta_timing_analyzer::format_markdown(sta_report, args_.top_k, args_.show_code);
	}

	handle.set_stage(std::format("Synthesizing & routing {}", cfg.top_module));
	if (!analyzer.synthesize_and_route(
	        cfg, sources, err, args_.timeout_sec,
	        [&handle]() { return handle.is_cancelled(); },
	        args_.seeds,
	        [&handle](int64_t done, int64_t total, std::string_view stage) {
		        handle.set_progress(done, total, stage);
	        })) {
		out_summary = err;
		set_failure(ctx, err);
		return std::format("On-demand synthesis and place-and-route failed: {}", err);
	}

	out_ok = true;
	out_summary = std::format("PnR timing completed for {}", cfg.top_module);
	set_success(ctx);
	std::string delta_banner = update_and_format_pnr_delta(cfg.top_module, analyzer);
	return submodule_banner + delta_banner + analyzer.generate_timing_markdown(args_.reg_to_reg_only, args_.group_by_sink, args_.top_k, args_.collapse, args_.verbose, args_.show_code);
}
} // namespace tools
