# opensta_timing_analyzer

## Goals & Constraints
- Provides fast pre-PnR static timing analysis (STA) for open-source ASIC PDK targets (`gf180mcu`, `sky130`, `ihp_sg13g2`) via Yosys Liberty synthesis (`dfflibmap -liberty` + `abc -liberty`, with parallel OOC caching) and OpenSTA (`sta`).
- Auto-detects the primary clock port from the mapped Yosys JSON netlist, generates a minimal `.sdc` constraint file, and parses `report_checks` setup paths, worst slack, and estimated zero-wireload Fmax (MHz).
- Correlates standard-cell hops back to original RTL `file:line` locations and inline code snippets while also reporting total silicon area (`µm²`, `mm²`, `kGE`, stdcell/FF counts).

## Lessons Learned
- Generic Yosys `synth` keeps hierarchy by default and accepts `-flatten` (unlike `synth_ecp5`/`synth_ice40`, which flatten by default and accept `-noflatten`).
- Emitting `mapped.v` from `mapped.json` via a fast `read_json; write_verilog -noattr` pass lets OpenSTA reuse the exact parallel OOC cached netlist without modifying `yosys_ooc_synthesizer`.
