#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace verilog
{

enum class endpoint_kind {
	register_cell,
	input_port,
	output_port,
	clock,
	constant,
	unconnected,
	floating
};

enum class path_category {
	in_to_reg,
	reg_to_out,
	reg_to_reg,
	in_to_out
};

struct port_timing_info {
	std::string name;
	std::string direction; // "input" or "output"
	size_t bit_width{1};
	int layers{0}; // -1 if clock, unconnected, or floating
	endpoint_kind endpoint{endpoint_kind::unconnected};
	std::string endpoint_desc; // "Register", "Output", "Input", "Clock", "Constant", "Unconnected", "Floating"
	std::string bound_signal_or_cell; // e.g. "value_reg" or "next_flags"
	std::vector<int> bit_ids;
};

struct path_hop {
	std::string cell_name;
	std::string cell_type;
	std::string net_name;
	std::string src_location; // "file.sv:line"
	std::string input_hints;  // comma-separated signal names, e.g. "input1[0], input2[0]"
};

struct timing_path {
	path_category category{path_category::reg_to_reg};
	size_t depth{0}; // layers of logic
	std::string startpoint;
	endpoint_kind start_kind{endpoint_kind::register_cell};
	std::string start_src;
	std::string endpoint;
	endpoint_kind end_kind{endpoint_kind::register_cell};
	std::string end_src;
	std::string note; // optional note (e.g. shared bottleneck)
	std::vector<path_hop> hops;
};

struct source_signal_info {
	std::string name;
	std::string src_location;
	path_category category{path_category::reg_to_reg};
};

struct bottleneck_group {
	std::string endpoint;
	endpoint_kind end_kind{endpoint_kind::register_cell};
	std::string end_src;
	size_t depth{0};
	std::vector<path_category> categories;
	std::vector<source_signal_info> sources;
	std::vector<path_hop> hops;
	std::string note;
};

struct area_summary {
	size_t lut_count{0};
	size_t ff_count{0};
	size_t carry_count{0};
	size_t ram_count{0};
	size_t dsp_count{0};
	size_t other_comb_count{0};
	size_t total_cells{0};
};

// Priority-ordered categories for notable per-port boundary timing transitions
// detected when re-annotating a module's `.sv` header.
enum class port_timing_change_kind : uint8_t {
	regressed_over_spec = 0, // Entered over-goal / FLOATING, or over-goal depth increased
	regressed_from_zero = 1, // Lost boundary register (0 -> comb)
	improved_into_spec = 2,  // Recovered from over-goal / FLOATING into goal (comb or 0)
	improved_to_zero = 3,    // Gained boundary register (comb -> 0)
};

struct port_timing_change {
	std::string module_name;
	std::string port_name;
	std::string old_tag;
	std::string new_tag;
	port_timing_change_kind kind{port_timing_change_kind::improved_to_zero};
	int new_layers{0};
};

class netlist_graph_analyzer
{
      public:
	netlist_graph_analyzer() = default;

	// Load and parse JSON netlist (following untrusted data rules)
	bool load_from_file(std::string_view untrusted_path, std::string &out_error, std::string_view module_name = "");
	bool load_from_json_string(std::string_view untrusted_json, std::string &out_error, std::string_view module_name = "");
	bool load_from_json(const nlohmann::json &j, std::string &out_error, std::string_view module_name = "");

	// Synthesize with Yosys on-the-fly and load resulting netlist
	bool synthesize_and_load(std::string_view module_name, std::span<const std::string> source_files,
	                         std::string_view target_mode, std::string &out_error,
	                         int timeout_sec = 600, std::function<bool()> is_cancelled = nullptr,
	                         bool no_flatten = false, bool no_abc9 = false);

	// Queries
	const std::string &get_module_name() const noexcept { return module_name_; }
	const std::vector<port_timing_info> &get_input_ports() const noexcept { return input_ports_; }
	const std::vector<port_timing_info> &get_output_ports() const noexcept { return output_ports_; }
	size_t get_max_reg_to_reg_depth() const noexcept { return max_reg_to_reg_depth_; }
	const area_summary &get_area_summary() const noexcept { return area_summary_; }

	// Extract worst paths across the module (sorted descending by depth)
	std::vector<timing_path> get_worst_paths(std::optional<path_category> category = std::nullopt, size_t top_k = 3) const;

	// Extract worst bottleneck groups (merging paths that converge on the same sink endpoint)
	std::vector<bottleneck_group> get_worst_bottlenecks(std::optional<path_category> category = std::nullopt, size_t top_k = 3) const;

	// Helpers for compact signal/bit formatting
	static std::string format_source_ranges(std::span<const source_signal_info> sources);
	static std::string compact_signal_names(std::span<const std::string> names);

	// Format port timing tables, full logic-depth report, standalone area summary, and in-place .sv port annotations
	std::string generate_timing_markdown(std::string_view target_mode = "Generic LUT4", bool include_area = true) const;
	std::string generate_logic_depth_report_markdown(std::string_view target_mode = "Generic LUT4",
	                                                 size_t top_k = 3,
	                                                 bool group_by_sink = true,
	                                                 bool collapse = true,
	                                                 int show_code = 1,
	                                                 std::string_view base_dir = "") const;
	std::string format_area_markdown(std::string_view target_mode = "Generic LUT4") const;
	static std::string format_port_timing_tag(const port_timing_info &port, int port_depth_goal = 0);
	static std::optional<port_timing_change> classify_port_timing_change(std::string_view module_name,
	                                                                     std::string_view port_name,
	                                                                     std::string_view old_tag,
	                                                                     std::string_view new_tag,
	                                                                     int port_depth_goal = 0,
	                                                                     int new_layers = 0);
	static std::string format_notable_changes_markdown(std::span<const port_timing_change> changes,
	                                                   size_t max_items = 5);
	std::string annotate_verilog_source(std::string_view untrusted_sv_content,
	                                    size_t &out_ports_annotated,
	                                    int port_depth_goal = 0,
	                                    std::vector<port_timing_change> *out_changes = nullptr) const;
	bool update_verilog_file_annotations(std::string_view safe_sv_path,
	                                     size_t &out_ports_annotated,
	                                     std::string &out_error,
	                                     int port_depth_goal = 0,
	                                     std::vector<port_timing_change> *out_changes = nullptr) const;

	// Helper to check if a cell type is a sequential element
	static bool is_sequential_cell_type(std::string_view type) noexcept;
	static bool is_lut_cell_type(std::string_view type) noexcept;
	static bool is_carry_cell_type(std::string_view type) noexcept;
	static bool is_ram_cell_type(std::string_view type) noexcept;
	static bool is_dsp_cell_type(std::string_view type) noexcept;

	// Helper to check if a pin is a clock pin
	static bool is_clock_pin(std::string_view cell_type, std::string_view port_name) noexcept;

	// Helper to check if a pin is a sequential sink pin (D, E, R, S, etc.)
	static bool is_sequential_sink_pin(std::string_view cell_type, std::string_view port_name) noexcept;

	// Helper to check if a pin is a sequential source pin (Q, etc.)
	static bool is_sequential_source_pin(std::string_view cell_type, std::string_view port_name) noexcept;

	// Helper to check if a file is a synthesizable source file (excluding testbenches, backups, etc.)
	static bool is_synthesis_source_file(const std::filesystem::path &p);

      private:
	struct cell_pin_ref {
		size_t cell_idx{0};
		std::string port_name;
		size_t pin_idx{0};
	};

	struct internal_cell {
		std::string name;
		std::string type;
		std::string src_raw;
		std::string register_name;
		std::string register_src;
		bool is_sequential{false};
		std::map<std::string, std::vector<int>> input_conns;  // port -> bit IDs
		std::map<std::string, std::vector<int>> output_conns; // port -> bit IDs
		std::vector<int> all_input_bits;
		std::vector<int> all_output_bits;
	};

	struct bit_driver {
		enum class driver_type { primary_input, cell_q, cell_comb, constant, none };
		driver_type type{driver_type::none};
		std::string name; // port name or cell name
		std::string pin_name;
		std::string src;
		size_t cell_idx{0};
	};

	struct downstream_subpath {
		int depth{-1};
		std::string endpoint_name;
		endpoint_kind end_kind{endpoint_kind::unconnected};
		std::string end_src;
		std::vector<path_hop> hops;
	};

	struct downstream_cache_entry {
		downstream_subpath worst_reg;
		downstream_subpath worst_out;
		bool reaches_clock{false};
		bool computed{false};
	};

	struct upstream_subpath {
		int depth{-1};
		std::string startpoint_name;
		endpoint_kind start_kind{endpoint_kind::unconnected};
		std::string start_src;
		std::vector<path_hop> hops;
	};

	struct upstream_cache_entry {
		upstream_subpath worst_reg;
		upstream_subpath worst_in;
		bool computed{false};
	};

	std::string module_name_;
	std::string netlist_dir_;
	std::vector<port_timing_info> input_ports_;
	std::vector<port_timing_info> output_ports_;
	size_t max_reg_to_reg_depth_{0};
	area_summary area_summary_{};
	std::vector<timing_path> all_reg_to_reg_paths_;
	std::vector<timing_path> all_in_to_reg_paths_;
	std::vector<timing_path> all_reg_to_out_paths_;
	std::vector<timing_path> all_in_to_out_paths_;

	std::vector<internal_cell> cells_;
	std::map<int, bit_driver> bit_drivers_;
	std::map<int, std::vector<cell_pin_ref>> bit_loads_;
	std::map<int, std::vector<std::string>> bit_output_port_loads_; // bit_id -> output port names
	std::map<int, std::string> bit_to_net_name_;
	std::map<int, std::string> bit_to_src_loc_;
	std::map<int, std::string> bit_to_user_name_;
	std::map<std::string, std::string> net_alias_map_;
	std::map<int, downstream_cache_entry> memo_downstream_;
	std::set<int> recursion_stack_;
	std::map<int, upstream_cache_entry> memo_upstream_;
	std::set<int> upstream_recursion_stack_;
	void build_graph(const nlohmann::json &mod_obj);
	void analyze_paths();
	downstream_cache_entry compute_downstream(int bit_id);
	upstream_cache_entry compute_upstream(int bit_id);
};

} // namespace verilog
