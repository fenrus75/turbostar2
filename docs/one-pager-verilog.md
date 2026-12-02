# Turbostar Verilog MCP Server (`turbostar-verilog mcp`)

**A native C++23 Model Context Protocol (MCP) server for agentic Verilog, SystemVerilog, and FPGA hardware engineering.**

Most EDA MCP servers are thin wrappers that shell out to Verilator or Yosys and hand raw logs back to the LLM. **`turbostar-verilog` is built from the ground up around the agentic inner loop**—running native C++23 post-tool analysis after every EDA invocation to turn gigabyte VCD waveforms, mangled netlists, formal proofs, and place-and-route timing graphs into compact, line-attributed, agent-ready engineering views.

---

## Why `turbostar-verilog`

- **VCD & Waveform Intelligence:** Native C++23 VCD engine with enum state decoding, qualifier-masked bus views, automatic `.previous.vcd` / `.lastpass.vcd` regression diffing, AXI/handshake protocol checking, and sub-100 ms streaming comparison across 50k+ cycles.
- **Timing & Power Closure:** Pre-PnR LUT depth cones, in-place port timing annotations (`// [timing: ...]`), multi-seed `nextpnr` correlation mapped back to exact RTL source lines, and dual-view **switching-activity power profiling** (RTL `coverage=true` + post-synthesis gate-level `gate_toggles=true` with `$mem_v2` BRAM preservation).
- **Verification Rigor:** SymbiYosys formal verification (`prove`, `bmc`, `cover`) with vacuity detection and **automated formal mutation testing** (`mode="mutate"` / `mode="gaps"`), FSM `.mermaid` extraction & sidecars, and parallel bottom-up Verilator testbench regressions.
- **Built-In SystemVerilog Playbook (`AGENTS.md`):** Ships with a battle-tested hardware engineering guide served live over MCP Resources (`system://verilog/AGENTS.md`) alongside clean BRAM and formal property templates (`bram_template.sv`, `formal_template.sv`), encoding real silicon lessons on control-set homogeneity, contract-vs-implementation proofs, and multi-seed median $F_{\max}$ sign-off.
- **Focused 21-Tool Surface:** Exposes 16 hardware/VCD tools plus 5 minimal read/task companions so it never clutters or conflicts with your host agent's native file, git, or shell tools. Auto-adapts parameter naming (`snake_case`, `camelCase`, `PascalCase`) from MCP `clientInfo`.

---

## Available Tools (16 Hardware/VCD + 5 Companions)

### Project Mapping, Lint & Toolchain Status
| Tool | What It Does |
|---|---|
| `verilog_project_settings` | Inspects host EDA toolchain status (Verilator, `verilator_coverage`, C++ build tools, Yosys, installed `nextpnr` targets, SymbiYosys `sby`, SMT solvers, optional tools, versions, paths, and install hints) and reads/updates `turbostar.json`. |
| `verilog_project_map` | Generates the full RTL module hierarchy tree, port/parameter overview, `.mermaid` FSM diagram index, testbench bindings, and formal proof status. |
| `verilog_compile` | Dual-engine hierarchy-scoped Verilator static lint (`lint_only=true` in ~0.13s) and Yosys synthesis + `nextpnr` check, separating correctness hazards from style notes. |
| `verilog_configure_testbench` | Scans and binds testbenches to RTL modules with test tiers (`quick`, `comprehensive`, `extreme`) and hierarchical defaults. |

### Simulation, Coverage, Power & Formal Verification
| Tool | What It Does |
|---|---|
| `verilog_simulate` | Parallel bottom-up Verilator regression with automatic `.previous.vcd` / `.lastpass.vcd` waveform diffing, RTL line/port/toggle coverage (`coverage=true`), and post-synthesis gate-level switching-activity power profiling (`gate_toggles=true`). |
| `verilog_formal` | Runs SymbiYosys (`prove`, `bmc`, `cover`) on `formal/*_props.sv` `bind` modules, flags vacuous proofs, exports counterexample VCDs, and runs Yosys formal mutation testing (`mode="mutate"` / `mode="gaps"`). |

### Timing & Physical Place-and-Route
| Tool | What It Does |
|---|---|
| `verilog_logic_depth` | Pre-PnR combinational LUT depth cones (`Reg -> Reg`, `In -> Reg`, `Reg -> Out`), carry chains, and cell area attributed to exact `file.sv:line` RTL statements. |
| `verilog_update_timing` | Writes compact, in-place `// [timing: ...]` port delay annotations directly into `.sv` module headers. |
| `verilog_pnr_timing` | Runs multi-seed `nextpnr` physical place-and-route (`ice40`, `ecp5`, `generic`), reports median $F_{\max}$ and slack, and correlates routed critical paths back to RTL source lines. |

### VCD Waveform Analysis
| Tool | What It Does |
|---|---|
| `vcd_file_info` | Inspects VCD hierarchy scopes, timescale, detected clocks, and flags zero-toggle inactive nets. |
| `vcd_wave` | Clock-aligned Markdown waveform tables with enum state names, qualifier masking, and idle-cycle collapsing. |
| `vcd_search` | Searches traces for multi-signal boolean expressions or edge conditions. |
| `vcd_compare` | Cycle-accurate streaming diff between two VCDs with first-divergence reporting and protocol violation context. |
| `vcd_signal_labels` | Maps raw bus/state values to human-readable enum names or instruction mnemonics. |
| `vcd_signal_qualifier` | Masks invalid bus cycles (e.g. `valid == 0`) so tables and diffs focus only on active transactions. |
| `vcd_signal_to_code` | Traces any VCD signal back to its RTL drivers and sinks. |

### Companion Tools & MCP Resources
- **Companion Tools (5):** `manage_task` (async bounded-wait job control with `wait_any`), `fs_read_lines`, `fs_batch_read`, `fs_list_dir`, `fs_grep_files`.
- **MCP Resources (`resources/list` & `resources/read`):** `system://verilog/AGENTS.md`, `system://verilog/bram_template.sv`, `system://verilog/formal_template.sv`, and live post-run reports (`coverage.md`, `toggles.md`, `gate_toggles.md`, `formal.md`, `formal_mutation.md`, `tasks/index.md`).

---

## Quick Start

### 1. Build & Install
Requires Linux with a C++23 compiler (GCC 13+ or Clang 16+), Meson, and Ninja:

```bash
meson setup build
meson install -C build
```

Install open-source EDA tools via your package manager or the [OSS CAD Suite](https://github.com/YosysHQ/oss-cad-suite-build):

```bash
# Example (Debian/Ubuntu)
sudo apt install verilator yosys nextpnr-ice40 fpga-icestorm g++ make

# Verify detected EDA toolchain, versions, and paths
turbostar-verilog tool-status
```

### 2. Connect to Your AI Coding Client

Run the built-in setup wizard to auto-detect and configure Claude Code, Claude Desktop, Gemini CLI, Antigravity, Cursor, or VS Code (merge-only, atomic writes, with `--dry-run` and `--uninstall` support):

```bash
# Interactive wizard (or non-interactive: --client claude-code / --client all)
turbostar-verilog setup
```

Or configure manually:

**Claude Code:**
```bash
claude mcp add turbostar-verilog -- turbostar-verilog mcp
```

**Claude Desktop / Cursor / Windsurf (`mcp.json`):**
```json
{
  "mcpServers": {
    "turbostar-verilog": {
      "command": "turbostar-verilog",
      "args": ["mcp"]
    }
  }
}
```

**Gemini CLI / Antigravity (`~/.gemini/config/mcp_config.json`):**
```json
{
  "mcpServers": {
    "turbostar-verilog": {
      "command": "/home/user/.local/bin/turbostar-verilog",
      "args": ["mcp"]
    }
  }
}
```

*(Install the SystemVerilog playbook into any repository with `turbostar-verilog config --init-agents-md`, or use `turbostar-verilog` directly as a standalone human CLI.)*

---

## Security & Runtime Model

- **Local-Only `stdio` Transport:** Zero network sockets, zero telemetry, zero cloud API keys, and zero networking/SQLite/YAML runtime dependencies.
- **Strict Workspace Sandboxing:** All file reads and EDA outputs are canonicalized and confined to `--project-dir`; regular-file checks block FIFOs, sockets, and device nodes.
- **Safe Subprocess Execution:** Tool arguments and CLI overrides are validated against shell metacharacters and path traversal before invoking Verilator, Yosys, SymbiYosys, or `nextpnr`.
- **Bounded-Wait Async Execution:** Long simulations, formal proofs, and multi-seed PnR runs automatically background cleanly without hanging the MCP transport.

---

## Links & License

- **FPGA & Verilog Deep Dive:** [https://www.turbostar.ai/fpga.html](https://www.turbostar.ai/fpga.html)
- **SystemVerilog Agent Playbook (`AGENTS.md`):** [https://www.turbostar.ai/systemverilog-agents.md](https://www.turbostar.ai/systemverilog-agents.md)
- **Standalone CLI Tutorial:** [https://www.turbostar.ai/turbostar-verilog.html](https://www.turbostar.ai/turbostar-verilog.html)
- **Source Code:** [https://github.com/fenrus75/turbostar2](https://github.com/fenrus75/turbostar2)
- **License:** GPLv3
