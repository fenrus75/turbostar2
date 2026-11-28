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
