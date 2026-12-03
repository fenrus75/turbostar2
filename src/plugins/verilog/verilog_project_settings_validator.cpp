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
				{"enum", {"get", "set"}},
				{"description", "Optional action: 'get' to inspect current configuration and environment (default), or 'set' to update."}
			}},
			{"target", {
				{"type", "string"},
				{"description", "Target FPGA architecture (e.g. 'ice40', 'generic', 'ecp5')."}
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
				{"description", "Path to physical pin constraint file (*.pcf), e.g. 'pcf/cu.pcf'."}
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
	};
}

bool verilog_project_settings_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                           const agentlib::tool_context &/*ctx*/,
                                                           std::string &out_error) const
{
	args_ = verilog_project_settings_args{};

	if (untrusted_args.contains("action") && untrusted_args["action"].is_string()) {
		std::string act = untrusted_args["action"].get<std::string>();
		if (act != "get" && act != "set") {
			out_error = "Parameter 'action' must be 'get' or 'set'";
			return false;
		}
		args_.action = act;
	}

	if (untrusted_args.contains("target") && untrusted_args["target"].is_string()) {
		args_.target = untrusted_args["target"].get<std::string>();
	}
	if (untrusted_args.contains("device") && untrusted_args["device"].is_string()) {
		args_.device = untrusted_args["device"].get<std::string>();
	}
	if (untrusted_args.contains("package") && untrusted_args["package"].is_string()) {
		args_.package = untrusted_args["package"].get<std::string>();
	}
	if (untrusted_args.contains("top_module") && untrusted_args["top_module"].is_string()) {
		args_.top_module = untrusted_args["top_module"].get<std::string>();
	}
	if (untrusted_args.contains("freq_mhz") && untrusted_args["freq_mhz"].is_number()) {
		args_.freq_mhz = untrusted_args["freq_mhz"].get<double>();
	}
	if (untrusted_args.contains("pcf_file") && untrusted_args["pcf_file"].is_string()) {
		args_.pcf_file = untrusted_args["pcf_file"].get<std::string>();
	}
	if (untrusted_args.contains("sv_path") && untrusted_args["sv_path"].is_string()) {
		args_.sv_path = untrusted_args["sv_path"].get<std::string>();
	} else if (untrusted_args.contains("default_sv_path") && untrusted_args["default_sv_path"].is_string()) {
		args_.sv_path = untrusted_args["default_sv_path"].get<std::string>();
	}
	if (untrusted_args.contains("yosys_synth_args") && untrusted_args["yosys_synth_args"].is_string()) {
		args_.yosys_synth_args = untrusted_args["yosys_synth_args"].get<std::string>();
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
