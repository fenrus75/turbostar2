#pragma once

#include "agentlib/tool_validator.h"
#include "plugins/verilog/vcd_wave_tool.h"

namespace tools
{

class vcd_wave_validator : public agentlib::tool_validator
{
      public:
	vcd_wave_validator() = default;
	~vcd_wave_validator() override = default;

	bool is_pure() const override { return true; }
	bool is_pure(const nlohmann::json &args) const override
	{
		for (const char *key : {"gtkw_output", "gtkw"}) {
			if (args.contains(key) && args[key].is_string()) {
				const std::string &out = args[key].get_ref<const std::string &>();
				if (!out.empty() && !out.starts_with("tmp://")) {
					return false;
				}
			}
		}
		return true;
	}
	std::string get_name() const override { return "vcd_wave"; }
	std::string get_description() const override;
	std::string get_family() const override { return "verilog"; }
	nlohmann::json get_parameters_schema() const override;
	std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const override;

      protected:
	bool validate_args_impl(const nlohmann::json &raw_json, const agentlib::tool_context &ctx,
				std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &raw_json) const override;

      private:
	mutable vcd_wave_args args_;
};

} // namespace tools
