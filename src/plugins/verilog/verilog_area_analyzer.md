# verilog_area_analyzer

## Goals & Design Intent
- Provide deep post-synthesis FPGA area analysis for area optimization workflows without bloating routine `verilog_compile` output:
  1. **Post-flatten per-instance resource attribution**: Attributes every mapped cell (`LUT4`/`LUT6`, `FF`, `CCU2C`/`CARRY`, `PFUMX`/`L6MUX21`, `BRAM`, `DSP`) back to its top-level hierarchical instance prefix (`u_lsq`, `u_prf`, `(top glue)`), giving true net area *after* cross-module `opt_clean` pruning (unlike standalone OOC numbers).
  2. **Automatic delta tracking vs. previous run**: Persists a lightweight JSON snapshot per module so iterative area experiments immediately show `Δ LUT4` and `Δ FF` per instance and overall.
  3. **Target FPGA capacity %**: Computes device utilization percentages from `turbostar.json` (`target` + `device`) for ECP5, iCE40, Artix-7/XC7, and Gowin parts.
  4. **Per-line RTL attribution**: Splits mapped `LUT4`/`FF`/`CCU2C` credit across Yosys `(* src = "file.sv:line" *)` tags and attaches inline RTL snippets to pinpoint the heaviest expressions/always blocks.
  5. **Area smell detectors**:
     - Per-instance `LUT/FF` ratio and unique `(clk, rst, ce)` control-set count (from mapped FFs).
     - Giant `$pmux` / crossbar mux trees (width × choices) and missed RAM inference hints (≥256-bit arrays with async read, >2 read ports, multi-write, or sync/async reset) from a fast pre-ABC Yosys JSON pass.

## Constraints & Invariants
- Never double-count cells when splitting `src` attribution across merged `abc9` LUT cones (each cell distributes `1.0 / unique_src_count` weight).
- Resolve relative RTL paths against `project_root` and guard against path traversal when loading inline source snippets.
- Handle both flat-synthesized netlists (falling back to output-net wire prefix or `src` filename stem when `abc9` generates anonymous `$abc$...` cell names) and OOC-flattened netlists (where `flatten` prepends `<inst>.` to every cell).

## Lessons Learned
- Standalone OOC submodule cell counts can overstate net savings when downstream `opt_clean` at top level already prunes dead outputs; attributing post-flatten `opt_clean` cells to instance prefixes gives the true net impact of every submodule.
