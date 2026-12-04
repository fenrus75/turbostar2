#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"

namespace tools
{

struct verilog_compile_args {
	std::string requested_module;
	std::string safe_file;
	bool lint_only{false};
	bool synth_only{false};
	bool style{false};
	std::string requested_output_file{"tmp://synthesis.log"};
	std::string safe_output_file{"tmp://synthesis.log"};
	int timeout_sec{600};
	std::optional<int> wait_sec;
};

struct parsed_style_diagnostics {
	std::vector<std::string> tools_ran;
	std::vector<std::string> findings;
};

class verilog_compile_tool : public agentlib::llm_tool_action
{
      public:
	explicit verilog_compile_tool(verilog_compile_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

	// Diagnostic parsers for optional alternative linters (exposed for unit testing)
	static void parse_iverilog_output(/* untrusted */ std::string_view output,
	                                  std::vector<std::string> &out_errors,
	                                  std::vector<std::string> &out_warnings);
	static std::vector<std::string> parse_verible_lint_output(/* untrusted */ std::string_view output);
	static std::vector<std::string> parse_svlint_output(/* untrusted */ std::string_view output);
	static std::string format_style_diagnostics_markdown(const parsed_style_diagnostics &diag,
	                                                     std::string_view log_uri,
	                                                     size_t max_items = 15);

      private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);
	verilog_compile_args args_;
};

} // namespace tools
