# `verilog_formal_mutator`

## Goals & Constraints
- Provides native, zero-boilerplate RTL mutation testing built directly on Yosys's built-in `mutate` pass (`mutate -list` and `mutate -ctrl`), with **zero dependency on the external `mcy` Python package**.
- Measures both **Formal Coverage %** (assert failures + unreachable coverpoints in `formal/*_props.sv`) and **Combined Coverage %** (formal + Verilator simulation assertions / VCD divergence / stdout divergence).
- Filters equivalent (dead/masked) mutations **lazily on survivors only** via a bounded `miter -equiv` + `sby` BMC check so agents never waste turns trying to write assertions for unobservable mutations.
- Supports two distinct workflows:
  1. `mode="mutate"`: unbiased statistical coverage measurement across full `max_mutations` budget.
  2. `mode="gaps"`: early-stopping inner loop returning `max_findings` (default 5) distinct, deduplicated `(file:line, wire)` confirmed blind spots with RTL snippets and diverging output ports.
- Strictly obeys `background_task_handle` worker budgets (`allocated_workers()`), live progress reporting, and cooperative cancellation.

## Lessons Learned
- `yosys mutate -list` often emits **multiple `-src` tokens** per line: the first is the port/wire declaration, while the **last `-src`** is the actual RTL expression site (`file.sv:start_line.col-end_line.col`). Always parse the last `-src` tag so reported lines point directly to the mutated logic.
- Rewriting `yosys mutate -ctrl mutsel` from a module port into an internal `reg` driven by `$value$plusargs("MUTSEL=%d", mutsel)` allows Verilator to compile a testbench **once** for all formal survivors with **zero changes to any testbench**, even when the DUT is instantiated inside a larger parent hierarchy.
- Elaborating RTL-only in Stage 1 (`mutate -list`) while elaborating RTL + `formal/*_props.sv` in Stage 2 (`sby`) shifts Yosys's internal `$N` cell IDs (`$procmux$N`, `$procdff$N`, etc.), causing `mutate` in Stage 2 to fail with `ERROR: Cell ... not found`. Elaborating RTL + formal **once** into `prepped.il` (`write_rtlil`) and reusing `read_rtlil prepped.il` across Stages 2–4 (with `chformal -remove` in Stages 3–4) guarantees 100% cell-ID identity and eliminates redundant `read_slang` + `prep` overhead. Always classify `DONE (ERROR` / `ERROR: Cell` in SBY logs explicitly as `mutation_verdict::error` rather than falling through as a formal survivor.
- SBY timeouts in Stage 2 (`Command timed out` / `DONE (TIMEOUT`) MUST be classified explicitly as `mutation_verdict::uncovered_timeout` rather than falling through as formal survivors; otherwise Stage 4's equivalence miter proves non-equivalence and mislabels CPU-starved timeouts as `UNCOVERED (confirmed non-equiv)`. Running a k-induction `prove` fallback on clean BMC survivors (when the module's formal mode allows `prove`) catches unbounded invariant violations without paying induction cost on mutants already killed by fast BMC.
- SystemVerilog modules frequently place one or more `import pkg::*;` clauses between `module <name>` and `#(parameter ...)`. `extract_module_parameter_names()` must skip those import clauses before looking for `#(` so parameterized testbenches compile against the mutated wrapper.
