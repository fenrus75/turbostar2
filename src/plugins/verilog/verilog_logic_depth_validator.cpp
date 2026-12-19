#include "plugins/verilog/verilog_logic_depth_validator.h"
#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"

namespace tools
{

std::string verilog_logic_depth_validator::get_description() const
{
	return "Analyzes the structural layers of logic (LUT/gate depth) of a Verilog/SystemVerilog module to evaluate timing feasibility pre-place-and-route. Reports In->Reg, Reg->Out, Reg->Reg, and In->Out depths along with the top worst critical paths mapped to source RTL coordinates.";
}

nlohmann::json verilog_logic_depth_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"module", {
				{"type", "string"},
				{"description", "Optional. The target module name to analyze. If omitted, auto-detected from 'file' or the netlist top module."}
			}},
			{"file", {
				{"type", "string"},
				{"description", "Optional. Path to the SystemVerilog/Verilog source file defining the module."}
			}},
			{"netlist", {
				{"type", "string"},
				{"description", "Optional. Path to a pre-generated Yosys JSON netlist. If omitted, runs Yosys synthesis on-the-fly."}
			}},
			{"target", {
				{"type", "string"},
				{"enum", {"Generic LUT4", "Generic LUT6", "Generic Gates", "iCE40", "ECP5", "XC7", "gf180mcu", "sky130", "ihp_sg13g2"}},
				{"description", "Optional. Synthesis/timing target mode (FPGA or open-source ASIC PDK). Defaults to 'Generic LUT4' (standard 4-LUT FPGA)."}
			}},
			{"top_k", {
				{"type", "integer"},
				{"description", "Optional. Maximum number of worst critical paths to report (default 3)."}
			}},
			{"group_by_sink", {
				{"type", "boolean"},
				{"description", "Optional. Group redundant paths sharing the same sink register/output into a single bottleneck entry (default true)."}
			}},
			{"collapse", {
				{"type", "boolean"},
				{"description", "Optional. Collapse consecutive unlabeled logic hops into single stages and demangle noisy signal names (default true)."}
			}},
			{"show_code", {
				{"type", "integer"},
				{"description", "Optional. Number of RTL source code lines to display per hop/endpoint: 1 (default) shows a concise 1-line statement snippet inline, >1 prints a multi-line code block of up to N lines, and 0 (or false) disables code snippets."}
			}},
			{"no_flatten", {
				{"type", "boolean"},
				{"description", "Optional. When true, keep module hierarchy during Yosys LUT mapping (-noflatten, flattening only after mapping for JSON analysis). Overrides turbostar.json 'no_flatten' setting."}
			}},
			{"no_abc9", {
				{"type", "boolean"},
				{"description", "Optional. When true, replace Yosys abc9 with classic abc -lut {4,6} (splitting synth_<target> around map_luts for Yosys 0.71+). Overrides turbostar.json 'no_abc9' setting."}
			}}
		}}
	};
}

std::unordered_map<std::string, std::string> verilog_logic_depth_validator::get_custom_parameter_aliases() const
{
	return {
		{"code_lines", "show_code"},
		{"snippet_lines", "show_code"},
		{"include_code", "show_code"}
	};
}

bool verilog_logic_depth_validator::validate_args_impl(/* untrusted */ const nlohmann::json &raw_json,
                                                       const agentlib::tool_context &ctx,
                                                       std::string &out_error) const
{
	args_ = verilog_logic_depth_args{};

	if (raw_json.contains("module") && raw_json["module"].is_string()) {
		args_.requested_module = raw_json["module"].get<std::string>();
	} else if (raw_json.contains("Module") && raw_json["Module"].is_string()) {
		args_.requested_module = raw_json["Module"].get<std::string>();
	}

	if (!args_.requested_module.empty() &&
	    !verilog::fpga_project_settings::is_valid_verilog_identifier(args_.requested_module)) {
		out_error = "Invalid 'module' parameter: must be a valid Verilog identifier";
		return false;
	}

	if (raw_json.contains("file") && raw_json["file"].is_string()) {
		args_.requested_file = raw_json["file"].get<std::string>();
	} else if (raw_json.contains("File") && raw_json["File"].is_string()) {
		args_.requested_file = raw_json["File"].get<std::string>();
	}

	if (!args_.requested_file.empty()) {
		std::string sec_err;
		if (!ctx.fs_security.validate_access(args_.requested_file, agentlib::access_type::read,
		                                    args_.safe_file, sec_err)) {
			out_error = sec_err;
			return false;
		}
		if (!fs_utils::is_regular_file(args_.safe_file)) {
			out_error = "Parameter 'file' is not a regular file: " + args_.requested_file;
			return false;
		}
	}

	if (raw_json.contains("netlist") && raw_json["netlist"].is_string()) {
		args_.requested_netlist = raw_json["netlist"].get<std::string>();
	} else if (raw_json.contains("Netlist") && raw_json["Netlist"].is_string()) {
		args_.requested_netlist = raw_json["Netlist"].get<std::string>();
	}

	if (!args_.requested_netlist.empty()) {
		std::string sec_err;
		if (!ctx.fs_security.validate_access(args_.requested_netlist, agentlib::access_type::read,
		                                    args_.safe_netlist, sec_err)) {
			out_error = sec_err;
			return false;
		}
		if (!fs_utils::is_regular_file(args_.safe_netlist)) {
			out_error = "Parameter 'netlist' is not a regular file: " + args_.requested_netlist;
			return false;
		}
	}

	if (raw_json.contains("target") && raw_json["target"].is_string()) {
		args_.target_mode = raw_json["target"].get<std::string>();
	} else if (raw_json.contains("Target") && raw_json["Target"].is_string()) {
		args_.target_mode = raw_json["Target"].get<std::string>();
	}

	if (args_.target_mode == "xc7" || args_.target_mode == "artix7" || args_.target_mode == "Artix-7" ||
	    args_.target_mode == "xilinx") {
		args_.target_mode = "XC7";
	} else if (args_.target_mode == "gf180" || args_.target_mode == "GF180" || args_.target_mode == "GF180MCU") {
		args_.target_mode = "gf180mcu";
	} else if (args_.target_mode == "SKY130" || args_.target_mode == "sky130a" || args_.target_mode == "sky130A") {
		args_.target_mode = "sky130";
	} else if (args_.target_mode == "sg13g2" || args_.target_mode == "ihp" || args_.target_mode == "IHP_SG13G2") {
		args_.target_mode = "ihp_sg13g2";
	}
	if (!args_.target_mode.empty() &&
	    args_.target_mode != "Generic LUT4" && args_.target_mode != "Generic LUT6" &&
	    args_.target_mode != "Generic Gates" && args_.target_mode != "iCE40" &&
	    args_.target_mode != "ECP5" && args_.target_mode != "XC7" &&
	    args_.target_mode != "gf180mcu" && args_.target_mode != "sky130" &&
	    args_.target_mode != "ihp_sg13g2") {
		out_error = "Invalid 'target' parameter: must be 'Generic LUT4', 'Generic LUT6', 'Generic Gates', 'iCE40', 'ECP5', 'XC7', 'gf180mcu', 'sky130', or 'ihp_sg13g2'";
		return false;
	}

	if (raw_json.contains("top_k") && raw_json["top_k"].is_number_integer()) {
		int k = raw_json["top_k"].get<int>();
		args_.top_k = (k > 0) ? (size_t)k : 3;
	} else if (raw_json.contains("TopK") && raw_json["TopK"].is_number_integer()) {
		int k = raw_json["TopK"].get<int>();
		args_.top_k = (k > 0) ? (size_t)k : 3;
	}

	if (raw_json.contains("group_by_sink") && raw_json["group_by_sink"].is_boolean()) {
		args_.group_by_sink = raw_json["group_by_sink"].get<bool>();
	} else if (raw_json.contains("GroupBySink") && raw_json["GroupBySink"].is_boolean()) {
		args_.group_by_sink = raw_json["GroupBySink"].get<bool>();
	}

	if (raw_json.contains("collapse") && raw_json["collapse"].is_boolean()) {
		args_.collapse = raw_json["collapse"].get<bool>();
	} else if (raw_json.contains("Collapse") && raw_json["Collapse"].is_boolean()) {
		args_.collapse = raw_json["Collapse"].get<bool>();
	}

	if (raw_json.contains("show_code")) {
		if (raw_json["show_code"].is_boolean()) {
			args_.show_code = raw_json["show_code"].get<bool>() ? 1 : 0;
		} else if (raw_json["show_code"].is_number_integer()) {
			int sc = raw_json["show_code"].get<int>();
			args_.show_code = (sc < 0) ? 0 : std::min(sc, 50);
		}
	}

	if (raw_json.contains("no_flatten") && raw_json["no_flatten"].is_boolean()) {
		args_.no_flatten = raw_json["no_flatten"].get<bool>();
	} else if (raw_json.contains("NoFlatten") && raw_json["NoFlatten"].is_boolean()) {
		args_.no_flatten = raw_json["NoFlatten"].get<bool>();
	}

	if (raw_json.contains("no_abc9") && raw_json["no_abc9"].is_boolean()) {
		args_.no_abc9 = raw_json["no_abc9"].get<bool>();
	} else if (raw_json.contains("NoAbc9") && raw_json["NoAbc9"].is_boolean()) {
		args_.no_abc9 = raw_json["NoAbc9"].get<bool>();
	}

	return true;
}
std::unique_ptr<agentlib::llm_tool> verilog_logic_depth_validator::create_tool_impl(const nlohmann::json &/*raw_json*/) const
{
	return std::make_unique<verilog_logic_depth_tool>(args_);
}

extern "C" {

void register_verilog_logic_depth(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_logic_depth_validator>(); }
	);
}

void unregister_verilog_logic_depth(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_logic_depth");
}

}

} // namespace tools
