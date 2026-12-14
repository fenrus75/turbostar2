# verilog_area_info_tool

## Goals & Design Intent
- Provide a dedicated `verilog_area_info` tool for FPGA area optimization workflows, complementing `verilog_logic_depth` / `verilog_pnr_timing` (timing) and `verilog_simulate(gate_toggles=true)` (power).
- Automatically enables `no_flatten=true` (OOC parallel cached synthesis + post-flatten `opt_clean`) unless explicitly overridden with `no_flatten=false`, ensuring 100% exact per-instance cell attribution and multi-core synthesis speed.
- Combines Phase 1 (post-flatten per-instance LUT/FF/Carry/Mux/BRAM/DSP table, Δ vs. previous run, % of FPGA device capacity, LUT/FF ratio, control-set diversity, per-line RTL hotspots with inline snippets) and Phase 2 (fast pre-ABC `$pmux` crossbar and missed-RAM inference smell detection).
- Persists the full detailed report to `system://verilog/area.md` and per-module `system://verilog/design/<dir>/<module>.area.md` while returning a concise inline summary.

## Constraints & Invariants
- Supports bounded-wait async execution via `background_task_manager::run_with_wait` so large CPU syntheses report live OOC progress in `manage_task`.
- Never writes to the project source tree; all scratch JSONs, snapshots, and VFS reports live under `<project_tmp>` (falling back to `<project_root>/.turbostar_tmp` when `/tmp` is isolated under `PrivateTmp=true`).

## Lessons Learned
- Enabling `no_flatten=true` by default inside `verilog_area_info` avoids losing hierarchical instance prefixes under flat `abc9` while reusing the persistent OOC cache shared with `verilog_compile` and `verilog_pnr_timing`.
