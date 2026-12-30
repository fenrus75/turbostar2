#pragma once

#include <string>
#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/verilog_design_vfs.h"

extern "C" {
void register_vcd_file_info(void);
void unregister_vcd_file_info(void);
void register_vcd_wave(void);
void unregister_vcd_wave(void);
void register_vcd_signal_labels(void);
void unregister_vcd_signal_labels(void);
void register_vcd_search(void);
void unregister_vcd_search(void);
void register_vcd_signal_qualifier(void);
void unregister_vcd_signal_qualifier(void);
void register_vcd_signal_to_code(void);
void unregister_vcd_signal_to_code(void);
void register_vcd_compare(void);
void unregister_vcd_compare(void);
void register_verilog_logic_depth(void);
void unregister_verilog_logic_depth(void);
void register_verilog_update_timing(void);
void unregister_verilog_update_timing(void);
void register_verilog_project_settings(void);
void unregister_verilog_project_settings(void);
void register_verilog_project_map(void);
void unregister_verilog_project_map(void);
void register_verilog_pnr_timing(void);
void unregister_verilog_pnr_timing(void);
void register_verilog_simulate(void);
void unregister_verilog_simulate(void);
void register_verilog_configure_testbench(void);
void unregister_verilog_configure_testbench(void);
void register_verilog_compile(void);
void unregister_verilog_compile(void);
void register_verilog_formal(void);
void unregister_verilog_formal(void);
void register_verilog_area_info(void);
void unregister_verilog_area_info(void);
}

namespace verilog
{

inline constexpr const char *kVerilogWorkflowGuide =
    R"(### Verilog & Hardware Design Tool Family (`verilog`)

Tools in this family assist in SystemVerilog/Verilog RTL development, FPGA synthesis & place-and-route, simulation & SymbiYosys formal verification, timing closure, and waveform analysis.

> **SystemVerilog Playbook (`AGENTS.md`)**: If this project does not already have a SystemVerilog `AGENTS.md`, read the built-in RTL, simulation, and formal verification guidelines first: `fs_read_lines(path="system://verilog/AGENTS.md")`.

#### 1. Standard Edit – Compile – Test – Commit Workflow
- **Get Started (`verilog_project_map`)**:
  Call `verilog_project_map()` first on an unfamiliar project to see the module instantiation tree, RTL/testbench subdirectories, and testbench coverage so you know which files to inspect with `fs_read_lines()` / `fs_batch_read()`.
- **Environment & Project Setup (`verilog_project_settings`, `verilog_configure_testbench`)**:
  Call `verilog_project_settings()` with no arguments to inspect host EDA toolchain status (Verilator, `verilator_coverage`, C++ compiler/`make`/`ccache`, Yosys, installed `nextpnr` targets, SymbiYosys `sby`, SMT solvers, optional tools, versions, paths, and install hints for anything missing) alongside current `turbostar.json` settings. In a brand-new or unconfigured workspace, call `verilog_project_settings(init=true, target="xc7"|"ecp5"|"ice40"|"generic")` to scaffold `AGENTS.md`, `turbostar.json`, `.gitignore`, and starter RTL/testbench files without clobbering existing sources. Call it with parameters to configure target FPGA hardware (`target`, `device`, `package`, `top_module`, `freq_mhz`, `sv_path`), and use `verilog_configure_testbench` to associate testbenches with RTL modules (`modules`, `level="quick"|"comprehensive"|"extreme"`, and optional per-module `hierarchical=true` default).
- **Compile & Health Check (`verilog_compile`)**:
  Run `verilog_compile(module="...", lint_only=true)` for a fast Verilator syntax/lint pass, or `verilog_compile(module="...")` for full Verilator + Yosys synthesis + `nextpnr` place-and-route. It scopes files to the module's hierarchy, separates correctness/synthesis warnings from style notes, flags inferred latches and combinational loops, and writes the full raw log to `system://verilog/synthesis.log` (and per-module `system://verilog/design/<dir>/<module>.synthesis.log`).
- **Simulate (`verilog_simulate`)**:
  Run associated testbenches in parallel via Verilator (`verilog_simulate(module="...")`; pass `coverage=true` for RTL line/port/cover coverage persisted to `system://verilog/coverage.md`). Give each testbench a unique `$dumpfile` path (e.g., `dump_<tb>.vcd` or `wave/dump_<tb>.vcd` per project convention) so parallel runs do not collide, and emit explicit `PASS` or `FAIL`/`$error` assertions so benches are graded `PASS` rather than `INFO (no assertions)`.
- **Formal Verification & Mutation Coverage (`verilog_formal`)**:
  Run SymbiYosys (`sby`) k-induction proofs, bounded model checking, and coverability checks on `formal/*_props.sv` `bind` property modules (`verilog_formal(module="alu8", mode="all")` or omit `module` to verify all bound modules; pass `parameters={"COUNTER_BITS": 4}` to override large counters). Reports per-module timing, flags vacuity risks when proofs pass with unreachable covers, writes full coverpoint details to `system://verilog/formal.md`, and saves counterexample traces to `wave/formal_<module>_<task>.vcd` for `vcd_wave(path="...", instance="<module>")` inspection.
- **Golden Verification Coverage Loop (Line Coverage → Mutation Gaps → Testbench → Formal)**:
  Combine `verilog_simulate(coverage=true)` (unexercised RTL lines/ports in `system://verilog/coverage.md`) with `verilog_formal(mode="mutate")` (per-module Formal%/Combined% overview) and `verilog_formal(module="<mod>", mode="gaps", max_findings=5)` (early-stopping actionable blind spots with RTL snippets; full report in `system://verilog/formal_mutation.md`). Always strengthen the **unit testbench first** to lift line coverage and Combined %, then tighten `formal/<mod>_props.sv` to lift Formal % — because once formal catches a mutant, Stage 3 simulation screening is skipped for it.

#### 2. Waveform Debugging Workflow (.vcd)
To debug simulation waveforms without blowing out your context window:
1. **Discover Hierarchy & Clocks (`vcd_file_info`)**:
   `vcd_file_info(path="dump_main.vcd", scope="tb_main.uut", max_signals=30)`
2. **Define Value Labels & Valid Qualifiers (`vcd_signal_labels`, `vcd_signal_qualifier`)**:
   Note: `typedef enum` FSM states in RTL are auto-discovered. For opcodes or raw buses, register project-wide labels (`vcd_labels.json`) and valid/enable strobes so invalid cycles mask as `-`:
   `vcd_signal_labels(path="dump_main.vcd", signal="*opcode", labels={"0x06": "LAI", "b01???01": "ALU_OP"})`
   `vcd_signal_qualifier(path="dump_main.vcd", signal="opcode_data", qualifier="opcode_data_valid")`
3. **Locate Cycles of Interest (`vcd_search`)**:
   `vcd_search(path="dump_main.vcd", conditions={"opcode_data": "LAI", "opcode_data_valid": "1"})`
4. **Sample Synchronous Waveforms (`vcd_wave`)**:
   `vcd_wave(path="dump_main.vcd", signals=["rst", "current_ip", "opcode_data", "b:flags"], start_tick=4, end_tick=15)`
5. **Compare Against Golden / Previous Run (`vcd_compare`)**:
   `verilog_simulate` automatically snapshots `<stem>.previous.vcd` and `<stem>.lastpass.vcd` and reports divergence. Use `vcd_compare` for detailed cycle-accurate diffing:
   `vcd_compare(path_a="dump_main.lastpass.vcd", path_b="dump_main.vcd", scope="tb_main.uut")`
6. **Trace Signal to RTL (`vcd_signal_to_code`)**:
   `vcd_signal_to_code(signal="tb_main.uut.cpu8008.A_val")`

#### 3. Dual-View Timing Optimization Strategy
Timing closure works best when combining the structural view with the post-routing physical view:
- **Structural Logic Depth (`verilog_logic_depth`, `verilog_update_timing`)**:
  Measures LUT levels between flip-flops (`In->Reg`, `Reg->Reg`, `Reg->Out`, `In->Out`) to reveal the underlying architectural cause of long combinational chains (`verilog_logic_depth(module="alu", top_k=3)`).
- **Physical Place-and-Route Timing (`verilog_pnr_timing`)**:
  Runs multi-seed `nextpnr` to report post-routing $F_{\max}$, critical paths decomposed into logic vs. routing wire delay, and net fan-out (`verilog_pnr_timing(top_k=3)`).
- **Deep FPGA Area Breakdown (`verilog_area_info`)**:
  Runs post-flatten per-instance area attribution (LUTs, FFs, Carry, Mux, BRAM, DSP, % of target FPGA, automatic Δ vs. previous run, LUT/FF ratio, control-set diversity), per-line RTL LUT hotspots with inline snippets, and pre-ABC area smells (giant `$pmux` crossbars, missed RAM inference hints). Full report is persisted to `system://verilog/area.md` and `system://verilog/design/<dir>/<module>.area.md`.

#### 4. Async Background Execution, Progress & Virtual Filesystem (`manage_task`, `system://`, `tmp://`)
- **Bounded-Wait Auto-Backgrounding (`wait_sec`)**:
  Long-running EDA tools (`verilog_simulate`, `verilog_formal`, `verilog_compile`, `verilog_pnr_timing`, `verilog_update_timing`) run asynchronously and auto-background if they exceed `wait_sec` (default 30s in native TUI / 90s over MCP; pass `wait_sec=0` to launch immediately and fan out multiple jobs such as compile + sim + formal in parallel).
- **Tracking, Waiting & Cancelling (`manage_task`)**:
  Use `manage_task()` (list active/recent tasks with live progress), `manage_task(action="wait_any")` (return as soon as any running task completes — ideal after parallel `wait_sec=0` launches), `manage_task(task_id="...", wait_sec=90)` (wait for a specific task), or `manage_task(action="cancel", task_id="...")` to stop a running job early.
- **Safe Line-Anchored RTL Edits (`fs_replace_lines`)**:
  Prefer `fs_replace_lines` for surgical `.sv`/`.v` edits: it targets exact line numbers (with ±3 line fuzzy verification), checks SystemVerilog block balance (`begin`/`end`, `case`/`endcase`, `module`/`endmodule`, `{`/`}`) with optional `strict=true` auto-revert, supports atomic bottom-up multi-edit batches, and tracks cumulative line-number drift.
- **Virtual Filesystem Reports & Templates (`system://`)**:
  Full logs, formal/coverage/toggle reports, task outputs, and SystemVerilog templates live under `system://` (e.g. `system://tasks/index.md`, `system://tasks/<id>.md`, `system://verilog/AGENTS.md`, `system://verilog/pragmas.md`, `system://verilog/synthesis.log`, `system://verilog/area.md`, `system://verilog/formal.md`, `system://verilog/formal_mutation.md`, `system://verilog/coverage.md`, `system://verilog/toggles.md`, `system://verilog/gate_toggles.md`, `system://verilog/design/<dir>/<module>.{formal.md,mutation.md,coverage.md,toggles.md,gate_toggles.md,synthesis.log,area.md,mermaid.template}` for non-clobbering per-module reports and best-effort FSM `.mermaid.template` retrofit starters, `system://verilog/bram_template.sv`, `system://verilog/formal_template_props.sv`, `system://verilog/formal_comb_template_props.sv`) — read them with `fs_read_lines` / `fs_batch_read`, search them with `fs_grep_files`, or browse them with `fs_list_dir`.
)";

inline std::string get_verilog_mcp_instructions()
{
	return std::string(kVerilogWorkflowGuide);
}

inline void register_all_verilog_tools()
{
	register_vcd_file_info();
	register_vcd_wave();
	register_vcd_signal_labels();
	register_vcd_search();
	register_vcd_signal_qualifier();
	register_vcd_compare();
	register_verilog_logic_depth();
	register_verilog_update_timing();
	register_verilog_project_settings();
	register_verilog_project_map();
	register_verilog_pnr_timing();
	register_verilog_simulate();
	register_verilog_configure_testbench();
	register_verilog_compile();
	register_verilog_formal();
	register_verilog_area_info();
	verilog_design_vfs::register_vfs_subtree();

	if (!fs_utils::find_executable("yosys").empty()) {
		register_vcd_signal_to_code();
	}

	agentlib::tool_registry::get_instance().register_tool_family(
	    "verilog",
	    "Activate when working with Verilog/SystemVerilog chip and FPGA designs, RTL simulation, formal verification (SymbiYosys), timing closure, and VCD waveforms",
	    kVerilogWorkflowGuide);
}

} // namespace verilog
