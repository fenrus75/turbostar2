# Turbostar MCP Server (`turbostar-verilog` & `turbostar-mcp`)

**Native C++23 Model Context Protocol (MCP) servers for agentic Verilog/SystemVerilog FPGA hardware design and C/C++ systems engineering.**

Most EDA and developer MCP servers are thin wrappers that shell out to CLI tools and dump raw logs back into the LLM's context window. **Turbostar is built from the ground up around the agentic inner loop**—running native C++23 post-tool analysis after every EDA or compiler invocation to transform gigabyte VCD waveforms, mangled netlists, formal proofs, place-and-route timing graphs, and compiler diagnostics into compact, line-attributed, agent-ready engineering views.

---

## Two Focused Entry Points

| Server Command | Scope | Tools | Best For |
|---|---|---|---|
| `turbostar-verilog mcp` | **Verilog, SystemVerilog & FPGA** | 16 hardware/VCD tools + 5 minimal read/task companions | External AI CLIs (Claude Code, Gemini CLI, Cursor, Antigravity) working on RTL & FPGA repositories without cluttering native file/git tools |
| `turbostar-mcp` | **Full Systems + Hardware Suite** | 60+ tools (LSP X-ray codemaps, Semcode Linux kernel indexing, GDB crashdump analysis, CPU `perf` profiling, ELF/hex inspection, plus all Verilog/FPGA tools) | Deep C/C++, embedded, Linux kernel, and hardware/software co-design |

Both servers speak local **`stdio` JSON-RPC 2.0**, auto-detect client parameter conventions (`snake_case`, `camelCase`, or `PascalCase` from MCP `clientInfo`), and also double as standalone human/script CLIs (`turbostar-verilog`) and a classic Turbo Pascal–inspired terminal IDE (`turbostar`).

---

## Why Turbostar for Agentic Hardware Engineering

- **VCD & Waveform Intelligence:** Native C++23 VCD engine with enum state decoding, qualifier-masked bus views, automatic `.previous.vcd` / `.lastpass.vcd` regression diffing, AXI/handshake protocol checking, and sub-100 ms streaming comparison across 50k+ cycles.
- **Timing & Power Closure:** Pre-PnR LUT depth cones, in-place port timing annotations (`// [timing: ...]`), multi-seed `nextpnr` correlation mapped back to exact RTL source lines, and dual-view **switching-activity power profiling** (RTL `coverage=true` + post-synthesis gate-level `gate_toggles=true` with `$mem_v2` BRAM preservation).
- **Verification Rigor:** SymbiYosys formal verification (`prove`, `bmc`, `cover`) with vacuity detection and **automated formal mutation testing** (`mode="mutate"` / `mode="gaps"`), FSM `.mermaid` extraction & sidecars, and parallel bottom-up Verilator testbench regressions.
- **Built-In SystemVerilog Playbook (`AGENTS.md`):** Ships with a battle-tested hardware engineering guide served live over MCP Resources (`system://verilog/AGENTS.md`) alongside clean BRAM and formal property templates (`bram_template.sv`, `formal_template.sv`), encoding real silicon lessons on control-set homogeneity, contract-vs-implementation proofs, and multi-seed median $F_{\max}$ sign-off.

---

## Available Tools (`turbostar-verilog mcp`)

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

**Claude Code:**
```bash
claude mcp add turbostar-verilog -- turbostar-verilog mcp --project-dir /path/to/rtl-project
```

**Claude Desktop / Cursor / Windsurf (`mcp.json`):**
```json
{
  "mcpServers": {
    "turbostar-verilog": {
      "command": "turbostar-verilog",
      "args": ["mcp", "--project-dir", "/path/to/rtl-project"]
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
      "args": ["mcp", "--project-dir", "/path/to/rtl-project"]
    }
  }
}
```

*(Optionally install the SystemVerilog playbook into your repository with `turbostar-verilog config --init-agents-md`.)*

---

## Security & Runtime Model

- **Local-Only `stdio` Transport:** Zero network sockets, zero telemetry, and zero cloud API keys required.
- **Strict Workspace Sandboxing:** All file reads and EDA outputs are canonicalized and confined to the configured `--project-dir` root; regular-file checks block FIFOs, sockets, and device nodes.
- **Safe Subprocess Execution:** All tool arguments and CLI overrides are validated against shell metacharacters and path traversal before invoking Verilator, Yosys, SymbiYosys, or `nextpnr`.
- **Bounded-Wait Async Execution:** Long simulations, formal proofs, and multi-seed PnR runs automatically background cleanly without hanging the MCP transport.

---

## Links & License

- **Website:** [https://www.turbostar.ai/](https://www.turbostar.ai/)
- **FPGA & Verilog Deep Dive:** [https://www.turbostar.ai/fpga.html](https://www.turbostar.ai/fpga.html)
- **SystemVerilog Agent Playbook (`AGENTS.md`):** [https://www.turbostar.ai/systemverilog-agents.md](https://www.turbostar.ai/systemverilog-agents.md)
- **Standalone CLI Tutorial:** [https://www.turbostar.ai/turbostar-verilog.html](https://www.turbostar.ai/turbostar-verilog.html)
- **Source Code:** [https://github.com/fenrus75/turbostar2](https://github.com/fenrus75/turbostar2)
- **License:** GPLv3
