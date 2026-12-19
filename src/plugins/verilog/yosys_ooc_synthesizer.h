#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace verilog {

/**
 * @brief Parameters for Parallel Out-of-Context (OOC) hierarchical Yosys synthesis.
 *
 * When a design has multiple non-trivial submodules, OOC synthesis:
 *   1. Runs a fast front-end elaboration pass (`read_slang --keep-hierarchy` + `hierarchy -top <top>`)
 *      to resolve all parameter overrides (`#(...)`), `localparam`s, and `generate` blocks into
 *      concrete RTLIL module specializations.
 *   2. Extracts each direct child submodule (+ its transitive descendants), hashes its RTLIL slice
 *      and synthesis settings, and synthesizes cache misses in parallel across CPU cores.
 *   3. Synthesizes `<top>` with OOC submodules blackboxed, links the mapped submodule RTLILs back in,
 *      and runs `flatten; opt_clean; write_json` so downstream `nextpnr` / netlist analyzers receive
 *      a clean flat netlist.
 */
struct yosys_ooc_options {
	std::string_view yosys_bin;
	bool use_slang{false};
	std::string_view yosys_inc_flags;
	std::span<const std::string> source_files;
	std::string_view target;              // "ecp5", "ice40", "gowin", "xc7", "gf180mcu", "sky130", "ihp_sg13g2"
	std::string_view top_module;          // Validated top module identifier
	std::string_view out_json_path;       // Output flat JSON netlist path
	std::string_view safe_yosys_args;     // Already validated extra Yosys synth args
	std::string_view quoted_liberty_file{}; // Already quoted .lib path (required for ASIC targets)
	double clock_period_ps{0.0};          // Optional target clock period in ps for ASIC `abc -D`
	std::map<std::string, std::string> parameters{}; // Optional validated Verilog parameter overrides (-G / chparam)
	bool no_abc9{false};              // Split around map_luts to use classic abc -lut {4,6}
	bool run_check{false};            // Run Yosys `check` + `stat` on final linked netlist
	int timeout_sec{600};
	size_t min_ooc_cells{10};         // Submodules with fewer RTLIL cells stay inline in top
	std::string_view cache_dir;       // Optional persistent cache directory (defaults to project tmp/ooc_cache)
	std::function<bool()> is_cancelled;
	std::function<void(int64_t done, int64_t total, std::string_view stage)> on_progress;
};

struct yosys_ooc_result {
	bool ok{false};
	bool used_ooc{false};       // True if OOC split ran; false if design had <2 OOC submodules (caller falls back)
	size_t total_submodules{0}; // Number of OOC submodules linked
	size_t cache_hits{0};       // Number of OOC submodules served from cache
	size_t synthesized{0};      // Number of OOC submodules synthesized in this run
	std::string failed_module;  // Non-empty if a specific submodule failed or timed out
	std::string combined_log;   // Captured Yosys stdout/stderr across stages
	std::string error;          // Human-readable error message when !ok
};

/**
 * @brief Parallel Out-of-Context (OOC) hierarchical Yosys synthesizer with content-addressed caching.
 */
class yosys_ooc_synthesizer {
public:
	// Parse a Yosys RTLIL text dump into a map of module_name -> complete RTLIL block (including attributes).
	static std::map<std::string, std::string> parse_rtlil_modules(std::string_view rtlil_text);

	// Extract a deterministic RTLIL string containing `root_module` and all its transitive child modules
	// from `all_modules`, ordered lexicographically for stable content hashing.
	static std::string extract_module_slice(const std::map<std::string, std::string> &all_modules,
	                                        const std::map<std::string, std::vector<std::string>> &module_children,
	                                        std::string_view root_module);

	// Compute a 128-bit hex content hash for an OOC cache key.
	static std::string hash_cache_key(std::string_view content);

	// Format a concise human-readable module label from a read_slang specialization name
	// (e.g. "cpu_decode$fenrus86_core.u_dec" -> "cpu_decode (u_dec)").
	static std::string format_display_name(std::string_view mod_name);

	// Format live OOC progress string. When exactly 1 module is still running, explicitly names it
	// ("waiting on: <mod>") so hangs in abc9 immediately pinpoint the offending module.
	static std::string format_progress_message(size_t done, size_t total, size_t cache_hits,
	                                           const std::set<std::string> &active_modules);

	// Run OOC hierarchical synthesis. If the elaborated top module has fewer than 2 eligible OOC
	// submodules, sets `out_result.used_ooc = false` and returns false with empty `error` so the
	// caller can seamlessly run single-pass synthesis.
	static bool synthesize(const yosys_ooc_options &opts, yosys_ooc_result &out_result);
};

} // namespace verilog
