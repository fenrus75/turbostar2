# Open-Source ASIC & Shuttle Tapeout Backend Design (Proposal)

> **Status**: Brainstorming / Design Proposal (not yet implemented)
> **Goal**: Extend TurboStar's SystemVerilog/FPGA agent workflow (`src/plugins/verilog/`, `turbostar-verilog`) to evaluate, optimize, and harden RTL designs for open-source ASIC PDKs and MPW shuttles — from fast area/frequency exploration all the way to **Tiny Tapeout** and **wafer.space** / **Caravel** GDSII tapeout.

---

## 1. Motivation & Target Use Cases

TurboStar already provides a tight edit → verify → measure loop for FPGA targets (`ice40`, `ecp5`, `xc7`, `gowin`) using Verilator, SymbiYosys, parallel Out-of-Context (OOC) Yosys synthesis, `verilog_area_info` (with `git_ref` deltas), and `nextpnr`.

Extending this workflow to open-source ASIC PDKs enables two high-value workflows:
1. **Architecture & PPA Exploration**: Rapidly estimate real silicon area (`µm²` / `mm²` / kGE) and frequency (`MHz`) for complex RTL designs (e.g., porting a 30 MHz ECP5 out-of-order x86 core to 130 nm / 180 nm standard cells) without manually writing Tcl scripts.
2. **Agent-Driven RTL → GDSII Closure**: Make the path to **Tiny Tapeout** (small blocks / in-order cores, ~$150–$500, minutes-scale PnR) and **wafer.space / MPW** (multi-mm² dies capable of fitting a full OoO CPU with hard SRAM macros) natural, incremental, and diagnosable for coding agents.

### Target Open PDKs & Shuttle Die Budgets

| Target ID | PDK / Standard Cell Library | Typical Shuttle(s) | Typical Die / Tile Budget |
| :--- | :--- | :--- | :--- |
| `sky130` | SkyWater 130 nm (`sky130_fd_sc_hd`) | Tiny Tapeout, Caravel / ChipFoundry MPW | TT tile ~0.016 mm²; Caravel user area ~10 mm² |
| `gf180mcu` | GlobalFoundries 180 nm (`gf180mcu_fd_sc_mcu7t5v0` / `9t5v0`) | Tiny Tapeout, **wafer.space** | TT tile ~0.016 mm²; wafer.space slot 3.88 × 5.07 mm (~19.7 mm²) |
| `ihp_sg13g2` | IHP 130 nm SiGe BiCMOS (`sg13g2_stdcell`) | Tiny Tapeout, IHP Open MPW | TT tile ~0.016 mm²; MPW ~4–10 mm² |

### Key FPGA → ASIC Differences to Account For
- **No Auto-Inferred BRAMs**: Behavioral arrays (`logic [7:0] mem [0:1023]`) synthesize into massive flip-flop/latch arrays on ASIC unless replaced with hard SRAM macros (foundry/PDK macros or OpenRAM-generated macros) or DFFRAM.
- **Hold Time, CTS, & Multi-Corner PVT**: Unlike FPGAs, ASIC PnR must synthesize a clock tree (CTS), fix hold violations, honor max-slew/max-capacitance limits, and close timing across slow/typical/fast (SS/TT/FF) corners.
- **No `initial` FF State**: ASIC flip-flops power up to unknown states; control logic must be explicitly reset.
- **Physical Signoff Gates**: Tapeout requires clean DRC (Magic/KLayout), LVS (Netgen), and antenna checks — not just timing closure.

---

## 2. Phased Implementation Architecture

To keep complexity and maintenance bounded, ASIC support is split into five layers (Phase 0–4). TurboStar owns the **discovery, fast agent feedback loop, caching, progress streaming, and RTL source attribution**, while delegating PDK-specific physical implementation and signoff rules to **LibreLane** (OpenLane 2's community successor).

---

### Phase 0: Open-ASIC Tool & PDK Detection (`verilog_project_settings` / `turbostar-verilog config`) *(Implemented)*

- Probes `sta` / `opensta` (with `-version`), plus optional `openroad`, `librelane` / `openlane`, `magic`, and `netgen` in `fpga_project_settings::detect_system_tools()`.
- Discovers installed open-source PDKs (`sky130*`, `gf180mcu*`, `ihp-sg13g2`) via `fpga_project_settings::detect_installed_pdks()`, scanning `$PDK_ROOT`, `$CIEL_HOME`, `$VOLARE_HOME`, `$OPEN_PDKS_ROOT`, `~/.ciel`, `~/.volare`, and `/usr/share/pdk` (following symlinks such as `~/.ciel/gf180mcuD`), and inspects `libs.ref/` for standard-cell and hard SRAM macro availability.
- Reports OpenSTA, physical tools, and installed PDKs (grouped by root directory with `(stdcells, SRAM)` tags) in `verilog_project_settings` / `turbostar-verilog config`.

---

### Phase 1: Native ASIC Front-End — Liberty Synthesis, Area (µm²), & Pre-PnR OpenSTA *(Implemented)*

*Low complexity, high ROI, zero Docker required (needs only `yosys`, `sta` / OpenSTA, and a PDK `.lib` file).*

#### 1.1 Configuration (`fpga_project_settings` / `turbostar.json`)
- Accept ASIC targets (`sky130`, `gf180mcu`, `ihp_sg13g2`) in `fpga.target` (or a sibling `asic` block).
- Auto-discover installed PDK roots (`$PDK_ROOT`, `~/.ciel`, `~/.volare`, OSS CAD Suite) and resolve the default typical-corner `.lib` file, with optional explicit overrides:
  - `liberty_file`: path to standard-cell `.lib`
  - `macro_libs`: list of additional `.lib` files for hard SRAM / IP macros
  - `die_preset`: e.g. `"tt_1x1"`, `"tt_2x2"`, `"wafer_space_gf180"`, `"caravel_sky130"` (or explicit `die_budget_mm2`)
- Probe and report `sta` (OpenSTA), `librelane`, `openram`, and detected PDKs in `verilog_project_settings` / `turbostar-verilog config`.

#### 1.2 Yosys Standard-Cell Mapping + OOC Integration
- Extend `fpga_project_settings::build_yosys_fpga_synth_script()` and `yosys_ooc_synthesizer` for ASIC targets:
  - `read_liberty -lib <stdcell.lib>` (+ any `macro_libs` as blackboxes)
  - `synth -top <mod>` → `dfflibmap -liberty <stdcell.lib>` → `abc -liberty <stdcell.lib> -D <period_ps>` → `opt_clean`
  - Reuses TurboStar's existing parallel content-addressed **OOC hierarchical synthesizer**, so large 20-submodule cores map to standard cells in ~30–60s rather than hours.

#### 1.3 ASIC Area Reporting (`verilog_area_info`)
- Parse Yosys `stat -liberty` / mapped JSON cell types + Liberty cell areas (`area` attribute from `.lib`) to report:
  - **Total & per-instance silicon area**: `µm²` / `mm²`, **kGE** (NAND2 gate equivalents), standard-cell count, and **Comb vs. FF area %**.
  - **Die / Shuttle Utilization %**: e.g., `% of wafer.space GF180 (19.7 mm²)` or `~N.N Tiny Tapeout tiles @ 60% density`.
  - **Automatic Deltas**: Works seamlessly with `git_ref="HEAD"` (`Δ µm²` / `Δ kGE` / `Δ FFs`) and rolling previous-run snapshots.
  - **ASIC Memory Explosion Detector**: Upgrade the existing "Missed RAM" smell detector to flag any behavioral array ≥ 256 bits that turned into standard-cell FFs/latches on an ASIC target, estimating the FF area penalty vs. an SRAM macro.

#### 1.4 Fast Pre-PnR Static Timing Analysis (`OpenSTA`)
- Feed the mapped gate-level Verilog/JSON + `.lib` (+ macro `.lib`s) + an auto-generated `.sdc` clock constraint (`create_clock -period <ns> [get_ports <clk>]`) into `sta` (OpenSTA).
- Parse worst setup paths (`report_checks -path_delay max -fields {slew cap input_pins nets fanout}`) and correlate gate cell names back to RTL `file:line` snippets (reusing `nextpnr_timing_analyzer`'s netlist-to-RTL attribution).
- Surfaces estimated **pre-PnR Fmax (MHz)**, worst setup slack (ps), and top RTL bottlenecks in seconds — enabling fast pipeline iteration before launching physical PnR.

---

### Phase 2: Physical PnR & Signoff Backend via LibreLane

*Medium-high complexity; delegates OpenROAD / Magic / Netgen / KLayout orchestration to LibreLane instead of re-implementing PDK Tcl flows in C++.*

#### 2.1 `verilog_pnr_timing` ASIC Mode
- When `target` is an ASIC PDK, `verilog_pnr_timing` invokes `librelane` (supporting native Nix installs or Docker/Podman containers via `command_runner` with clean cgroup cancellation).
- Uses the project's `config.json` (or auto-generates one from `turbostar.json` for out-of-context submodule hardening).
- Streams live LibreLane stage progress into `manage_task` (`Synthesis → Floorplan → Global Placement → CTS → Detailed Placement → Global/Detailed Routing → OpenRCX → Multi-Corner STA → Magic DRC → Netgen LVS`).

#### 2.2 Structured Metrics & Signoff Triage
- Parses LibreLane's `final/metrics.json` and signoff OpenSTA reports into a compact, agent-friendly Markdown summary (full logs saved to `system://verilog/pnr.log`):
  - **Multi-Corner Timing**: Worst-corner setup WNS/TNS, hold WNS/TNS, and effective **signoff Fmax (MHz)** (plus Δ vs. previous run).
  - **Physical Metrics**: Core/die area (`mm²`), utilization %, wirelength, congestion / overflow, buffer/inverter overhead.
  - **Signoff Gates**: Magic DRC count, KLayout DRC count, Netgen LVS status, antenna violations, max-slew/max-cap violations — with concise root-cause pointers when non-zero.
  - **RTL Critical Paths**: Maps signoff failing paths back to RTL `file:line` snippets.

#### 2.3 Hierarchical Macro Hardening
- Supports running `verilog_pnr_timing(module="<submod>")` out-of-context on large subsystems (e.g., `inst_decode_2w`, `lsq_8`, `mem_subsystem`) to verify physical routability/Fmax per block or emit hardened macros (`.gds`/`.lef`/`.lib`) for top-level macro integration.

---

### Phase 3: SRAM Macro Catalog & OpenRAM Generator Tool (`verilog_generate_sram`)

Because hard memories are the #1 bottleneck when moving real CPU designs from FPGA BRAMs to open ASICs, TurboStar should provide first-class SRAM generation and wrapper tooling via a dedicated tool call (e.g., `verilog_generate_sram` + `turbostar-verilog sram`).

#### 3.1 Two-Tier Memory Strategy
1. **Tier A — Pre-Built Foundry / PDK SRAM Macros (Preferred when available)**:
   - Silicon-proven, zero characterization wait, and guaranteed DRC/LVS-clean on shuttle runs:
     - **GF180MCU**: `gf180mcu_fd_ip_sram__sram64x8m8wm1`, `128x8`, `256x8`, `512x8`
     - **SKY130**: pre-built OpenRAM macros (`sky130_sram_1kbyte_1rw1r_8x1024_8`, `2kbyte_1rw1r_32x512_8`, etc.)
     - **IHP SG13G2**: `RM_IHPSG13_1P_64x64_c2_bm_bist`, `256x64`, `512x64`, `1024x64`, `2048x64`
   - Tool can automatically **bank/compose** pre-built macros to match an agent's requested `(word_size, num_words, byte_write_enable)` geometry and generate a clean wrapper!
2. **Tier B — On-Demand OpenRAM Compilation (`verilog_generate_sram(generator="openram", ...)`)**:
   - Invokes **OpenRAM** (`openram.py`) asynchronously via `background_task_manager` (`wait_sec`, `manage_task` progress) when a custom geometry or port configuration is needed on `sky130` or `gf180mcu`.
   - **Parameters**:
     - `pdk`: `"sky130"` | `"gf180mcu"` | `"ihp_sg13g2"`
     - `word_size`: data width in bits (e.g. `32`, `64`)
     - `num_words`: depth in words (e.g. `256`, `512`, `1024`)
     - `rw_ports` / `r_ports`: e.g. `1RW` or `1RW1R` (simple dual-port)
     - `write_size`: optional byte-mask granularity (e.g. `8`)
     - `module_name`: desired wrapper module name (e.g. `dcache_data_sram`)
     - `mode`: `"preview"` (fast analytical `.lib` + `.lef` + behavioral `.v` for Phase 1 area/STA exploration) vs. `"full"` (full GDSII + Spice/analytical characterization for LibreLane PnR)
     - `output_dir`: target directory (default e.g. `macros/<module_name>/`)
   - **Caching**: Content-addressed cache keyed by `(pdk, generator, word_size, num_words, rw_ports, r_ports, write_size, mode)` so repeated runs reuse previously compiled macros instantly.
   - **Outputs**:
     - Generated `.v` (behavioral simulation + synthesis blackbox), `.lib`, `.lef`, `.gds`
     - **Portable Dual-Target SystemVerilog Wrapper** (`ifdef ASIC_PDK` instantiating the hard SRAM macro(s), `else` inferring standard synchronous FPGA BRAM for Verilator / ECP5 / iCE40 / XC7) so the exact same RTL project stays 100% buildable on both FPGA and ASIC!
     - Auto-registers the macro `.lib`/`.lef`/`.gds` paths in `turbostar.json` (and prints the `EXTRA_LIBS` / `MACROS` snippet for LibreLane `config.json`).
   - **Multi-Port Register File Note (DFFRAM)**: When an agent requests >2 ports (e.g., a 4R2W OoO physical register file) or tiny memories (<256 words) where 1RW/1RW1R SRAM macros don't match, the tool can warn and suggest either **DFFRAM** (standard-cell structured register-file compiler) or banked/LVT SRAM duplication.

#### 3.2 Zero-Friction Auto-Generation from Elaborated `$mem_v2` Memories
Because Phase 1's Yosys ASIC flow already elaborates every behavioral array into `$mem_v2` cells (with exact `ABITS`, `WIDTH`, port counts/types `1RW`/`1R1W`/`TDP`, and byte-write enables) before `memory_libmap`, TurboStar knows the exact RAM geometries present in the design automatically:
- **Automatic Missing-Macro Resolution**: When OpenRAM (or a foundry SRAM compiler) is installed on the machine, TurboStar can inspect the elaborated `$mem_v2` geometries, check the PDK's pre-built Tier A catalog first, and **automatically invoke OpenRAM** for any missing geometry — caching the resulting `.lib`/`.lef`/`.gds`/`.v` by `(pdk, depth, width, ports, write_size)`.
- **Seamless `memory_libmap` + OpenSTA Integration**: Instead of requiring the designer/agent to manually write SRAM wrappers or rely on generic `512×8` area estimates, TurboStar dynamically generates a `memory_libmap` rule for the exact cached OpenRAM macros and passes their real `.lib` files to both `verilog_area_info` (exact macro area) and `OpenSTA` / `LibreLane` (real SRAM setup/hold/clk-to-Q timing paths instead of blackboxed endpoints).
- **Graceful Fallback**: When OpenRAM is not installed, TurboStar continues using the built-in `512×8` `memory_libmap` macro tiling & PDK density estimator (Phase 1), and can report which exact memory geometries could be compiled once OpenRAM is available.

---

### Phase 4: Agent Playbooks & Shuttle Starter Templates

- **`system://verilog/asic.md`** (VFS reference doc + MCP resource, alongside `system://verilog/AGENTS.md` and `system://verilog/pragmas.md`):
  - Concise ASIC RTL checklist for agents: explicit resets (no `initial` reg values), SRAM wrapper conventions, avoiding internal tristates, clock-gating hygiene, reset-tree fanout, and shuttle pin/area budgets.
- **Starter Project Templates**:
  - `tinytapeout`: pre-wired `tt_um_<project>` wrapper, `info.yaml`, `config.json`, testbench, and `turbostar.json`.
  - `wafer_space_gf180`: GF180MCU slot wrapper, SRAM macro example, LibreLane `config.json`, and `turbostar.json`.

---

## 3. Recommended Feasibility Spike (Before Implementation)

Before implementing Phase 1 in C++, run a short manual feasibility check on a real design (e.g., `fenrus86_core`):
1. Check local availability / install friction for `sta` (OpenSTA), a `sky130` / `gf180mcu` / `ihp_sg13g2` `.lib`, `librelane`, and `openram`.
2. Run a one-off Yosys `dfflibmap -liberty` + `abc -liberty` + OpenSTA script on `fenrus86_core` (with BRAM banks blackboxed as SRAM macros) to validate runtime, OOC compatibility, real `mm²` / `MHz` numbers, and Liberty `.lib` area parsing details.
3. Use findings from that spike to finalize exact `turbostar.json` schema fields and implement **Phase 1** first, followed by **Phase 3 (SRAM catalog / OpenRAM)** and **Phase 2 (LibreLane)** as needed.

---

## 4. Open Design Questions
- **Container vs. Native for Phase 2 & OpenRAM**: Should TurboStar invoke `librelane` and `openram` via native PATH/Nix first with automatic fallback to Docker/Podman (mirroring how `sby` / `yosys` discovery works)?
- **Unified vs. Separate Config Section**: Should ASIC targets extend `fpga` in `turbostar.json` (zero breaking changes, reuses `target`, `top_module`, `freq_mhz`, `no_flatten`) or introduce a dedicated `asic` block alongside `fpga` so a single repo can hold *both* an ECP5 FPGA config and a GF180MCU ASIC config simultaneously?
  - *(Leaning toward supporting a parallel `asic` config block or named target profiles so a project like an x86 core can keep its ECP5 FPGA target intact while switching to `--target gf180mcu` / `target="gf180mcu"` on demand!)*
