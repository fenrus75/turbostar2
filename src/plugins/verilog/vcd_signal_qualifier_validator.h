#pragma once

#include "agentlib/tool_validator.h"
#include "plugins/verilog/vcd_signal_qualifier_tool.h"

namespace tools
{

class vcd_signal_qualifier_validator : public agentlib::tool_validator
{
      public:
	vcd_signal_qualifier_validator() = default;
	~vcd_signal_qualifier_validator() override = default;

	bool is_pure() const override { return false; } // Can update sidecar JSON
	bool is_pure(const nlohmann::json &args) const override
	{
		if (args.contains("clear") && args["clear"].is_boolean() && args["clear"].get<bool>()) {
			return false;
		}
		if (args.contains("qualifier") && args["qualifier"].is_string() &&
		    !args["qualifier"].get_ref<const std::string &>().empty()) {
			return false;
		}
		if (args.contains("bindings") && args["bindings"].is_object() && !args["bindings"].empty()) {
			return false;
		}
		return true;
	}
	std::string get_name() const override { return "vcd_signal_qualifier"; }
	std::string get_description() const override;
	std::string get_family() const override { return "verilog"; }
	nlohmann::json get_parameters_schema() const override;

      protected:
	bool validate_args_impl(const nlohmann::json &raw_json, const agentlib::tool_context &ctx,
				std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &raw_json) const override;

      private:
	mutable vcd_signal_qualifier_args args_;
};

} // namespace tools
