#pragma once

#include <optional>
#include <string>
#include <vector>
#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"

namespace tools
{

struct verilog_simulate_args {
	std::string requested_testbench;
	std::string safe_testbench;
	std::string requested_module;
	bool hierarchical{false};
	bool hierarchical_explicit{false};
	std::string level{"comprehensive"};
	bool level_explicit{false};
	std::string top_module;
	int timeout_sec{600};
	std::optional<int> wait_sec;
	bool summary_only{false};
	bool verbose{false};
	bool coverage{false};
	bool gate_toggles{false};
	bool include_formal{true};
	std::vector<std::string> plusargs;
};

class verilog_simulate_tool : public agentlib::llm_tool_action
{
      public:
	explicit verilog_simulate_tool(verilog_simulate_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

      private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);
	verilog_simulate_args args_;
};

} // namespace tools
