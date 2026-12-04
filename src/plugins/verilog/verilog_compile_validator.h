#pragma once

#include <unordered_map>
#include "agentlib/tool_validator.h"
#include "plugins/verilog/verilog_compile_tool.h"

namespace tools
{

class verilog_compile_validator : public agentlib::tool_validator
{
      public:
	verilog_compile_validator() = default;
	~verilog_compile_validator() override = default;

	bool is_pure() const override { return false; }
	bool is_pure(const nlohmann::json &args) const override
	{
		if (!args.contains("lint_only") || !args["lint_only"].is_boolean() || !args["lint_only"].get<bool>()) {
			return false;
		}
		for (const char *key : {"output_file", "log_file", "log", "out"}) {
			if (args.contains(key) && args[key].is_string()) {
				const std::string &out = args[key].get_ref<const std::string &>();
				if (!out.empty() && !out.starts_with("tmp://")) {
					return false;
				}
			}
		}
		return true;
	}
	std::string get_name() const override { return "verilog_compile"; }
	std::string get_description() const override;
	std::string get_family() const override { return "verilog"; }
	nlohmann::json get_parameters_schema() const override;
	std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const override;

      protected:
	bool validate_args_impl(const nlohmann::json &untrusted_args, const agentlib::tool_context &ctx,
	                        std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &untrusted_args) const override;

      private:
	mutable verilog_compile_args args_;
};

} // namespace tools
