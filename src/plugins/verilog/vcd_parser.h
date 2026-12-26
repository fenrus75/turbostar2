#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace verilog
{

struct vcd_transition {
	uint64_t timestamp{0};
	std::string value;
};

struct vcd_signal {
	std::string full_name;    // e.g. "tb_main.uut.cpu8008.opcode"
	std::string short_name;   // e.g. "opcode"
	std::string scope;        // e.g. "tb_main.uut.cpu8008"
	std::string id_code;      // e.g. ":"
	std::string var_type;     // e.g. "wire", "reg"
	int bit_width{1};
	std::string slice;        // e.g. "[7:0]"
};

struct vcd_clock_info {
	std::string signal_name;
	uint64_t period{0};
	uint64_t first_edge_time{0};
	size_t posedge_count{0};
	size_t negedge_count{0};
};

struct vcd_sample_point {
	size_t tick{0};
	uint64_t timestamp{0};
	std::string edge; // "posedge", "negedge", or ""
	std::map<std::string, std::string> signal_values; // keyed by requested signal name -> formatted string
	std::map<std::string, std::string> signal_raw_values; // keyed by requested signal name -> raw binary string
	std::map<std::string, std::string> signal_full_names; // keyed by requested signal name -> canonical full name
	size_t collapsed_count{0}; // >0 indicates a collapsed run of identical cycles
	size_t end_tick{0};        // End tick index of collapsed run
	uint64_t end_timestamp{0}; // End timestamp of collapsed run
};

struct vcd_signal_stats {
	bool has_transitions{false};
	std::optional<size_t> first_toggle_tick;
	std::optional<uint64_t> first_toggle_time;
	double toggle_rate_percent{0.0};
	size_t toggle_count{0};
};

class vcd_parser
{
      public:
	~vcd_parser() = default;

	// Parse header only (definitions, timescale, signals) - fast
	bool parse_header(std::string_view untrusted_path, std::string &out_error);

	// Parse header only from an in-memory/mmap buffer
	bool parse_header_buffer(std::string_view content, std::string &out_error, std::string_view display_path = "");

	// Parse full simulation data
	bool parse_all(std::string_view untrusted_path, std::string &out_error);

	// Parse full simulation data from an in-memory/mmap buffer
	bool parse_all_buffer(std::string_view content, std::string &out_error, std::string_view display_path = "");

	// Optional qualifier hooks (wired by TurboStar's vcd_label_manager when linked;
	// left null in standalone libturbovcd builds so vcd_parser has zero external dependencies).
	using qualifier_lookup_fn = std::pair<std::string, bool> (*)(std::string_view file_path, std::string_view full_name);
	using qualifier_valid_fn = bool (*)(std::string_view raw_val, bool active_low);
	static void set_qualifier_hooks(qualifier_lookup_fn lookup, qualifier_valid_fn is_valid) noexcept;

	// Metadata accessors
	const std::string &get_date() const noexcept { return date_; }
	const std::string &get_version() const noexcept { return version_; }
	const std::string &get_timescale() const noexcept { return timescale_; }
	const std::string &get_file_path() const noexcept { return file_path_; }
	uint64_t get_start_time() const noexcept { return start_time_; }
	uint64_t get_end_time() const noexcept { return end_time_; }
	const std::vector<vcd_signal> &get_signals() const noexcept { return signals_; }

	// Direct read-only access to the sorted per-ID transition vector (nullptr if no transitions recorded)
	const std::vector<vcd_transition> *get_transitions(std::string_view id_code) const noexcept;

	// Format a raw VCD binary string (e.g. "00110110") as canonical hexadecimal ("0x36")
	static std::string format_binary_as_hex(std::string_view bin);

	// Signal lookups with optional context scope preference for ambiguous suffix/leaf matches
	const vcd_signal *find_signal(std::string_view name_or_path, std::string_view preferred_scope = "") const;
	std::vector<const vcd_signal *> filter_signals(std::string_view scope_filter, std::string_view glob_pattern) const;

	// Rank the closest existing VCD signals for a typo'd or wrong-scope signal lookup.
	[[nodiscard]] std::vector<std::string> suggest_similar_signals(std::string_view name_or_path,
	                                                               std::string_view preferred_scope = "",
	                                                               size_t max_results = 5) const;

	// Format an actionable "signal not found" error including closest existing signal suggestions
	// and a targeted `vcd_file_info` (or CLI `turbostar-verilog vcd-info`) command.
	[[nodiscard]] std::string format_signal_not_found_error(std::string_view requested_name,
	                                                        std::string_view display_vcd_path,
	                                                        std::string_view preferred_scope = "",
	                                                        bool cli_mode = false) const;

	// Clock analysis
	std::optional<vcd_clock_info> detect_clock() const;
	std::optional<vcd_clock_info> analyze_clock(std::string_view clock_signal_name) const;

	// Sample waveform data at clock edges
	// edge_mode: "posedge", "negedge", "both"
	std::vector<vcd_sample_point> sample_wave(
		std::string_view clock_signal,
		std::string_view edge_mode,
		const std::vector<std::string> &requested_signals,
		std::optional<size_t> start_tick,
		std::optional<size_t> end_tick,
		std::optional<uint64_t> start_time,
		std::optional<uint64_t> end_time,
		size_t max_rows,
		std::string &out_error,
		bool collapse_idle = false,
		char default_radix = 'x',
		std::string_view initial_preferred_scope = "",
		bool use_qualifiers = true
	) const;

	// Fast O(1)-amortized check for whether a signal ever changes value during the simulation
	bool has_signal_transitions(const vcd_signal &sig) const noexcept;

	// Compute toggle statistics for a signal
	// If clock_signal is provided (or auto-detected), computes first_toggle_tick and cycle-by-cycle toggle rate.
	// Otherwise computes physical timestamp of first toggle and raw change count.
	// Optional start_tick and end_tick bound evaluation to the tick interval [start_tick, end_tick].
	// If cached_posedge_times is non-empty, reuses precomputed clock posedge timestamps instead of re-detecting the clock.
	vcd_signal_stats compute_signal_stats(
		const vcd_signal &sig,
		std::string_view clock_signal = "",
		std::optional<size_t> start_tick = std::nullopt,
		std::optional<size_t> end_tick = std::nullopt,
		std::span<const uint64_t> cached_posedge_times = {}
	) const;

	// Return the earliest simulation timestamp the signal has held its value at target_time
	uint64_t get_signal_since_time(const vcd_signal &sig, uint64_t target_time) const;

	// O(log N) point-in-time raw VCD value lookup for a signal at target_time.
	// Returns std::nullopt if no transition occurred at or before target_time.
	// When out_since_time is non-null, writes the earliest timestamp the signal held this value.
	std::optional<std::string_view> value_at(const vcd_signal &sig, uint64_t target_time,
	                                         uint64_t *out_since_time = nullptr) const noexcept;

	// Extract clock edge timestamps for a given clock signal and edge mode ("posedge", "negedge", "both")
	std::vector<uint64_t> get_clock_edge_times(
		std::string_view clock_signal,
		std::string_view edge_mode = "posedge"
	) const;

	// Return the earliest clock tick index the signal has held its value at target_time.
	// Returns std::nullopt if the value was established prior to the first clock edge (initialization).
	// If cached_edge_times is provided, reuses the precomputed edge timestamps.
	// If no clock is detected/available, returns std::nullopt.
	std::optional<size_t> get_signal_since_tick(
		const vcd_signal &sig,
		uint64_t target_time,
		std::string_view clock_signal = "",
		std::string_view edge_mode = "posedge",
		std::span<const uint64_t> cached_edge_times = {}
	) const;

      private:
	std::string date_;
	std::string version_;
	std::string timescale_{"1ps"};
	uint64_t start_time_{0};
	uint64_t end_time_{0};
	bool header_parsed_{false};
	bool data_parsed_{false};
	std::string file_path_;

	std::vector<vcd_signal> signals_;
	std::map<std::string, std::vector<size_t>> id_to_signals_; // id_code -> list of indices in signals_
	std::map<std::string, size_t> name_to_signal_idx_;         // full_name -> index in signals_

	struct transparent_string_hash {
		using is_transparent = void;
		size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
		size_t operator()(const std::string &s) const noexcept { return std::hash<std::string_view>{}(s); }
		size_t operator()(const char *s) const noexcept { return std::hash<std::string_view>{}(s); }
	};

	// Time-stamped raw value changes: id_code -> monotonically sorted vector of (timestamp, raw value string).
	// VCD streams are timestamp-ordered, so contiguous vectors avoid per-transition red-black tree nodes.
	std::unordered_map<std::string, std::vector<vcd_transition>, transparent_string_hash, std::equal_to<>> id_transitions_;
	std::vector<uint64_t> timestamps_;

	void parse_header_tokens(std::string_view content, std::string &out_error);
	void parse_body_tokens(std::string_view content);
};

} // namespace verilog
