#pragma once

#include "agentlib/tool_validator.h"
#include "plugins/verilog/verilog_area_info_tool.h"

namespace tools {

/**
 * @brief Schema & security validator for the `verilog_area_info` tool.
 */
class verilog_area_info_validator : public agentlib::tool_validator {
public:
	verilog_area_info_validator() = default;
	~verilog_area_info_validator() override = default;

	std::string get_name() const override { return "verilog_area_info"; }
	std::string get_description() const override;
	nlohmann::json get_parameters_schema() const override;
	std::string get_family() const override { return "verilog"; }
	bool is_pure() const override { return true; }
	std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const override;

protected:
	bool validate_args_impl(const nlohmann::json &untrusted_args,
	                        const agentlib::tool_context &ctx,
	                        std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &untrusted_args) const override;

private:
	mutable verilog_area_info_args args_;
};

} // namespace tools
