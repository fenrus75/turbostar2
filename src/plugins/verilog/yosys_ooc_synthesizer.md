# yosys_ooc_synthesizer

## Goals & Design Intent
- Accelerate Yosys FPGA synthesis (`synth_ecp5`, `synth_ice40`, `synth_gowin`, `synth_xilinx`) for large hierarchical SystemVerilog designs (e.g., multi-module CPUs) by synthesizing each direct child submodule **out-of-context (OOC)** in parallel across available CPU cores and caching the mapped RTLIL netlists by content hash.
- Handle arbitrary non-default `#(...)` parameter overrides, derived `localparam`s, and `generate` blocks cleanly by running a fast (~1–2s) front-end elaboration pass (`read_slang --keep-hierarchy` + `hierarchy -check -top <top>`) that resolves every specialization into a concrete RTLIL module before slicing and hashing.
- Provide actionable live progress via `on_progress`: when multiple submodules are running concurrently, show active names; when **only 1 submodule remains**, explicitly report `waiting on: <module>` so any `abc9` hang or bottleneck immediately identifies the culprit.
- Seamlessly fall back to single-pass synthesis (`used_ooc = false`) when `<top>` has fewer than 2 non-trivial child submodules (e.g., leaf modules), avoiding unnecessary orchestration overhead.

## Constraints & Invariants
- Every module name extracted from elaborated `meta.json` MUST be validated before embedding in any Yosys `-p` script (strict allowlist rejecting `;`, `!`, quotes, spaces, newlines, and `..`).
- Cache writes use atomic temp-file + rename (`<hash>.il.<pid>.<tid>.tmp` → `<hash>.il`) so concurrent builds never observe half-written RTLIL files.
- Cache keys include the full transitive RTLIL slice of the submodule, target architecture, validated `yosys_synth_args`, `no_abc9` flag, and Yosys binary version string.
- Submodule synthesis flattens its own internal descendants (`no_flatten = false` inside the child pass) and outputs `select -module <M>; write_rtlil -selected <out.il>`. The top-level link pass blackboxes OOC modules during top glue synthesis, deletes the blackboxes, reads back the mapped submodule `.il` files, and runs `flatten; opt_clean; write_json` so `nextpnr` and netlist analyzers receive a standard flat JSON netlist.

## Lessons Learned
- `read_slang` flattens the entire design by default unless `--keep-hierarchy` is passed; without it, `hierarchy -check -top <top>` only sees `top` and neither `-noflatten` nor OOC splitting has any submodules to isolate.
- In Yosys 0.71+, `synth_ecp5` (wrapper around `synth_lattice`) and other `synth_*` passes no longer accept `-noabc9`; both OOC submodule synthesis and top-level synthesis share `fpga_project_settings::build_yosys_fpga_synth_script` (and its `map_luts` split when `no_abc9=true`).
- Under `systemd-run -p PrivateTmp=true`, `/tmp/*` is isolated inside the sandbox; OOC working and cache directories must avoid `/tmp/` and fall back to `<project_root>/.turbostar_tmp` when `get_project_tmp_dir()` resides under `/tmp/` (such as in `test_watchdog` isolated-HOME unit tests).
- Yosys 0.71+ `write_rtlil` emits a `metadata / twines` table and names modules `module $pub@<id>  # \actual_name`. Hashing from `meta.json` (`mods_json[M].dump()` + transitive children) avoids volatile twine IDs so editing an unrelated sibling module never invalidates cached submodules, while Stage 1 reads `elab.il` directly so Yosys resolves all twine IDs natively.
- Concurrent OOC runs inside the same MCP process (e.g. `verilog_area_info` + `verilog_pnr_timing` on the same module) share `getpid()`; temp filenames MUST include `run_id` (`<hash>.il.<pid>.<run_id>.<mi>.tmp`) and an in-process single-flight registry (`ooc_inflight_registry`) coalesces identical cache keys so concurrent callers share synthesized submodule results without duplicating Yosys work or colliding on temp files.
