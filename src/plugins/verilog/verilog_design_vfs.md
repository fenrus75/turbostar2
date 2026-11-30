# `verilog_design_vfs`

## Goals & Constraints
- Provide a mirrored `system://verilog/design/<rel_dir>/<stem>.<kind>` VFS namespace matching the project's RTL directory structure (`src/`, `rtl/`, subdirectories) so per-module verification artifacts never clobber each other during single-module or parallel tool runs.
- Persisted sidecars (`.formal.md`, `.mutation.md`, `.coverage.md`, `.synthesis.log`) are stored under `<project_tmp>/verilog_design/` and coexist with the top-level summary files (`system://verilog/formal.md`, `formal_mutation.md`, `coverage.md`, `synthesis.log`).
- Best-effort FSM starter templates (`<stem>.mermaid.template`) are extracted directly from `.sv` sources on read (preserving `typedef enum` state names and readable boolean guards) as a starting point for retrofitting sibling `<dir>/<module>.mermaid` specification files — not as an authoritative diagram.
- All untrusted VFS subpaths must be validated against `..` traversal and absolute path escapes before resolving against `<project_root>` or `<project_tmp>/verilog_design/`.

## Lessons Learned
- Yosys `fsm_detect` skips state registers connected to module output ports and `fsm_extract` frequently rejects `read_slang` word-level mux trees; direct SV `typedef enum` + `case (state)` parsing is faster (<1 ms), works on modular FSMs, and preserves readable guard conditions instead of opaque KISS2 bitmasks.
- Static SV FSM extraction can never cover every RTL idiom reliably enough to be treated as ground truth. Framing the VFS output as `.mermaid.template` (a retrofit starting point) while having agents author `<dir>/<module>.mermaid` *before* writing RTL makes the diagram the specification rather than an error-prone reverse-engineering artifact.
