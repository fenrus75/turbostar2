#include "plugins/verilog/verilog_project_settings_validator.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "agentlib/tool_registry.h"
#include "fs_utils.h"

namespace tools
{

std::string verilog_project_settings_validator::get_description() const
{
	return "Inspects host EDA toolchain status and inspects or updates FPGA hardware project configuration "
	       "(persisted in turbostar.json or project.json). "
	       "Call with no parameters (or action='get') at the start of a session to check which EDA tools are installed "
	       "(Verilator, verilator_coverage, C++ compiler/make/ccache, Yosys, nextpnr targets, SymbiYosys sby, "
	       "SMT solvers, and optional tools like eqy/openFPGALoader/verible/cocotb) along with versions, paths, "
	       "remediation hints for missing tools, current project settings, and discovered PCF constraint files. "
	       "Call with configuration parameters (or action='set') to update and save project settings.";
}

nlohmann::json verilog_project_settings_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"action", {
				{"type", "string"},
				{"enum", {"get", "set", "init"}},
				{"description", "Optional action: 'get' to inspect current configuration and environment (default), 'set' to update, or 'init' to scaffold a SystemVerilog project template (AGENTS.md, turbostar.json, starter RTL/TB)."}
			}},
			{"target", {
				{"type", "string"},
				{"description", "Target FPGA architecture (e.g. 'ice40', 'ecp5', 'xc7'/'artix7', 'generic')."}
			}},
			{"device", {
				{"type", "string"},
				{"description", "FPGA device part or flag (e.g. 'hx8k', 'lp8k', '--hx8k')."}
			}},
			{"package", {
				{"type", "string"},
				{"description", "FPGA package type or flag (e.g. 'cb132', 'sg48', '--package cb132')."}
			}},
			{"top_module", {
				{"type", "string"},
				{"description", "Synthesizable top-level SystemVerilog module name (e.g. 'main' or 'top')."}
			}},
			{"freq_mhz", {
				{"type", "number"},
				{"description", "Target clock frequency in MHz (e.g. 60.0)."}
			}},
			{"pcf_file", {
				{"type", "string"},
				{"description", "Path to physical pin constraint file (*.pcf for iCE40, *.lpf for ECP5, *.xdc for Artix-7/XC7), e.g. 'constraints/alchitry_au_plus.xdc'. Aliases: xdc_file, lpf_file, constraint_file."}
			}},
			{"sv_path", {
				{"type", "string"},
				{"description", "Root directory for synthesizable SystemVerilog/Verilog sources (e.g. 'sv', 'rtl', or 'src')."}
			}},
			{"default_sv_path", {
				{"type", "string"},
				{"description", "Alias for sv_path."}
			}},
			{"yosys_synth_args", {
				{"type", "string"},
				{"description", "Optional extra synthesis arguments for Yosys (e.g. '-abc9')."}
			}},
			{"nextpnr_args", {
				{"type", "string"},
				{"description", "Optional extra place-and-route arguments for nextpnr (e.g. '--placer-heap-timingweight 30 --promote-logic')."}
			}},
			{"sby_path", {
				{"type", "string"},
				{"description", "Optional explicit path to the SymbiYosys (sby) executable (e.g. '~/external/oss-cad-suite/bin/sby')."}
			}},
			{"toggle_info", {
				{"type", "string"},
				{"enum", {"always", "coverage", "never"}},
				{"description", "Switching-activity / toggle-count reporting mode for verilog_simulate: 'coverage' (default, collected whenever coverage=true at zero extra cost), 'always' (instrument every sim run), or 'never' (disable)."}
			}},
			{"port_depth_goal", {
				{"type", "integer"},
				{"description", "Max port-boundary LUT depth for // [timing: ...] annotations (default: 20). Ports with 0 layers show '0', 1..goal show stable 'comb' (preventing jitter/edit churn), and >goal show exact depth with '!'. Set 0 to always show exact depths."}
			}},
			{"no_flatten", {
				{"type", "boolean"},
				{"description", "Optional. When true, keep module hierarchy during Yosys LUT mapping (-noflatten, flattening only after mapping for JSON output) across verilog_compile, verilog_pnr_timing, and verilog_logic_depth. Speeds up large designs and avoids abc9 hangs (default: false)."}
			}},
			{"no_abc9", {
				{"type", "boolean"},
				{"description", "Optional. When true, replace Yosys abc9 with classic abc -lut {4,6} (splitting synth_<target> around map_luts for Yosys 0.71+) across verilog_compile, verilog_pnr_timing, and verilog_logic_depth (default: false)."}
			}},
			{"init", {
				{"type", "boolean"},
				{"description", "Optional. When true (or action='init'), scaffold the embedded SystemVerilog project template (AGENTS.md, turbostar.json, .gitignore, plus starter src/top.sv and tb/top_tb.sv if no RTL exists yet). Existing files are skipped safely unless force=true."}
			}},
			{"minimal", {
				{"type", "boolean"},
				{"description", "Optional (with init=true). Only write AGENTS.md, turbostar.json, and .gitignore without starter RTL/testbench files."}
			}},
			{"force", {
				{"type", "boolean"},
				{"description", "Optional (with init=true). Overwrite existing template files instead of skipping them (default: false)."}
			}},
			{"project_name", {
				{"type", "string"},
				{"description", "Optional (with init=true). Project name substituted for @@PROJECT_NAME@@ in AGENTS.md (defaults to workspace directory name)."}
			}},
			{"extra_sources", {
				{"type", "array"},
				{"items", {{"type", "string"}}},
				{"description", "Optional list of project-relative board top-level or vendored IP files/directories outside sv_path (e.g. ['boards/alchitry_au_plus', 'ip/uberddr3']) to include in Yosys synthesis, PnR, and area analysis without pulling them into unit testbenches or formal runs. Pass [] to clear."}
			}},
			{"post_fasm_script", {
				{"type", "string"},
				{"description", "Optional project-relative shell script executed on build/<module>.fasm before bitstream packing (receives FASM path as $1 and PART in env). Fails closed if the script exits non-zero (ideal for board-specific hardware checks like Bank VREF or PLL ratios). Pass \"\" to clear."}
			}},
			{"prjxray_db", {
				{"type", "string"},
				{"description", "Optional explicit path to Project X-Ray database directory (e.g. '/home/user/git/prjxray-db' or '.../artix7') for XC7 bitstream generation. Auto-detected when omitted. Pass \"\" to clear."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> verilog_project_settings_validator::get_custom_parameter_aliases() const
{
	return {
		{"SbyPath", "sby_path"},
		{"sby", "sby_path"},
		{"Init", "init"},
		{"scaffold", "init"},
		{"xdc_file", "pcf_file"},
		{"xdc", "pcf_file"},
		{"lpf_file", "pcf_file"},
		{"constraint_file", "pcf_file"},
		{"synth_sources", "extra_sources"},
		{"board_sources", "extra_sources"},
	};
}

bool verilog_project_settings_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                           const agentlib::tool_context &ctx,
                                                           std::string &out_error) const
{
	args_ = verilog_project_settings_args{};

	if (untrusted_args.contains("action") && untrusted_args["action"].is_string()) {
		std::string act = untrusted_args["action"].get<std::string>();
		if (act != "get" && act != "set" && act != "init") {
			out_error = "Parameter 'action' must be 'get', 'set', or 'init'";
			return false;
		}
		args_.action = act;
	}

	if (untrusted_args.contains("target") && untrusted_args["target"].is_string()) {
		std::string untrusted_target = untrusted_args["target"].get<std::string>();
		if (!untrusted_target.empty() && !verilog::fpga_project_settings::is_valid_target(untrusted_target)) {
			out_error = "Invalid 'target' parameter: must be one of 'ice40', 'ecp5', 'xc7', 'artix7', 'xilinx', 'generic', 'gowin', 'gf180mcu', 'sky130', or 'ihp_sg13g2'";
			return false;
		}
		args_.target = untrusted_target;
	}
	if (untrusted_args.contains("device") && untrusted_args["device"].is_string()) {
		std::string untrusted_dev = untrusted_args["device"].get<std::string>();
		if (!untrusted_dev.empty()) {
			std::string safe_dev;
			std::string dev_err;
			if (!verilog::fpga_project_settings::format_safe_device_flag(untrusted_dev, safe_dev, dev_err)) {
				out_error = std::format("Invalid 'device': {}", dev_err);
				return false;
			}
		}
		args_.device = untrusted_dev;
	}
	if (untrusted_args.contains("package") && untrusted_args["package"].is_string()) {
		std::string untrusted_pkg = untrusted_args["package"].get<std::string>();
		if (!untrusted_pkg.empty()) {
			std::string safe_pkg;
			std::string pkg_err;
			if (!verilog::fpga_project_settings::format_safe_package_flag(untrusted_pkg, safe_pkg, pkg_err)) {
				out_error = std::format("Invalid 'package': {}", pkg_err);
				return false;
			}
		}
		args_.package = untrusted_pkg;
	}
	if (untrusted_args.contains("top_module") && untrusted_args["top_module"].is_string()) {
		std::string untrusted_top = untrusted_args["top_module"].get<std::string>();
		if (!untrusted_top.empty() && !verilog::fpga_project_settings::is_valid_verilog_identifier(untrusted_top)) {
			out_error = "Invalid 'top_module': must be a valid Verilog identifier";
			return false;
		}
		args_.top_module = untrusted_top;
	}
	if (untrusted_args.contains("freq_mhz") && untrusted_args["freq_mhz"].is_number()) {
		args_.freq_mhz = untrusted_args["freq_mhz"].get<double>();
	}
	if (untrusted_args.contains("pcf_file") && untrusted_args["pcf_file"].is_string()) {
		std::string untrusted_pcf = untrusted_args["pcf_file"].get<std::string>();
		if (!untrusted_pcf.empty()) {
			std::string safe_pcf;
			if (!ctx.fs_security.validate_access(untrusted_pcf, agentlib::access_type::read, safe_pcf, out_error)) {
				return false;
			}
			if (!fs_utils::is_regular_file(safe_pcf)) {
				out_error = std::format("Invalid 'pcf_file': not a regular file: {}", untrusted_pcf);
				return false;
			}
		}
		args_.pcf_file = untrusted_pcf;
	}
	if (untrusted_args.contains("sv_path") && untrusted_args["sv_path"].is_string()) {
		std::string untrusted_sv = untrusted_args["sv_path"].get<std::string>();
		if (!untrusted_sv.empty()) {
			std::string safe_sv;
			if (!ctx.fs_security.validate_access(untrusted_sv, agentlib::access_type::read, safe_sv, out_error)) {
				return false;
			}
		}
		args_.sv_path = untrusted_sv;
	} else if (untrusted_args.contains("default_sv_path") && untrusted_args["default_sv_path"].is_string()) {
		std::string untrusted_sv = untrusted_args["default_sv_path"].get<std::string>();
		if (!untrusted_sv.empty()) {
			std::string safe_sv;
			if (!ctx.fs_security.validate_access(untrusted_sv, agentlib::access_type::read, safe_sv, out_error)) {
				return false;
			}
		}
		args_.sv_path = untrusted_sv;
	}
	if (untrusted_args.contains("yosys_synth_args") && untrusted_args["yosys_synth_args"].is_string()) {
		std::string untrusted_ys = untrusted_args["yosys_synth_args"].get<std::string>();
		if (!untrusted_ys.empty()) {
			std::string safe_ys;
			std::string ys_err;
			if (!verilog::fpga_project_settings::format_safe_yosys_args(untrusted_ys, safe_ys, ys_err)) {
				out_error = std::format("Invalid 'yosys_synth_args': {}", ys_err);
				return false;
			}
		}
		args_.yosys_synth_args = untrusted_ys;
	}
	if (untrusted_args.contains("nextpnr_args") && untrusted_args["nextpnr_args"].is_string()) {
		std::string untrusted_pnr = untrusted_args["nextpnr_args"].get<std::string>();
		if (!untrusted_pnr.empty()) {
			std::string safe_pnr;
			std::string cli_err;
			if (!verilog::fpga_project_settings::format_safe_cli_args(untrusted_pnr, safe_pnr, cli_err)) {
				out_error = std::format("Invalid 'nextpnr_args': {}", cli_err);
				return false;
			}
		}
		args_.nextpnr_args = untrusted_pnr;
	}
	if (untrusted_args.contains("sby_path") && untrusted_args["sby_path"].is_string()) {
		std::string untrusted_sby = untrusted_args["sby_path"].get<std::string>();
		if (!untrusted_sby.empty() && !fs_utils::is_safe_for_ui(untrusted_sby)) {
			out_error = "Invalid characters in 'sby_path' parameter";
			return false;
		}
		args_.sby_path = untrusted_sby;
	}
	if (untrusted_args.contains("toggle_info") && untrusted_args["toggle_info"].is_string()) {
		std::string untrusted_ti = untrusted_args["toggle_info"].get<std::string>();
		if (untrusted_ti != "always" && untrusted_ti != "coverage" && untrusted_ti != "never") {
			out_error = "Invalid 'toggle_info' parameter: must be 'always', 'coverage', or 'never'";
			return false;
		}
		args_.toggle_info = untrusted_ti;
	}
	if (untrusted_args.contains("port_depth_goal") && untrusted_args["port_depth_goal"].is_number_integer()) {
		args_.port_depth_goal = std::clamp(untrusted_args["port_depth_goal"].get<int>(), 0, 100);
	}
	if (untrusted_args.contains("no_flatten") && untrusted_args["no_flatten"].is_boolean()) {
		args_.no_flatten = untrusted_args["no_flatten"].get<bool>();
	}
	if (untrusted_args.contains("no_abc9") && untrusted_args["no_abc9"].is_boolean()) {
		args_.no_abc9 = untrusted_args["no_abc9"].get<bool>();
	}
	if (untrusted_args.contains("init") && untrusted_args["init"].is_boolean()) {
		args_.init = untrusted_args["init"].get<bool>();
	}
	if (args_.action == "init") {
		args_.init = true;
	}
	if (untrusted_args.contains("minimal") && untrusted_args["minimal"].is_boolean()) {
		args_.minimal = untrusted_args["minimal"].get<bool>();
	}
	if (untrusted_args.contains("force") && untrusted_args["force"].is_boolean()) {
		args_.force = untrusted_args["force"].get<bool>();
	}
	if (untrusted_args.contains("project_name") && untrusted_args["project_name"].is_string()) {
		std::string untrusted_name = untrusted_args["project_name"].get<std::string>();
		if (!untrusted_name.empty() && !fs_utils::is_safe_for_ui(untrusted_name)) {
			out_error = "Invalid characters in 'project_name' parameter";
			return false;
		}
		args_.project_name = untrusted_name;
	}
	if (untrusted_args.contains("extra_sources") && untrusted_args["extra_sources"].is_array()) {
		std::vector<std::string> validated_extra;
		for (const auto &item : untrusted_args["extra_sources"]) {
			if (!item.is_string()) {
				out_error = "All entries in 'extra_sources' must be strings";
				return false;
			}
			std::string untrusted_src = item.get<std::string>();
			if (untrusted_src.empty()) continue;
			std::string safe_src;
			if (!ctx.fs_security.validate_access(untrusted_src, agentlib::access_type::read, safe_src, out_error)) {
				return false;
			}
			validated_extra.push_back(untrusted_src);
		}
		args_.extra_sources = std::move(validated_extra);
	}
	if (untrusted_args.contains("post_fasm_script") && untrusted_args["post_fasm_script"].is_string()) {
		std::string untrusted_script = untrusted_args["post_fasm_script"].get<std::string>();
		if (!untrusted_script.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_script)) {
				out_error = "Invalid characters in 'post_fasm_script'";
				return false;
			}
			std::string safe_script;
			if (!ctx.fs_security.validate_access(untrusted_script, agentlib::access_type::read, safe_script, out_error)) {
				return false;
			}
			if (!fs_utils::is_regular_file(safe_script)) {
				out_error = "post_fasm_script is not a regular file: " + untrusted_script;
				return false;
			}
		}
		args_.post_fasm_script = std::move(untrusted_script);
	}
	if (untrusted_args.contains("prjxray_db") && untrusted_args["prjxray_db"].is_string()) {
		std::string untrusted_db = untrusted_args["prjxray_db"].get<std::string>();
		if (!untrusted_db.empty() && !fs_utils::is_safe_for_ui(untrusted_db)) {
			out_error = "Invalid characters in 'prjxray_db'";
			return false;
		}
		args_.prjxray_db = std::move(untrusted_db);
	}

	const bool is_set_action = args_.init || (args_.action == "set") ||
	                           !args_.target.empty() || !args_.device.empty() || args_.package.has_value() ||
	                           !args_.top_module.empty() || (args_.freq_mhz > 0.0) || args_.pcf_file.has_value() ||
	                           args_.sv_path.has_value() || args_.yosys_synth_args.has_value() ||
	                           args_.nextpnr_args.has_value() || args_.sby_path.has_value() ||
	                           !args_.toggle_info.empty() || args_.port_depth_goal.has_value() ||
	                           args_.no_flatten.has_value() || args_.no_abc9.has_value() ||
	                           args_.extra_sources.has_value() || args_.post_fasm_script.has_value() ||
	                           args_.prjxray_db.has_value();
	if (is_set_action) {
		std::string safe_cfg;
		if (!ctx.fs_security.validate_access("turbostar.json", agentlib::access_type::write, safe_cfg, out_error)) {
			return false;
		}
		if (args_.init) {
			std::string safe_agents;
			if (!ctx.fs_security.validate_access("AGENTS.md", agentlib::access_type::write, safe_agents, out_error)) {
				return false;
			}
		}
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_project_settings_validator::create_tool_impl(const nlohmann::json &/*untrusted_args*/) const
{
	return std::make_unique<verilog_project_settings_tool>(args_);
}

} // namespace tools

extern "C" {

void register_verilog_project_settings(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_project_settings_validator>(); }
	);
}

void unregister_verilog_project_settings(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_project_settings");
}

}
