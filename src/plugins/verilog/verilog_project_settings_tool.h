#pragma once

#include "agentlib/llm_tool_action.h"
#include <optional>
#include <string>

namespace tools
{

struct verilog_project_settings_args {
	std::string action{"get"}; // "get" or "set"
	std::string target;        // "ice40", "generic", "ecp5"
	std::string device;        // "hx8k"
	std::optional<std::string> package;          // "cb132" (or "" to clear)
	std::string top_module;    // "main"
	double freq_mhz{0.0};
	std::optional<std::string> pcf_file;         // "" clears
	std::optional<std::string> sv_path;          // "" clears
	std::optional<std::string> yosys_synth_args; // "" clears
	std::optional<std::string> nextpnr_args;     // "" clears
	std::optional<std::string> sby_path;         // "" clears
	std::string toggle_info; // "", "always", "coverage", or "never"
	std::optional<int> port_depth_goal; // 0 = always exact depth; >0 = show `comb` for 1..goal and `N!` for >goal
	std::optional<bool> no_flatten;     // true = pass -noflatten during Yosys LUT mapping by default
	std::optional<bool> no_abc9;        // true = replace abc9 with classic abc -lut {4,6} by splitting around map_luts
	bool init{false};                   // Scaffold templates/systemverilog/ files (AGENTS.md, turbostar.json, starter RTL/TB)
	bool minimal{false};                // When init=true, write only AGENTS.md + turbostar.json + .gitignore
	bool force{false};                  // When init=true, overwrite existing files
	std::string project_name;           // Optional @@PROJECT_NAME@@ for init=true
	std::optional<std::vector<std::string>> extra_sources; // Additional project-relative board/IP files or dirs for synthesis/PnR/area
	std::optional<std::string> post_fasm_script;           // Optional project-relative script run on <mod>.fasm before bitstream packing ("" clears)
	std::optional<std::string> prjxray_db;                 // Optional explicit Project X-Ray database directory override ("" clears)
};

class verilog_project_settings_tool : public agentlib::llm_tool_action
{
public:
	explicit verilog_project_settings_tool(verilog_project_settings_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

private:
	verilog_project_settings_args args_;
};

} // namespace tools
