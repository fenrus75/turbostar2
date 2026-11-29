#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace verilog
{

/**
 * @brief Mirrored per-module design sidecar VFS (`system://verilog/design/...`) and live FSM Mermaid extractor.
 *
 * Maps every RTL source file `<rel_dir>/<stem>.sv` under the project root to a structured sidecar namespace:
 *   - `system://verilog/design/<rel_dir>/<stem>.formal.md`   (persisted per-module SymbiYosys report)
 *   - `system://verilog/design/<rel_dir>/<stem>.mutation.md` (persisted per-module mutation coverage & gaps)
 *   - `system://verilog/design/<rel_dir>/<stem>.coverage.md` (persisted per-module Verilator line/port coverage)
 *   - `system://verilog/design/<rel_dir>/<stem>.mermaid`     (live on-demand FSM `stateDiagram-v2` extracted from RTL)
 *
 * Persisted sidecars live under `<project_tmp>/verilog_design/` so parallel or single-module tool runs never
 * clobber other modules' reports, while `.mermaid` diagrams are generated live on read so they never go stale.
 */
class verilog_design_vfs
{
      public:
	// Compute the project-relative stem (without `.sv`/`.v` extension) for `source_file` (e.g. "src/sequencer_mod").
	[[nodiscard]] static std::string relative_design_stem(std::string_view project_root,
	                                                      std::string_view source_file);

	// Compute the `system://verilog/design/<rel_stem>.<kind>` URI for a source file and sidecar kind
	// (e.g. kind = "formal.md", "mutation.md", "coverage.md", "mermaid").
	[[nodiscard]] static std::string sidecar_uri(std::string_view project_root,
	                                             std::string_view source_file,
	                                             std::string_view kind);

	// Compute the on-disk backing path `<project_tmp>/verilog_design/<rel_stem>.<kind>`.
	[[nodiscard]] static std::filesystem::path sidecar_disk_path(std::string_view project_root,
	                                                             std::string_view source_file,
	                                                             std::string_view kind);

	// Persist a sidecar document under `<project_tmp>/verilog_design/` and return its `system://verilog/design/...` URI.
	// Thread-safe for concurrent per-module writers targeting disjoint files.
	static std::string write_sidecar(std::string_view project_root,
	                                 std::string_view source_file,
	                                 std::string_view kind,
	                                 std::string_view content);

	// Extract a Mermaid `stateDiagram-v2` directly from a SystemVerilog source string containing
	// a `typedef enum` FSM and `case (state)` transitions. Returns std::nullopt if no FSM is found.
	[[nodiscard]] static std::optional<std::string> extract_fsm_mermaid(std::string_view sv_source,
	                                                                    std::string_view source_label = "");

	// Register the `verilog/design/` dynamic subtree handler with `turbostar::system_vfs_provider`.
	// Safe to call multiple times (idempotent).
	static void register_vfs_subtree();
};

} // namespace verilog
