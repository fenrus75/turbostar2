#pragma once

#include "plugins/verilog/fpga_project_settings.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace verilog {

/**
 * @brief Target FPGA device capacity limits for computing % utilization.
 */
struct fpga_device_capacity {
	std::string label; // e.g. "ECP5-85F", "iCE40-HX8K", "XC7A100T"
	size_t luts{0};
	size_t ffs{0};
	size_t brams{0};
	size_t dsps{0};

	[[nodiscard]] bool valid() const noexcept { return luts > 0; }
};

/**
 * @brief Post-flatten resource counts attributed to a single hierarchical instance (or top glue).
 */
struct instance_area_stats {
	std::string instance_name;
	size_t luts{0};
	size_t ffs{0};
	size_t carries{0};
	size_t muxes{0};
	size_t brams{0};   // True block RAMs (DP16KD, PDPW16KD, SB_RAM40, RAMB18/36, etc.)
	size_t lutrams{0}; // Distributed LUTRAMs (TRELLIS_DPR16X4, TRELLIS_RAM16X2, RAM32M/64M)
	size_t dsps{0};
	size_t other_cells{0};
	size_t stdcells{0};     // Total ASIC standard cells (populated when liberty_path is provided)
	double area_um2{0.0};      // Total standard-cell silicon area in µm² (comb + seq)
	double comb_area_um2{0.0}; // Combinational standard-cell area in µm²
	double seq_area_um2{0.0};  // Sequential (FF/latch) standard-cell area in µm²
	double sram_area_um2{0.0}; // Estimated hard ASIC SRAM macro area in µm² (from 512x8 macro tiles)
	size_t resettable_ffs{0};  // Count of FFs with clear/preset pins (ASIC reset-overhead tracking)
	size_t control_sets{0}; // Unique (clk, rst, ce) tuples among FFs in this instance

	// Optional deltas vs. previous cached run
	std::optional<int64_t> delta_luts;
	std::optional<int64_t> delta_ffs;
	std::optional<int64_t> delta_muxes;
	std::optional<double> delta_area_um2;
	bool is_new{false};

	[[nodiscard]] double lut_ff_ratio() const noexcept
	{
		return ffs > 0 ? static_cast<double>(luts) / static_cast<double>(ffs) : 0.0;
	}
};

/**
 * @brief Mapped resource weight attributed to a specific RTL source file and line number.
 */
struct rtl_line_area_hotspot {
	std::string file;
	int line{0};
	double weighted_luts{0.0};
	size_t ffs{0};
	size_t carries{0};
	size_t muxes{0};
	std::string snippet;
};

/**
 * @brief Giant $pmux / crossbar mux tree detected in pre-ABC RTLIL.
 */
struct pmux_area_smell {
	std::string instance;
	std::string cell_name;
	size_t count{1}; // Aggregated count of $pmux cells sharing the same (instance, file, line)
	size_t width{0}; // Summed output width across aggregated $pmux cells
	size_t choices{0};
	size_t est_luts{0};
	std::string file;
	int line{0};
	int enclosing_case_line{0}; // Enclosing `case`/`unique case` line when `line` points to a case arm
	std::string snippet;
};

/**
 * @brief Large storage array (>= 256 bits) that stayed as FFs instead of inferring BRAM/LUTRAM.
 */
struct missed_ram_smell {
	std::string instance;
	std::string name;
	size_t depth{0};
	size_t width{0};
	size_t total_bits{0};
	std::string reason;
	std::string file;
	int line{0};
	int enclosing_case_line{0}; // Enclosing `case`/`unique case` line when `line` points to a case arm
	std::string snippet;
};

/**
 * @brief Complete post-synthesis area analysis result for a module.
 */
struct area_analysis_report {
	std::string module_name;
	std::string target;
	std::string device;
	fpga_device_capacity capacity;

	instance_area_stats totals;
	std::vector<instance_area_stats> instances; // Sorted descending by LUT count
	std::vector<rtl_line_area_hotspot> hotspots; // Sorted descending by weighted LUTs
	std::vector<pmux_area_smell> pmux_smells;    // Sorted descending by width * choices
	std::vector<missed_ram_smell> ram_smells;    // Sorted descending by total_bits

	bool has_previous{false};
	std::string baseline_label; // e.g. "previous run" or "HEAD (a1b2c3d)"
	bool is_asic{false};        // True when analyzed against an ASIC Liberty (.lib) standard-cell library
	std::string liberty_corner; // Liberty corner stem (e.g. "gf180mcu_fd_sc_mcu7t5v0__tt_025C_5v00")
	double nand2_area_um2{0.0}; // Reference NAND2 cell area in µm² for kGE calculation
	double min_ff_area_um2{0.0}; // Reference DFF cell area in µm² for FF-array area estimation
	double sram_512x8_area_um2{0.0}; // Reference 512x8 (0.5 KB) SRAM macro area in µm² for target PDK
	double die_budget_mm2{0.0}; // Reference shuttle die area in mm² (e.g. 19.7 for wafer.space GF180)
	std::string die_budget_label;
	bool ran_smell_pass{false};
	bool smells_only{false};           // True when full LUT/ABC9 mapping was intentionally skipped (fast pre-ABC mode)
	bool hotspots_from_pre_abc{false}; // True when LUT4 cell/net src was stripped by abc9 and Section 2 uses pre-ABC RTLIL LUT estimates
};

/**
 * @brief Post-synthesis FPGA area analyzer with per-instance attribution, delta tracking,
 *        per-line RTL hotspots, and pre-ABC area smell detection ($pmux crossbars, missed RAMs).
 */
class verilog_area_analyzer {
public:
	// Lookup FPGA LUT/FF/BRAM/DSP capacity for a target + device string (e.g. "ecp5", "85k").
	[[nodiscard]] static fpga_device_capacity lookup_device_capacity(std::string_view target,
	                                                                 std::string_view device);

	// Analyze a post-synthesis mapped Yosys JSON netlist (Phase 1: per-instance table,
	// LUT/FF ratio, control-set diversity, per-line RTL hotspots; optional ASIC Liberty area).
	// `max_depth` controls instance hierarchy depth (1 = direct children, 2+ = nested instances).
	static bool analyze_mapped_netlist(const nlohmann::json &netlist_json,
	                                   std::string_view module_name,
	                                   std::string_view project_root,
	                                   area_analysis_report &out_report,
	                                   std::string &out_error,
	                                   std::string_view liberty_path = "",
	                                   size_t max_depth = 1);

	// Convenience overload reading the mapped JSON netlist from disk.
	static bool analyze_mapped_netlist_file(std::string_view json_path,
	                                        std::string_view module_name,
	                                        std::string_view project_root,
	                                        area_analysis_report &out_report,
	                                        std::string &out_error,
	                                        std::string_view liberty_path = "",
	                                        size_t max_depth = 1);

	// Analyze a pre-ABC Yosys RTLIL JSON dump (Phase 2: giant $pmux crossbars & missed RAM hints).
	static void analyze_pre_abc_smells(const nlohmann::json &pre_abc_json,
	                                   std::string_view module_name,
	                                   std::string_view project_root,
	                                   area_analysis_report &io_report);

	// Convenience overload reading the pre-ABC JSON from disk.
	static bool analyze_pre_abc_smells_file(std::string_view json_path,
	                                        std::string_view module_name,
	                                        std::string_view project_root,
	                                        area_analysis_report &io_report);

	// Load a baseline snapshot JSON (if present) and populate delta_luts / delta_ffs / is_new on `io_report`
	// without modifying the snapshot file. Returns true if a valid snapshot was loaded.
	static bool apply_snapshot_file(std::string_view snapshot_path,
	                                std::string_view baseline_label,
	                                area_analysis_report &io_report);

	// Persist `report` totals and per-instance LUT/FF counts to `snapshot_path`.
	static void save_snapshot_file(std::string_view snapshot_path,
	                               const area_analysis_report &report);

	// Load previous snapshot (if present), populate delta_luts / delta_ffs / is_new on `io_report`,
	// and save the current run as the new snapshot.
	static void apply_and_update_previous_snapshot(std::string_view snapshot_path,
	                                               area_analysis_report &io_report);

	// Format compact inline Markdown summary (top instances, top RTL lines, top smells, VFS tip).
	[[nodiscard]] static std::string format_summary_markdown(const area_analysis_report &report,
	                                                         size_t max_instances = 15,
	                                                         size_t max_lines = 10,
	                                                         size_t max_smells = 5,
	                                                         std::string_view vfs_report_path = "system://verilog/area.md",
	                                                         std::string_view vfs_per_module_path = "");

	// Format full Markdown report (all instances, up to 50 RTL lines, all detected smells) for VFS.
	[[nodiscard]] static std::string format_full_markdown(const area_analysis_report &report);
};

} // namespace verilog
