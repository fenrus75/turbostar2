# Turbostar Systems MCP Server (`turbomcp`)

**A native C++23 Model Context Protocol (MCP) server bringing 60+ specialized systems programming, debugging, profiling, and semantic navigation tools into your existing AI coding CLI.**

Built on the premise that **an N-1 model with purpose-built native tools outperforms a frontier model with raw bash**, `turbomcp` turns Claude Code, Gemini CLI, Cursor, Windsurf, or Antigravity into a first-class C, C++, Python, and Linux kernel engineering environment—with deterministic LSP X-ray codemaps, sub-10 ms Semcode kernel indexing, automated GDB coredump analysis, cycle-accurate CPU `perf` profiling, and structured binary inspection.

---

## Why `turbomcp` for Systems Programming

- **LSP X-Ray & Instant Codemaps:** `fs_read_lines`, `fs_read_symbol`, and `fs_grep_files` automatically surface enclosing symbol outlines, called dependencies, and companion header/source type definitions—so agents stop burning context tokens on blind greps and truncated reads.
- **Linux Kernel-Scale Semcode Indexing:** On monolithic repositories that overwhelm standard language servers, `turbomcp` queries pre-indexed Semcode SQLite B-trees for instant call-graph and definition lookup in under 10 ms.
- **Automated Crash & GDB Debugging:** `crashdump_get_info` parses core dumps, extracts symbolicated GDB backtraces, and highlights faulting instructions automatically; interactive live GDB sessions let agents set breakpoints, inspect state, and step through native binaries.
- **Cycle-Accurate CPU Performance Profiling:** Run `perf`-backed profiling summaries and source-attributed instruction/function hotspot reports directly inside the agent loop.
- **Binary, ELF & Container Inspection:** Inspect ELF sections/symbols, structured file headers (`hexinspect`), and arbitrary byte offsets (`hexdump`) without ad-hoc shell pipelines.
- **Extensible Tool Families:** Optionally activate specialized plugin families on demand—including the full 16-tool **Verilog / SystemVerilog & FPGA** suite (`activate_tool_family("verilog")`) and security scanners.

---

## Core Tool Categories (60+ Tools)

| Category | Representative Tools | What They Give Your Agent |
|---|---|---|
| **Semantic Navigation & X-Ray** | `fs_file_codemap`, `fs_read_symbol`, `fs_read_lines`, `fs_batch_read`, `fs_grep_files`, `fs_list_dir` | Syntax-aware symbol reading, auto-appended codemaps, companion definition resolution, and Semcode B-tree lookups. |
| **Safe Editing & Build Triage** | `fs_replace_content`, `fs_replace_lines`, `fs_write_file`, `fs_compile_file`, `fs_run_tests` | Context-checked edits, minimized compiler diagnostic logs, and structured test execution. |
| **Crash & Live GDB Debugging** | `crashdump_get_info`, `run_executable(debugger=true)`, `agent_write_to_run`, `agent_terminate_run` | Symbolicated coredump backtraces plus interactive multi-step live GDB debugging. |
| **CPU Performance Profiling** | `perf_profile_summary`, `perf_profile_detail` | Cycle-accurate hotspot attribution down to source lines and assembly instructions. |
| **Binary & ELF Analysis** | `elf_list_symbols`, `elf_list_sections`, `hexdump`, `hexinspect` | Native ELF symbol/section tables and structured binary format inspection. |
| **Git, Async Tasks & Plugins** | `git_status`, `git_diff`, `git_log`, `manage_task`, `activate_tool_family` | Bounded-wait background task control (`wait_any`), version control, and on-demand plugin families (including Verilog/FPGA). |

---

## Quick Start

### 1. Build & Install
Requires Linux with a C++23 compiler (GCC 13+ or Clang 16+), Meson, and Ninja:

```bash
# Install dependencies (Debian/Ubuntu)
sudo apt install g++ meson ninja-build libncursesw5-dev libpcre2-dev \
  nlohmann-json3-dev libcurl4-openssl-dev libsqlite3-dev

# Optional systems helpers: clangd, pylsp, semcode, gdb, perf
meson setup build
meson install -C build
```

### 2. Connect to Your AI Coding Client

Run the built-in setup wizard to auto-detect and configure Claude Code, Claude Desktop, Gemini CLI, Antigravity, Cursor, or VS Code (merge-only, atomic writes, with `--dry-run`, `--scope project`, and `--uninstall` support):

```bash
# Interactive wizard (or non-interactive: --client claude-code / --client all)
turbomcp setup
```

Or configure manually:

**Claude Code:**
```bash
claude mcp add turbostar -- turbomcp --project-dir /path/to/your/project
```

**Claude Desktop / Cursor (`mcp.json`):**
```json
{
  "mcpServers": {
    "turbostar": {
      "command": "turbomcp",
      "args": ["--project-dir", "/path/to/your/project"]
    }
  }
}
```

**Gemini CLI / Antigravity (`~/.gemini/config/mcp_config.json`):**
```json
{
  "mcpServers": {
    "turbostar": {
      "command": "/home/user/.local/bin/turbomcp",
      "args": ["--project-dir", "/path/to/your/project"]
    }
  }
}
```

*(You can also launch the server explicitly via `turbostar --mcp`, or run `turbostar` as a full Turbo Pascal–inspired TUI IDE with built-in multi-agent workflows.)*

---

## Security & Runtime Model

- **Local-Only `stdio` Transport:** Clean JSON-RPC 2.0 over stdin/stdout (stdout logging automatically silenced in MCP mode); zero telemetry and no mandatory external cloud service.
- **Workspace Sandboxing:** All file paths are canonicalized and validated against `--project-dir`; regular-file guards block FIFOs, sockets, and device nodes.
- **Shell & SQL Safety:** Subprocess arguments are validated and escaped; read-only tool purity and bounded-wait async execution prevent runaway commands from hanging the MCP client.

---

## Links & License

- **Website:** [https://www.turbostar.ai/](https://www.turbostar.ai/)
- **MCP Server Guide:** [https://www.turbostar.ai/mcp.html](https://www.turbostar.ai/mcp.html)
- **Full Tools Reference:** [https://github.com/fenrus75/turbostar2/blob/main/docs/tools.md](https://github.com/fenrus75/turbostar2/blob/main/docs/tools.md)
- **Verilog/FPGA MCP Server:** [https://www.turbostar.ai/fpga.html](https://www.turbostar.ai/fpga.html)
- **Source Code:** [https://github.com/fenrus75/turbostar2](https://github.com/fenrus75/turbostar2)
- **License:** GPLv3
