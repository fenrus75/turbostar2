#include "plugins/verilog/verilog_area_info_validator.h"

#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_formal_tool.h"

#include <algorithm>
#include <ctre.hpp>

namespace tools {

std::string verilog_area_info_validator::get_description() const
{
	return "Deep post-synthesis FPGA area analyzer. Produces a post-flatten per-instance resource table "
	       "(LUTs, FFs, Carry, Mux, BRAM, DSP, % of target FPGA device, automatic Δ vs. previous run, LUT/FF ratio, "
	       "control-set diversity), per-line RTL LUT hotspots with inline snippets, and pre-ABC area smell detectors "
	       "(giant $pmux crossbars and missed RAM inference hints). Defaults to no_flatten=true (parallel cached OOC "
	       "synthesis) for exact per-instance attribution and speed; writes full report to system://verilog/area.md.";
}

nlohmann::json verilog_area_info_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"module", {
				{"type", "string"},
				{"description", "Optional target RTL module name (e.g. 'fenrus86_core', 'lsq_8'). Defaults to 'top_module' in turbostar.json."}
			}},
			{"file", {
				{"type", "string"},
				{"description", "Optional path to an RTL source file to analyze."}
			}},
			{"netlist", {
				{"type", "string"},
				{"description", "Optional path to an existing Yosys JSON netlist to inspect directly without re-synthesizing."}
			}},
			{"target", {
				{"type", "string"},
				{"description", "Optional FPGA or open-ASIC target override ('ecp5', 'ice40', 'xc7', 'artix7', 'gowin', 'generic', 'gf180mcu', 'sky130', 'ihp_sg13g2'). Defaults to turbostar.json target."}
			}},
			{"git_ref", {
				{"type", "string"},
				{"description", "Optional git revision/ref (e.g. 'HEAD', 'HEAD~1', 'main', or commit SHA) to diff Δ LUTs / Δ FFs against instead of the last cached run. Baseline snapshots are cached per commit and share the OOC submodule cache."}
			}},
			{"parameters", {
				{"type", "object"},
				{"description", "Optional Verilog parameter overrides for the target module (e.g. {\"NUM_SLOTS\": \"8\", \"RING_LINES\": 8}). Passed via read_slang -G / Yosys chparam."}
			}},
			{"top_instances", {
				{"type", "integer"},
				{"description", "Maximum number of instances to show in the inline table (default: 15; full table is always written to system://verilog/area.md)."}
			}},
			{"top_lines", {
				{"type", "integer"},
				{"description", "Maximum number of heaviest RTL source lines to show inline (default: 10; top 50 are written to system://verilog/area.md)."}
			}},
			{"max_depth", {
				{"type", "integer"},
				{"description", "Hierarchy depth for per-instance area attribution (default: 1 = direct children; set 2 or higher to break down nested helpers like `u_fadd.u_denorm`, range 1..6)."}
			}},
			{"recursive", {
				{"type", "boolean"},
				{"description", "Shorthand for multi-level per-instance breakdown (sets max_depth=4 when true and max_depth is not explicitly set)."}
			}},
			{"smells", {
				{"type", "boolean"},
				{"description", "When true (default), runs a fast pre-ABC RTLIL pass to flag giant $pmux crossbars and missed BRAM/LUTRAM inference hints."}
			}},
			{"smells_only", {
				{"type", "boolean"},
				{"description", "Optional fast pre-ABC mode (default: false). Skips full LUT/ABC9 technology mapping and runs only the fast RTLIL line-weight & area-smell pass — ideal for huge combinational decoders."}
			}},
			{"no_flatten", {
				{"type", "boolean"},
				{"description", "Optional. Defaults to true for verilog_area_info (parallel cached OOC synthesis + post-flatten opt_clean for exact per-instance attribution). Set false to force flat synthesis."}
			}},
			{"no_abc9", {
				{"type", "boolean"},
				{"description", "Optional. When true, replace Yosys abc9 with classic abc -lut {4,6}. Overrides turbostar.json 'no_abc9'."}
			}},
			{"timeout_sec", {
				{"type", "integer"},
				{"description", "Optional timeout in seconds for Yosys synthesis (default: 600, range 1..3600)."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait synchronously before auto-backgrounding and returning a task_id (0 = immediate async; default: 30s native / 90s MCP; range 0..120)."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> verilog_area_info_validator::get_custom_parameter_aliases() const
{
	return {
		{"top_module", "module"},
		{"rtl_module", "module"},
		{"top", "module"},
		{"top_k", "top_instances"},
		{"limit", "top_instances"},
		{"Parameters", "parameters"},
		{"chparam", "parameters"},
		{"ref", "git_ref"},
		{"rev", "git_ref"},
		{"commit", "git_ref"},
		{"base_ref", "git_ref"},
		{"MaxDepth", "max_depth"},
		{"depth", "max_depth"},
		{"Recursive", "recursive"},
		{"SmellsOnly", "smells_only"},
		{"fast", "smells_only"},
		{"pre_abc", "smells_only"},
	};
}

bool verilog_area_info_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                     const agentlib::tool_context &ctx,
                                                     std::string &out_error) const
{
	args_ = verilog_area_info_args{};

	if (untrusted_args.contains("module") && untrusted_args["module"].is_string()) {
		std::string untrusted_mod = untrusted_args["module"].get<std::string>();
		if (!untrusted_mod.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_mod)) {
				out_error = "Invalid characters in 'module' parameter";
				return false;
			}
			args_.requested_module = untrusted_mod;
			if (!verilog::fpga_project_settings::is_valid_verilog_identifier(untrusted_mod)) {
				out_error = "Invalid 'module' parameter: must be a valid Verilog identifier";
				return false;
			}
		}
	}

	if (untrusted_args.contains("file") && untrusted_args["file"].is_string()) {
		std::string untrusted_file = untrusted_args["file"].get<std::string>();
		if (!untrusted_file.empty()) {
			std::string canon;
			if (!ctx.fs_security.validate_access(untrusted_file, agentlib::access_type::read, canon, out_error)) {
				return false;
			}
			if (!fs_utils::is_regular_file(canon)) {
				out_error = "Parameter 'file' is not a regular file: " + untrusted_file;
				return false;
			}
			args_.requested_file = untrusted_file;
			args_.safe_file = canon;
		}
	}

	if (untrusted_args.contains("netlist") && untrusted_args["netlist"].is_string()) {
		std::string untrusted_net = untrusted_args["netlist"].get<std::string>();
		if (!untrusted_net.empty()) {
			std::string canon;
			if (!ctx.fs_security.validate_access(untrusted_net, agentlib::access_type::read, canon, out_error)) {
				return false;
			}
			if (!fs_utils::is_regular_file(canon)) {
				out_error = "Parameter 'netlist' is not a regular file: " + untrusted_net;
				return false;
			}
			args_.requested_netlist = untrusted_net;
			args_.safe_netlist = canon;
		}
	}

	if (untrusted_args.contains("target") && untrusted_args["target"].is_string()) {
		std::string untrusted_t = untrusted_args["target"].get<std::string>();
		if (!untrusted_t.empty()) {
			if (!verilog::fpga_project_settings::is_valid_target(untrusted_t)) {
				out_error = "Invalid 'target' parameter: must be one of 'ice40', 'ecp5', 'xc7', 'artix7', 'xilinx', 'generic', or 'gowin'";
				return false;
			}
			args_.target_override = untrusted_t;
		}
	}

	if (untrusted_args.contains("top_instances") && untrusted_args["top_instances"].is_number_integer()) {
		int n = untrusted_args["top_instances"].get<int>();
		args_.top_instances = static_cast<size_t>(std::clamp(n, 1, 200));
	}
	if (untrusted_args.contains("top_lines") && untrusted_args["top_lines"].is_number_integer()) {
		int n = untrusted_args["top_lines"].get<int>();
		args_.top_lines = static_cast<size_t>(std::clamp(n, 1, 100));
	}
	if (untrusted_args.contains("smells") && untrusted_args["smells"].is_boolean()) {
		args_.smells = untrusted_args["smells"].get<bool>();
	}
	if (untrusted_args.contains("smells_only") && untrusted_args["smells_only"].is_boolean()) {
		args_.smells_only = untrusted_args["smells_only"].get<bool>();
		if (args_.smells_only) {
			args_.smells = true;
		}
	}
	if (untrusted_args.contains("no_flatten") && untrusted_args["no_flatten"].is_boolean()) {
		args_.no_flatten = untrusted_args["no_flatten"].get<bool>();
	}
	if (untrusted_args.contains("no_abc9") && untrusted_args["no_abc9"].is_boolean()) {
		args_.no_abc9 = untrusted_args["no_abc9"].get<bool>();
	}
	if (untrusted_args.contains("recursive") && untrusted_args["recursive"].is_boolean() &&
	    untrusted_args["recursive"].get<bool>()) {
		args_.max_depth = 4;
	}
	if (untrusted_args.contains("max_depth") && untrusted_args["max_depth"].is_number_integer()) {
		args_.max_depth = static_cast<size_t>(std::clamp(untrusted_args["max_depth"].get<int>(), 1, 6));
	}

	if (untrusted_args.contains("parameters")) {
		if (!untrusted_args["parameters"].is_object()) {
			out_error = "Parameter 'parameters' must be a JSON object mapping parameter names to values";
			return false;
		}
		for (const auto &[untrusted_k, untrusted_v] : untrusted_args["parameters"].items()) {
			if (!ctre::match<R"([a-zA-Z_][a-zA-Z_0-9]*)">(untrusted_k)) {
				out_error = "Invalid Verilog parameter name in 'parameters'";
				return false;
			}
			std::string untrusted_val;
			if (untrusted_v.is_string()) {
				untrusted_val = untrusted_v.get<std::string>();
			} else if (untrusted_v.is_number_integer()) {
				untrusted_val = std::to_string(untrusted_v.get<long long>());
			} else {
				out_error = "Parameter values in 'parameters' must be integers or strings";
				return false;
			}
			if (untrusted_val.empty() || !ctre::match<R"([0-9a-zA-Z_'+\-]+)">(untrusted_val)) {
				out_error = "Invalid Verilog parameter literal in 'parameters'";
				return false;
			}
			args_.parameters[untrusted_k] = untrusted_val;
		}
	}

	if (untrusted_args.contains("git_ref") && untrusted_args["git_ref"].is_string()) {
		std::string untrusted_ref = untrusted_args["git_ref"].get<std::string>();
		if (!untrusted_ref.empty()) {
			if (!verilog_formal_tool::is_valid_git_ref(untrusted_ref)) {
				out_error = "Invalid 'git_ref' parameter: must be a safe git revision/ref name (e.g. 'HEAD', 'HEAD~1', 'main', or commit SHA)";
				return false;
			}
			args_.git_ref = untrusted_ref;
		}
	}

	args_.timeout_sec = ctx.default_tool_timeout_sec();
	if (untrusted_args.contains("timeout_sec") && untrusted_args["timeout_sec"].is_number_integer()) {
		args_.timeout_sec = std::clamp(untrusted_args["timeout_sec"].get<int>(), 1, ctx.max_tool_timeout_sec());
	}
	if (untrusted_args.contains("wait_sec") && untrusted_args["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(untrusted_args["wait_sec"].get<int>(), 0, 120);
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_area_info_validator::create_tool_impl(
    const nlohmann::json &/*untrusted_args*/) const
{
	return std::make_unique<verilog_area_info_tool>(args_);
}

} // namespace tools

extern "C" {

void register_verilog_area_info(void)
{
	agentlib::tool_registry::get_instance().register_validator(
	    []() { return std::make_unique<tools::verilog_area_info_validator>(); });
}

void unregister_verilog_area_info(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_area_info");
}

}
