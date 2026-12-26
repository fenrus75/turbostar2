#pragma once

#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"

#include <cstddef>
#include <map>
#include <optional>
#include <string>

namespace tools {

struct verilog_area_info_args {
	std::string requested_module;
	std::string requested_file;
	std::string safe_file;
	std::string requested_netlist;
	std::string safe_netlist;
	std::string target_override;                   // Optional override ("ecp5", "ice40", "xc7", "gowin", "generic")
	std::string git_ref;                           // Optional git revision/ref (e.g. "HEAD", "HEAD~1") to diff Δ LUTs/FFs against
	std::map<std::string, std::string> parameters; // Optional Verilog parameter overrides (e.g. NUM_SLOTS=8)
	size_t top_instances{15};
	size_t top_lines{10};
	size_t max_depth{1};               // Instance hierarchy depth for per-instance table (1 = direct children, 2+ = nested)
	bool smells{true};                 // Run fast pre-ABC $pmux & missed-RAM smell detector pass
	bool smells_only{false};           // Fast pre-ABC mode: skip full LUT/ABC9 mapping and report RTL line weights + smells only
	std::optional<bool> no_flatten;    // Defaults to true for verilog_area_info so OOC + exact instance attribution runs
	std::optional<bool> no_abc9;       // Overrides turbostar.json fpga.no_abc9 when set
	int timeout_sec{600};
	std::optional<int> wait_sec;
};

/**
 * @brief Deep post-synthesis FPGA area analysis tool (`verilog_area_info`).
 */
class verilog_area_info_tool : public agentlib::llm_tool_action {
public:
	explicit verilog_area_info_tool(verilog_area_info_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);

	verilog_area_info_args args_;
};

} // namespace tools
