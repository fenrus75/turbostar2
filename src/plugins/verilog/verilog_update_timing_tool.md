# verilog_update_timing_tool

## Goals & Constraints
- Automatically scans project directories for Verilog/SystemVerilog files (`.sv`, `.v`), respecting `sv_path` configured in `turbostar.json`.
- Extracts declared module names and computes logic depth metrics using `netlist_graph_analyzer`, defaulting target architecture from project settings (`cfg.target`).
- Annotates module port declarations in-place inside `.sv`/`.v` source files with vertically aligned `// [timing: ...]` comments (e.g., `// [timing: 0 -> Reg]`, `// [timing: 13 <- Reg]`), preserving user comments.
- Skips modifying source files for any module whose synthesis fails, and emits a Markdown summary table showing per-module Reg->Reg depth, LUT/FF area, port counts, and status.
## Lessons Learned
- Stripping single-line and block comments before regex module extraction prevents false positives from commented-out code or architectural notes.
- Writing timing contracts directly on `.sv` port lines (`// [timing: ...]`) rather than separate `.timing.md` sidecar files ensures coding agents see input/output logic depths immediately whenever reading a module interface.
- **Two-Phase Parallel Synthesis + Sequential Annotation**: Running `netlist_graph_analyzer::synthesize_and_load()` in parallel across host cores (bounded by `scoped_eda_permit`) and deferring all in-place `update_verilog_file_annotations()` file rewrites to a sequential Phase 2 pass avoids write races on multi-module `.sv` files and prevents rewriting a file while another Yosys worker is reading it.
- Forwarding `cfg.no_flatten` and `cfg.no_abc9` at all hierarchy levels lets mid-level and top-level modules share the content-addressed OOC `.il` cache (while leaf modules automatically fall through to direct synthesis) and prevents flat `abc9` hangs on large subsystems.
