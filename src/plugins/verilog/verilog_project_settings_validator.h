#pragma once

#include <unordered_map>
#include "agentlib/tool_validator.h"
#include "plugins/verilog/verilog_project_settings_tool.h"

namespace tools
{

class verilog_project_settings_validator : public agentlib::tool_validator
{
public:
	verilog_project_settings_validator() = default;
	~verilog_project_settings_validator() override = default;

	bool is_pure() const override { return false; }
	bool is_pure(const nlohmann::json &args) const override
	{
		if (args.contains("action") && args["action"].is_string() &&
		    args["action"].get_ref<const std::string &>() == "set") {
			return false;
		}
		for (const char *setter_key : {"target", "device", "package", "top_module", "freq_mhz", "pcf_file",
		                               "sv_path", "default_sv_path", "yosys_synth_args", "nextpnr_args",
		                               "sby_path", "toggle_info", "port_depth_goal"}) {
			if (args.contains(setter_key)) {
				return false;
			}
		}
		return true;
	}
	std::string get_name() const override { return "verilog_project_settings"; }
	std::string get_description() const override;
	std::string get_family() const override { return "verilog"; }
	nlohmann::json get_parameters_schema() const override;
	std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const override;

protected:
	bool validate_args_impl(const nlohmann::json &untrusted_args, const agentlib::tool_context &ctx,
	                        std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &untrusted_args) const override;

private:
	mutable verilog_project_settings_args args_;
};

} // namespace tools
