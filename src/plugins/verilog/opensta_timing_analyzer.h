#pragma once

#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_area_analyzer.h"

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace verilog {

/**
 * @brief A single gate/pin hop along an OpenSTA critical timing path.
 */
struct opensta_path_hop {
	std::string instance_pin; // e.g. "_097_/ZN" or "u_alu._042_/ZN"
	std::string cell_type;    // e.g. "gf180mcu_fd_sc_mcu7t5v0__oai21_1"
	double delay_ns{0.0};     // Incremental stage delay in ns
	double arrival_ns{0.0};   // Cumulative arrival time in ns
	int fanout{0};
	std::string src_loc;      // Correlated RTL file:line from Yosys mapped JSON (if available)
	std::string rtl_snippet;  // Single-line trimmed RTL source snippet
};

/**
 * @brief A single parsed setup timing path from OpenSTA `report_checks`.
 */
struct opensta_timing_path {
	std::string startpoint;
	std::string endpoint;
	std::string path_group;
	double data_arrival_ns{0.0};
	double data_required_ns{0.0};
	double slack_ns{0.0};
	bool met{false};
	std::vector<opensta_path_hop> hops;
};

/**
 * @brief Complete pre-PnR OpenSTA timing + standard-cell area result for an ASIC target.
 */
struct opensta_timing_report {
	std::string module_name;
	std::string target;
	std::string liberty_file;
	std::string liberty_corner;
	std::string clock_port;
	double target_period_ns{10.0};
	double target_freq_mhz{100.0};
	double worst_arrival_ns{0.0};
	double worst_slack_ns{0.0};
	double estimated_fmax_mhz{0.0};
	bool has_timing_paths{false};
	std::vector<opensta_timing_path> paths;
	area_analysis_report area;
};

/**
 * @brief Pre-PnR static timing analyzer for open-source ASIC targets (`gf180mcu`, `sky130`, `ihp_sg13g2`).
 *
 * Synthesizes RTL to standard cells using Yosys (`dfflibmap -liberty` + `abc -liberty`, with parallel
 * OOC support), auto-detects the clock port from the mapped netlist, runs OpenSTA (`sta`) with a
 * generated `.sdc`, parses setup slack / estimated Fmax / critical path hops, and correlates standard
 * cells back to RTL `file:line` snippets.
 */
class opensta_timing_analyzer {
public:
	// Parse OpenSTA `report_checks -path_delay max` text output into structured timing paths.
	[[nodiscard]] static std::vector<opensta_timing_path> parse_sta_report_checks(std::string_view sta_output);

	// Synthesize `cfg.top_module` to standard cells, run OpenSTA, correlate cells to RTL, and populate `out_report`.
	static bool synthesize_and_analyze(
	    const fpga_target_config &cfg,
	    std::span<const std::string> source_files,
	    std::string_view project_root,
	    size_t top_k,
	    int timeout_sec,
	    opensta_timing_report &out_report,
	    std::string &out_error,
	    std::function<bool()> is_cancelled = nullptr,
	    std::function<void(int64_t, int64_t, std::string_view)> on_progress = nullptr);

	// Format a concise Markdown timing + area summary report with RTL-attributed critical paths.
	[[nodiscard]] static std::string format_markdown(const opensta_timing_report &report,
	                                                 size_t max_paths = 3,
	                                                 int show_code = 1);
};

} // namespace verilog
