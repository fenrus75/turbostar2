#pragma once

#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"

namespace tools
{

struct verilog_compile_args {
	std::string requested_module;
	std::string safe_file;
	bool lint_only{false};
	bool synth_only{false};
	bool style{false};
	bool emit_fasm{false};          // For XC7/Artix-7: emit .fasm from nextpnr-himbaechel / nextpnr-xilinx
	bool emit_bitstream{false};     // Pack flashable bitstream into build/<module>.{bit,bin} (implies emit_fasm on XC7)
	int seed{1};                    // Starting placement seed passed to nextpnr --seed (range 1..1000000)
	int seeds{1};                   // Number of placement seeds to run in parallel for best-of-N selection (range 1..8)
	std::optional<bool> no_flatten; // Overrides turbostar.json fpga.no_flatten when set
	std::optional<bool> no_abc9;    // Overrides turbostar.json fpga.no_abc9 when set
	std::string requested_output_file{"tmp://synthesis.log"};
	std::string safe_output_file{"tmp://synthesis.log"};
	int timeout_sec{600};
	std::optional<int> wait_sec;
};

struct parsed_style_diagnostics {
	std::vector<std::string> tools_ran;
	std::vector<std::string> findings;
};

struct yosys_scc_entry {
	std::vector<std::string> cells; // Cell names from "Found an SCC: ..."
	std::string raw_note;           // Fallback note when no cell list (e.g. "Found logic loop ...")
	bool is_post_techmap{false};    // True if SCC appeared after simplemap/techmap/abc9
	bool from_abc9_internal{false}; // True if SCC was emitted inside Yosys's internal ABC9 pass
};

struct scc_location_hit {
	std::string location; // Clean project-relative "file.sv:line" (or "file.sv:start-end")
	std::string snippet;  // 1-line RTL source snippet when available
	size_t cell_count{0};
};

struct scc_attribution {
	bool is_post_techmap{false};
	size_t total_cells{0};
	size_t matched_cells{0};
	size_t ff_cell_count{0}; // Count of legalized FF/register cells inside the SCC
	std::vector<scc_location_hit> rtl_locations;
	std::vector<std::string> rtl_signals;
	std::vector<std::pair<std::string, size_t>> cell_types;
};

class verilog_compile_tool : public agentlib::llm_tool_action
{
      public:
	explicit verilog_compile_tool(verilog_compile_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

	// Diagnostic parsers for optional alternative linters (exposed for unit testing)
	static void parse_iverilog_output(/* untrusted */ std::string_view output,
	                                  std::vector<std::string> &out_errors,
	                                  std::vector<std::string> &out_warnings);
	static std::vector<std::string> parse_verible_lint_output(/* untrusted */ std::string_view output);
	static std::vector<std::string> parse_svlint_output(/* untrusted */ std::string_view output);
	static std::string format_style_diagnostics_markdown(const parsed_style_diagnostics &diag,
	                                                     std::string_view log_uri,
	                                                     size_t max_items = 15);

	// Combinational loop (SCC) parser, JSON attribution, and markdown formatter (exposed for unit testing)
	static std::vector<yosys_scc_entry> parse_yosys_scc_entries(/* untrusted */ std::string_view raw_output);
	static scc_attribution attribute_scc_from_yosys_json(/* untrusted */ const nlohmann::json &top_module_json,
	                                                     std::span<const std::string> scc_cells,
	                                                     std::string_view working_dir,
	                                                     bool is_post_techmap,
	                                                     size_t max_locations = 8,
	                                                     size_t max_signals = 10);
	static std::string format_scc_diagnostics_markdown(std::span<const yosys_scc_entry> entries,
	                                                   std::span<const scc_attribution> attributions,
	                                                   std::string_view log_uri,
	                                                   bool check_pass_clean = false);

      private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);
	verilog_compile_args args_;
};

} // namespace tools
