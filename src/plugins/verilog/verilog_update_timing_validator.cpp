#include "plugins/verilog/verilog_update_timing_validator.h"
#include "agentlib/tool_registry.h"

namespace tools
{

std::string verilog_update_timing_validator::get_description() const
{
	return "Scans Verilog/SystemVerilog modules across the project or specified directory, computes logic depth metrics, and annotates module port declarations in-place with // [timing: ...] comments.";
}

nlohmann::json verilog_update_timing_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"path", {
				{"type", "string"},
				{"description", "Optional. Directory or file path to scan for Verilog/SystemVerilog modules. Defaults to project directory ('.')."}
			}},
			{"netlist", {
				{"type", "string"},
				{"description", "Optional. Path to a pre-generated Yosys JSON netlist. If omitted, modules are synthesized on-the-fly."}
			}},
			{"target", {
				{"type", "string"},
				{"enum", {"Generic LUT4", "Generic LUT6", "Generic Gates", "iCE40", "ECP5", "XC7", "gf180mcu", "sky130", "ihp_sg13g2"}},
				{"description", "Optional. Synthesis/timing target mode (FPGA or open-source ASIC PDK). Defaults to 'Generic LUT4'."}
			}},
			{"timeout_sec", {
				{"type", "integer"},
				{"description", "Optional timeout in seconds per module for Yosys synthesis (default: 600, range 1..3600)."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait synchronously before auto-backgrounding and returning a task_id (0 = immediate async; default: 30s native / 90s MCP; range 0..120). Check progress with manage_task."}
			}}
		}}
	};
}

bool verilog_update_timing_validator::validate_args_impl(/* untrusted */ const nlohmann::json &raw_json,
                                                         const agentlib::tool_context &ctx,
                                                         std::string &out_error) const
{
	args_ = verilog_update_timing_args{};

	if (raw_json.contains("path") && raw_json["path"].is_string()) {
		args_.requested_path = raw_json["path"].get<std::string>();
	} else if (raw_json.contains("Path") && raw_json["Path"].is_string()) {
		args_.requested_path = raw_json["Path"].get<std::string>();
	}

	std::string sec_err;
	if (!ctx.fs_security.validate_access(args_.requested_path, agentlib::access_type::write,
	                                    args_.safe_path, sec_err)) {
		out_error = sec_err;
		return false;
	}

	if (raw_json.contains("netlist") && raw_json["netlist"].is_string()) {
		args_.requested_netlist = raw_json["netlist"].get<std::string>();
	} else if (raw_json.contains("Netlist") && raw_json["Netlist"].is_string()) {
		args_.requested_netlist = raw_json["Netlist"].get<std::string>();
	}

	if (!args_.requested_netlist.empty()) {
		if (!ctx.fs_security.validate_access(args_.requested_netlist, agentlib::access_type::read,
		                                    args_.safe_netlist, sec_err)) {
			out_error = sec_err;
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

	args_.timeout_sec = ctx.default_tool_timeout_sec();
	if (raw_json.contains("timeout_sec") && raw_json["timeout_sec"].is_number_integer()) {
		args_.timeout_sec = std::clamp(raw_json["timeout_sec"].get<int>(), 1, ctx.max_tool_timeout_sec());
	}

	if (raw_json.contains("wait_sec") && raw_json["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(raw_json["wait_sec"].get<int>(), 0, 120);
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_update_timing_validator::create_tool_impl(const nlohmann::json &/*raw_json*/) const
{
	return std::make_unique<verilog_update_timing_tool>(args_);
}

extern "C" {

void register_verilog_update_timing(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_update_timing_validator>(); }
	);
}

void unregister_verilog_update_timing(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_update_timing");
}

}

} // namespace tools
