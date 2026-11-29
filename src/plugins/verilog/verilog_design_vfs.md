# `verilog_design_vfs`

## Goals & Constraints
- Provide a mirrored `system://verilog/design/<rel_dir>/<stem>.<kind>` VFS namespace matching the project's RTL directory structure (`src/`, `rtl/`, subdirectories) so per-module verification artifacts never clobber each other during single-module or parallel tool runs.
- Persisted sidecars (`.formal.md`, `.mutation.md`, `.coverage.md`) are stored under `<project_tmp>/verilog_design/` and coexist with the top-level summary files (`system://verilog/formal.md`, `formal_mutation.md`, `coverage.md`).
- Live FSM diagrams (`<stem>.mermaid`) are extracted directly from the `.sv` source on read (preserving original `typedef enum` state names and readable boolean guard expressions) so they never clutter git or go stale after RTL edits.
- All untrusted VFS subpaths must be validated against `..` traversal and absolute path escapes before resolving against `<project_root>` or `<project_tmp>/verilog_design/`.

## Lessons Learned
- Yosys `fsm_detect` skips state registers connected to module output ports and `fsm_extract` frequently rejects `read_slang` word-level mux trees; direct SV `typedef enum` + `case (state)` parsing is faster (<1 ms), works on modular FSMs, and preserves readable guard conditions instead of opaque KISS2 bitmasks.
