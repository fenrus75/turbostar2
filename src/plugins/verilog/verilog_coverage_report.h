#pragma once

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace verilog
{

struct uncovered_line_range {
	int start_line{0};
	int end_line{0};
	std::string snippet; // Single line, or start + "..." + end for multi-line spans
};

struct untoggled_port_info {
	std::string port_name;
	bool never_rose{false}; // 0->1 count == 0
	bool never_fell{false}; // 1->0 count == 0
};

struct formal_coverpoint {
	std::string module_name;
	std::string rel_file;
	int line{0};
	uint64_t hits{0};
	std::string snippet;
};

struct covergroup_bin_stats {
	std::string bin_name;
	std::string rel_file;
	int line{0};
	uint64_t hits{0};
	bool is_cross{false};
};

struct coverpoint_stats {
	std::string coverpoint_name;
	bool is_cross{false};
	size_t hit_bins{0};
	size_t total_bins{0};
	std::vector<covergroup_bin_stats> bins;
};

struct covergroup_stats {
	std::string covergroup_name;
	std::string rel_file;
	size_t hit_bins{0};
	size_t total_bins{0};
	double coverage_pct{0.0};
	std::vector<coverpoint_stats> coverpoints;
};

struct module_coverage_stats {
	std::string module_name;
	std::string rel_file;
	size_t covered_lines{0};
	size_t total_lines{0};
	double coverage_pct{0.0};
	bool has_prev_pct{false};
	double prev_pct{0.0};
	std::vector<uncovered_line_range> uncovered_ranges;
	std::vector<untoggled_port_info> untoggled_ports;
};

struct signal_toggle_stats {
	std::string signal_name;          // Bus base name (e.g. "in1", "state", "addr")
	int decl_line{0};                 // Declaration line in rel_file
	size_t width{1};                  // Number of instrumented bits
	size_t active_bits{0};            // Bits with >= 1 toggle
	uint64_t total_toggles{0};        // Sum of (0->1 + 1->0) across all bits
	double avg_alpha{0.0};            // total_toggles / (width * cycles) [toggles/bit/cycle]
	double toggles_per_cycle{0.0};    // total_toggles / cycles
	size_t fanout{1};                 // Synthesized net fanout (from cached Yosys synth.json, or 1)
	bool fanout_from_synth{false};    // True if fanout came from cached Yosys synth.json
	double weighted_tog_per_cyc{0.0}; // toggles_per_cycle * fanout
	std::string hot_bits_profile;     // e.g. "16/16 uniform", "16/16 LSB-heavy", "1-bit"
	std::string rtl_snippet;          // Whitespace-stripped RTL source line at decl_line
};

struct module_toggle_stats {
	std::string module_name;
	std::string rel_file;
	double cycles{0.0};               // Estimated clock cycles for this module (clk_toggles / 2)
	double total_tog_per_cyc{0.0};
	double weighted_tog_per_cyc{0.0};
	double power_share_pct{0.0};      // % of total weighted_tog_per_cyc across all modules
	double avg_alpha{0.0};            // Average toggles/bit/cycle across non-clk/rst signals
	size_t total_bits{0};
	bool has_synth_fanout{false};
	std::vector<signal_toggle_stats> signals; // Sorted by weighted_tog_per_cyc desc
};

struct gate_hot_line_stats {
	std::string rel_file;
	int line{0};
	size_t comb_cells{0};
	size_t ff_cells{0};
	double tog_per_cyc{0.0};
	double weighted_tog_per_cyc{0.0};
	std::string rtl_snippet;
};

struct gate_module_toggle_stats {
	std::string module_name;
	std::string rel_file;
	double cycles{0.0};
	size_t comb_cells{0};
	size_t ff_cells{0};
	double comb_tog_per_cyc{0.0};
	double ff_tog_per_cyc{0.0};
	double weighted_tog_per_cyc{0.0};
	double power_share_pct{0.0};
	double avg_cell_alpha{0.0};
	bool is_behavioral_mem{false};
	std::vector<gate_hot_line_stats> hot_lines; // Sorted by weighted_tog_per_cyc desc
};

/**
 * @brief Parses and merges Verilator coverage.dat files across multiple testbenches,
 * filters to RTL files only, computes per-module line coverage and port toggle gaps,
 * and formats both compact summary tables and detailed system://verilog/coverage.md reports.
 */
class verilog_coverage_report {
public:
	// Parse and merge one or more Verilator .dat files, restricted to project RTL files (excluding tb/).
	static std::vector<module_coverage_stats> parse_and_merge(
		const std::filesystem::path &project_root,
		std::span<const std::string> rtl_files,
		std::span<const std::filesystem::path> dat_files);

	// Load previous per-module percentages from <tmp_dir>/verilog_coverage_last.json, attach deltas,
	// and persist the current percentages for the next run.
	static void apply_and_save_deltas(
		const std::filesystem::path &state_json_path,
		std::vector<module_coverage_stats> &stats);

	// Parse and merge user cover(...) points from formal property files across Verilator .dat files.
	static std::vector<formal_coverpoint> parse_formal_coverpoints(
		const std::filesystem::path &project_root,
		std::span<const std::string> formal_files,
		std::span<const std::filesystem::path> dat_files);

	// Parse and merge SystemVerilog covergroup / coverpoint / cross bins (t=covergroup) across Verilator .dat files.
	static std::vector<covergroup_stats> parse_covergroups(
		const std::filesystem::path &project_root,
		std::span<const std::filesystem::path> dat_files);

	// Format compact per-module coverage table for inline tool / CLI output.
	static std::string format_summary_markdown(
		std::span<const module_coverage_stats> stats,
		size_t merged_tb_count,
		bool include_vfs_pointer,
		std::span<const formal_coverpoint> formal_covers = {},
		std::span<const covergroup_stats> covergroups = {});

	// Format detailed per-module uncovered line ranges + RTL snippets + untoggled ports
	// for system://verilog/coverage.md (or CLI detailed output).
	static std::string format_detailed_markdown(
		std::span<const module_coverage_stats> stats,
		size_t merged_tb_count,
		std::span<const formal_coverpoint> formal_covers = {},
		std::span<const covergroup_stats> covergroups = {});

	// Persist the detailed report to <project_tmp>/verilog_coverage.md so system://verilog/coverage.md serves it.
	static bool write_report_file(const std::filesystem::path &report_path, std::string_view markdown);

	// Parse and merge per-bit toggle counts across Verilator .dat files, aggregate into bus-level
	// switching activity, normalize by clock cycles, and lazily weight by cached Yosys synth.json fanouts.
	static std::vector<module_toggle_stats> parse_and_merge_toggles(
		const std::filesystem::path &project_root,
		std::span<const std::string> rtl_files,
		std::span<const std::filesystem::path> dat_files,
		const std::filesystem::path &synth_cache_dir = {});

	// Format compact per-module switching-activity summary table sorted by Power Share descending.
	static std::string format_toggle_summary_markdown(
		std::span<const module_toggle_stats> stats,
		size_t merged_tb_count,
		bool include_vfs_pointer);

	// Format detailed per-signal bus-aggregated switching-activity report (with stripped RTL snippet column)
	// for system://verilog/toggles.md and per-module system://verilog/design/<dir>/<mod>.toggles.md.
	static std::string format_toggle_detailed_markdown(
		std::span<const module_toggle_stats> stats,
		size_t merged_tb_count);

	// Parse post-synthesis gate-level Verilator .dat files against Yosys gate_synth.json,
	// attributing LUT/gate and DFF output toggles to canonical RTL modules and original RTL src lines.
	static std::vector<gate_module_toggle_stats> parse_and_merge_gate_toggles(
		const std::filesystem::path &project_root,
		const std::filesystem::path &gate_netlist_path,
		const std::filesystem::path &gate_synth_json_path,
		std::span<const std::filesystem::path> dat_files);

	// Format compact gate-level power judgment summary table for inline verilog_simulate(gate_toggles=true) output.
	static std::string format_gate_toggle_summary_markdown(
		std::span<const gate_module_toggle_stats> stats,
		size_t passed_tb_count,
		size_t total_tb_count,
		size_t skipped_tb_count,
		std::string_view synth_model_label,
		bool include_vfs_pointer);

	// Format detailed gate-level switching report with per-module hot RTL lines and stripped RTL snippets.
	static std::string format_gate_toggle_detailed_markdown(
		std::span<const gate_module_toggle_stats> stats,
		size_t passed_tb_count,
		size_t total_tb_count,
		size_t skipped_tb_count,
		std::string_view synth_model_label);
};

} // namespace verilog
