#pragma once

#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/yosys_netlist_reader.h"

#include <string>
#include <string_view>
#include <vector>
#include <span>
#include <map>
#include <optional>
#include <nlohmann/json.hpp>

namespace verilog {

/**
 * @brief Clock domain frequency and slack metrics parsed from nextpnr.
 */
struct clock_domain_timing {
	std::string domain_name;
	double constraint_mhz{0.0};
	double achieved_mhz{0.0};
	double min_achieved_mhz{0.0};
	double max_achieved_mhz{0.0};
	size_t seed_count{1};
	double slack_ns{0.0};
	bool met{true};
};

/**
 * @brief Physical hardware resource utilization parsed from nextpnr.
 */
struct device_resource_utilization {
	std::string resource_name;
	size_t used{0};
	size_t available{0};
	double percentage{0.0};
};

/**
 * @brief Categorization of timing path endpoints.
 */
enum class timing_path_type {
	reg_to_reg,
	in_to_reg,
	reg_to_out,
	in_to_out,
	unknown
};

/**
 * @brief Single hop in a physical critical path.
 */
struct timing_hop {
	std::string type;       // "clk-to-q", "routing", "logic", "setup", "source"
	double delay_ns{0.0};
	std::string from_cell;
	std::string from_port;
	std::string to_cell;
	std::string to_port;
	std::string net_name;

	// Correlated RTL locations & physical properties
	std::string cell_type;
	std::string cell_src_location;
	std::string cell_hint;
	std::string net_src_location;
	std::string clean_net;
	std::string from_loc;
	std::string to_loc;
	int distance{0};
	size_t fanout{0};
};
/**
 * @brief Analyzed physical critical path.
 */
struct timing_critical_path {
	timing_path_type path_type{timing_path_type::unknown};
	std::string startpoint;
	std::string start_src;
	std::string endpoint;
	std::string end_src;
	double total_delay_ns{0.0};
	double logic_delay_ns{0.0};
	double routing_delay_ns{0.0};
	double setup_delay_ns{0.0};
	double clk_to_q_delay_ns{0.0};
	std::vector<timing_hop> hops;
};

/**
 * @brief Grouped bottleneck entry for paths converging on the same endpoint register.
 */
struct timing_bottleneck_group {
	std::string endpoint;
	std::string end_src;
	double worst_delay_ns{0.0};
	double worst_logic_delay_ns{0.0};
	double worst_routing_delay_ns{0.0};
	timing_path_type path_type{timing_path_type::unknown};
	std::vector<std::string> sources;
	std::vector<timing_hop> representative_hops;
};

/**
 * @brief Summary of an additional sequential endpoint bottleneck from detailed_net_timings.
 */
struct timing_endpoint_summary {
	std::string raw_endpoint_cell;
	std::string endpoint;
	std::string end_src;
	std::vector<std::string> sibling_endpoints;
	std::string raw_driver_cell;
	std::string driver_src;
	std::string raw_net_name;
	std::string clean_net;
	std::string port;
	timing_path_type path_type{timing_path_type::reg_to_reg};
	double total_delay_ns{0.0};
	double implied_fmax_mhz{0.0};
	size_t fanout{0};
};

/**
 * @brief Analyzer for nextpnr place-and-route timing and utilization reports.
 *
 * Correlates physical cells and nets in timing.json against Yosys netlist JSON
 * to recover original SystemVerilog file:line anchors, computes logic vs routing
 * delay breakdowns, and pinpoints Reg -> Reg clock limiting bottlenecks.
 */
class nextpnr_timing_analyzer {
public:
	nextpnr_timing_analyzer() = default;

	// Load existing timing.json and optional netlist.json from file
	bool load_from_files(std::string_view timing_json_path, std::string_view netlist_json_path, std::string &out_error);

	// Load from JSON strings in memory
	bool load_from_json_strings(/* untrusted */ std::string_view timing_json_content,
	                            /* untrusted */ std::string_view netlist_json_content,
	                            std::string &out_error);

	// Parse a live stdout/stderr line from nextpnr into a concise progress label
	// (e.g. "HeAP iter 15 (wirelen 21765)", "SA iter 20 (wirelen 17714)", "Router2 iter 42, 310 failed nets").
	// Returns empty string if the line is not a progress milestone.
	[[nodiscard]] static std::string parse_nextpnr_progress_line(std::string_view line);

	/**
	 * @brief Planned router selection & alternate-router probe configuration for a PnR run.
	 */
	struct router_plan {
		bool explicit_override{false}; // True when user configured --router in nextpnr_args
		std::string primary_router;    // "router1", "router2", or "" (explicit/unsupported)
		std::string probe_router;      // Alternate router ("router2" or "router1"), or ""
		int primary_seeds{1};          // Number of primary-router seeds
		bool run_probe{false};         // Whether to run 1 alternate-router probe seed
		double estimated_lut_pct{0.0}; // Post-Yosys LUT % of target device
	};

	// Plan automatic router1/router2 selection and alternate-router probe seed allocation:
	// - If safe_extra_pnr_args already specifies --router, honors it unconditionally (no probe).
	// - Otherwise on ecp5/ice40:
	//   - > 85% device LUTs: primary=router2, skip router1 probe completely (unroutable/thrashing).
	//   - 50..85% device LUTs: primary=router2 + 1 time-capped router1 probe.
	//   - < 50% device LUTs: primary=router1 + 1 time-capped router2 probe.
	//   - When probing: adds +1 seed over asked when asked < 4, absorbs into asked when asked >= 4.
	[[nodiscard]] static router_plan plan_router_strategy(std::string_view target,
	                                                      std::string_view safe_extra_pnr_args,
	                                                      double estimated_lut_pct,
	                                                      int asked_seeds);

	// Synthesize RTL with Yosys and run nextpnr on demand
	// requested_seeds == 0: adaptive multi-seed (up to 5 seeds within 10s budget); >= 1: run exact seed count
	// Optional on_progress(done, total, stage) reports live seed completion and best Fmax so far.
	bool synthesize_and_route(const fpga_target_config &cfg, std::span<const std::string> sources, std::string &out_error,
	                          int timeout_sec = 600, std::function<bool()> is_cancelled = nullptr, int requested_seeds = 0,
	                          std::function<void(int64_t, int64_t, std::string_view)> on_progress = nullptr);

	// Access parsed metrics
	// Clean and normalize synthetic net names (e.g. cpu8008.A_reg.load_SB_LUT4... -> cpu8008.A_reg.load)
	static std::string normalize_net_name(std::string_view raw_net) {
		return yosys_netlist_reader::normalize_net_name(raw_net);
	}
	// Format source location for concise display (strips techmap line numbers e.g. cells_map.v:26-27 -> cells_map.v, and makes paths project-relative)
	static std::string clean_display_location(std::string_view loc, std::string_view working_dir = "") {
		return yosys_netlist_reader::clean_display_location(loc, working_dir);
	}
	// Get fanout (sink count) of a net or bit
	size_t get_net_fanout(std::string_view net_name) const;

	const std::vector<clock_domain_timing> &clock_domains() const { return clock_domains_; }
	const std::vector<device_resource_utilization> &utilization() const { return utilization_; }
	const std::vector<timing_critical_path> &critical_paths() const { return critical_paths_; }

	// Get Reg -> Reg critical paths (or all paths if filter_reg_to_reg is false)
	std::vector<timing_critical_path> get_filtered_paths(bool reg_to_reg_only = true, size_t top_k = 5) const;

	// Group paths by bottleneck sink endpoint
	std::vector<timing_bottleneck_group> get_sink_grouped_bottlenecks(bool reg_to_reg_only = true, size_t top_k = 5) const;

	// Get top distinct endpoint bottlenecks from detailed_net_timings
	std::vector<timing_endpoint_summary> get_top_endpoint_timings(bool reg_to_reg_only = true, bool group_by_sink = true, size_t top_k = 5) const;

	// Format complete timing analysis report in Markdown
	std::string generate_timing_markdown(bool reg_to_reg_only = true, bool group_by_sink = true, size_t top_k = 5, bool collapse = true, bool show_segments = false, int show_code = 1) const;
private:
	// Helpers for netlist correlation
	void parse_timing_json(/* untrusted */ const nlohmann::json &j);
	void parse_netlist_json(/* untrusted */ const nlohmann::json &j);
	void correlate_paths();

	std::string resolve_cell_src(std::string_view raw_cell, std::string &out_hint, bool is_endpoint = false) const;
	std::string resolve_cell_type(std::string_view raw_cell) const;
	std::string resolve_net_src(std::string_view raw_net) const;
	std::string resolve_alias(std::string_view net_name) const;
	static std::string normalize_cell_name(std::string_view raw_cell);

	std::string netlist_dir_;
	std::vector<clock_domain_timing> clock_domains_;
	std::vector<device_resource_utilization> utilization_;
	std::vector<timing_critical_path> critical_paths_;
	std::vector<timing_endpoint_summary> detailed_endpoints_;
	std::vector<std::pair<int, double>> seed_fmax_results_; // (seed_id, primary_fmax_mhz) in seed order
	int median_seed_{0};
	std::string primary_router_;
	double router_lut_pct_{0.0};
	bool probe_ran_{false};
	std::string probe_router_;
	double probe_fmax_mhz_{0.0};
	double probe_duration_sec_{0.0};
	bool probe_aborted_{false};
	bool probe_failed_{false};

	// Netlist cache for correlation
	struct cell_info {
		std::string type;
		std::string src_raw;
	};
	struct net_info {
		std::string src_raw;
		std::vector<int> bits;
	};
	std::string top_module_name_;
	std::map<std::string, cell_info> netlist_cells_;
	std::map<std::string, net_info> netlist_nets_;
	std::map<std::string, std::string> net_alias_map_;
	std::map<std::string, std::string> lut_to_packed_dff_;
	std::map<std::string, std::string> dff_to_reg_name_;
	std::map<std::string, std::string> cell_to_output_user_net_;
	std::map<std::string, std::set<std::string>> file_to_scopes_;
	std::map<std::string, std::string> netlist_ports_; // port_name -> direction
	std::map<int, size_t> bit_sink_counts_;
	std::map<std::string, size_t> net_fanouts_;
};

} // namespace verilog
