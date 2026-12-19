#pragma once

#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"
#include <optional>
#include <string>

namespace tools
{

struct verilog_pnr_timing_args {
	std::string requested_timing_report;
	std::string safe_timing_report;
	std::string requested_netlist;
	std::string safe_netlist;
	std::string requested_file;
	std::string safe_file;
	std::string requested_module;
	std::string target_override; // Optional target override (e.g. "gf180mcu", "sky130", "ihp_sg13g2", "ecp5", "ice40")
	size_t top_k{3};
	int seeds{0}; // 0 = adaptive up to 5 seeds within 10s budget; >= 1 = explicit seed count
	int timeout_sec{600};
	std::optional<int> wait_sec;
	std::optional<bool> no_flatten; // Overrides turbostar.json fpga.no_flatten when set
	std::optional<bool> no_abc9;    // Overrides turbostar.json fpga.no_abc9 when set
	bool group_by_sink{true};
	bool reg_to_reg_only{true};
	bool collapse{true};
	bool verbose{false};
	int show_code{1};
};
class verilog_pnr_timing_tool : public agentlib::llm_tool_action
{
public:
	explicit verilog_pnr_timing_tool(verilog_pnr_timing_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);
	verilog_pnr_timing_args args_;
};

} // namespace tools
