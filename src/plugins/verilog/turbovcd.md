# TurboVCD Python & C API Guide (`turbovcd.py` / `libturbovcd.so`)

`turbovcd` is TurboStar's standalone, zero-dependency, `mmap`-backed VCD waveform library. It is designed for **fast custom waveform analysis** (pipeline visualizers, architectural execution tracers, stall profilers, protocol checkers, and rare-event search) without recompiling Verilator testbenches.

- **Installed Python bindings**: `<prefix>/share/turbostar/python/turbovcd.py` (typically `~/.local/share/turbostar/python/turbovcd.py`)
- **Installed C11 header**: `<prefix>/include/turbovcd.h`
- **Installed shared library & pkg-config**: `<prefix>/lib/<arch>/libturbovcd.so` (`pkg-config --cflags --libs turbovcd`)

---

## 1. Quick Start (Python)

```python
import sys
from pathlib import Path

for p in (Path.home() / ".local/share/turbostar/python",
          Path("/usr/local/share/turbostar/python"),
          Path("/usr/share/turbostar/python")):
    if (p / "turbovcd.py").is_file():
        sys.path.insert(0, str(p))
        break

from turbovcd import TurboVCD, bits, VAL_OK, VAL_HAS_X, VAL_HAS_Z, VAL_WIDE, VAL_UNSET

with TurboVCD("wave/dump.vcd") as vcd:
    for tick, ts, vals, flags in vcd.iter_clock(
        "clk", ["pc", "rob_count", "stall_raw"],
        scope="tb.dut", edge="posedge"
    ):
        pc, rob_cnt, stall = vals
        if rob_cnt == 2 and stall:
            print(f"tick={tick} t={ts} pc=0x{pc:08x}")
            break  # clean early exit; C iterator is automatically destroyed
```

> **Custom library path**: If `libturbovcd.so` is in a non-standard build directory, set `TURBOVCD_LIB=/path/to/libturbovcd.so` or pass `TurboVCD(path, lib_path=...)`.

---

## 2. Performance Model (Read This First!)

`TurboVCD` has **two distinct execution paths**:

1. **Zero-copy selective `mmap` streaming (`iter_clock`) — ~1–2 GB/s, ~0 MB RAM**:
   - `TurboVCD(path)` mmaps the file and parses **only the header** (`$enddefinitions`, `< 1 ms`).
   - `iter_clock(...)` streams directly over the `mmap` bytes, skipping every unsubscribed signal line via `memchr('\n')` and decoding subscribed signals straight into `uint64_t` (or Python `int` for `> 64`-bit signals).
   - Passing `end_time=...` stops scanning immediately past `end_time`.
2. **Lazy full-body indexing (`detect_clock`, `value_at`, `compute_stats`, `start_time`, `end_time`)**:
   - Calling any of these parses **all** signal transitions in the VCD into memory.
   - **Tip for large VCDs (50–500 MB)**: Avoid calling `vcd.detect_clock()` before `iter_clock()` if you already know the clock signal name (e.g. `f"{core_scope}.clk"` or `vcd.find("clk", scope=core_scope)`). Header lookups (`find`, `filter_signals`, `signal`, `signal_count`, `timescale`) never trigger full-body parsing, so `iter_clock()` stays 100% on the streaming fast path!

---

## 3. API Reference (`turbovcd.py`)

### Opening & Metadata (Header-Only, `< 1 ms`)
| API | Description |
| :--- | :--- |
| `TurboVCD(path, lib_path=None)` | Context-managed VCD handle (mmaps file, parses header only). |
| `vcd.timescale` | Timescale string (e.g. `"1ns"`, `"1ps"`). |
| `vcd.signal_count` | Total number of declared signals. |
| `vcd.signal(idx) -> SignalInfo` | Signal metadata by dense index (`index`, `full_name`, `short_name`, `scope`, `id_code`, `var_type`, `bit_width`, `slice`). Note: `full_name` omits bit-vector ranges (e.g. `tb.dut.pc`, while `slice` is `"[31:0]"`), whereas unpacked array indices are part of `full_name` (e.g. `tb.dut.u_prf.data(1)`). |
| `vcd.find(name, scope=None) -> SignalInfo` | Lookup by full path, unique suffix, or short leaf name with optional `scope` disambiguation. Raises `KeyError` if not found. |
| `vcd.filter_signals(scope=None, glob=None) -> list[SignalInfo]` | Header-only filter by scope prefix and glob (e.g. `scope="tb.dut"`, `glob="*stall*"`). |

### Clock-Edge Streaming (Fast Path)
```python
vcd.iter_clock(
    clock,                  # signal index, SignalInfo, or name string
    signals,                # sequence of signal indices, SignalInfos, or name strings
    edge="posedge",         # "posedge", "negedge", or "both"
    start_time=0,           # minimum timestamp to emit (0 = from start)
    end_time=0,             # maximum timestamp to emit (0 = to EOF; stops scan early!)
    scope=None,             # optional preferred scope for resolving string signal names
    wide_as_int=True,       # decode >64-bit signals (VAL_WIDE) into full Python ints
)
```
Yields `(tick, timestamp, vals, flags)`:
- `tick`: 0-based count of emitted edges.
- `timestamp`: simulation timestamp in VCD timescale units.
- `vals`: `tuple[int, ...]` — one integer per subscribed signal (`X`/`Z` bits decode as `0`).
- `flags`: `tuple[int, ...]` — bitmask of `VAL_OK` (`0`), `VAL_HAS_X` (`1`), `VAL_HAS_Z` (`2`), `VAL_WIDE` (`4`), `VAL_UNSET` (`8`).
- **Same-timestamp guarantee**: Within a `#T` block, signals may appear in any order relative to `clk`; `iter_clock()` always yields post-transition values at `#T`.
- **Verilator NBA timing nuance**: In Verilator VCDs, `#T` (`posedge clk`) already reflects **post-NBA** register updates for that edge. If you are logging a combinational handshake or commit that fired *on* `posedge T` (e.g. checking a `commit_valid` + `commit_pc` pair or computing register deltas), either sample on `edge="negedge"` (stable pre-edge combinational/register state) or compare against `prev_vals` from `tick - 1`.
- **Fast subscription**: Passing integer indices (`[all_sigs[n].index for n in ...]`) or `SignalInfo` objects directly to `iter_clock()` avoids repeated `find()` string lookups when subscribing to 50+ signals.

### Bit-Slicing & Sign-Extension Helpers
```python
bits(v, hi, lo)  # Inclusive bit slice v[hi:lo], works on both <=64-bit and arbitrary-width Python ints

def sbits(v: int, hi: int, lo: int) -> int:
    """Signed inclusive bit slice v[hi:lo] (two's-complement sign-extended)."""
    w = hi - lo + 1
    u = bits(v, hi, lo)
    return u - (1 << w) if (u & (1 << (w - 1))) else u
```

### Random-Access Queries (Lazily Loads Full Body)
| API | Description |
| :--- | :--- |
| `vcd.detect_clock() -> Optional[ClockInfo]` | Auto-detect primary clock (`signal_index`, `period`, `first_edge_time`, `posedge_count`, `negedge_count`). |
| `vcd.value_at(sig, time, scope=None) -> (raw_str, since_time)` | O(log N) raw VCD value at `time` and earliest timestamp held. |
| `vcd.compute_stats(sig, clock=None, scope=None) -> SignalStats` | Toggle count, toggle rate %, and first toggle tick/time. |
| `vcd.start_time` / `vcd.end_time` | First and last `#timestamp` in the VCD. |

---

## 4. Battle-Tested Patterns for Agents

### Pattern A: Auto-Detect DUT Scope Across Testbenches
Don't hardcode `tb_foo.dut` — locate a distinctive internal signal via header-only `filter_signals()` so your script works on every testbench VCD in the repo:

```python
def detect_core_scope(vcd: TurboVCD) -> str:
    for s in vcd.filter_signals(glob="head_r"):
        if s.scope.endswith(".u_rob"):
            return s.scope[:-len(".u_rob")]
    raise RuntimeError("Could not auto-detect core scope; pass --scope")
```

### Pattern B: Defensive Signal Subscription + Verilator Array Naming
Index all signals under `core_scope` once (header-only) so optional signals don't crash older traces, and match Verilator's `arr(i)` / `arr[i]` unpacked array syntax:

```python
import re

all_sigs = {s.full_name: s for s in vcd.filter_signals(scope=core)}
sig_names: list[str] = []
col: dict[str, int] = {}

def add_sig(key: str, full: str) -> bool:
    if full in all_sigs:
        col[key] = len(sig_names)
        sig_names.append(full)
        return True
    return False

# Optional fallback names across RTL revisions
if not add_sig("rst", f"{core}.cpu_rst"):
    add_sig("rst", f"{core}.rst")

# Unpacked register file arrays: e.g. u_prf.data(0) or u_prf.data[0]
for full in all_sigs:
    if full.startswith(f"{core}.u_prf.data"):
        m = re.search(r"[\[(](\d+)[\])]$", full)
        if m:
            add_sig(f"prf_{m.group(1)}", full)
```

### Pattern C: Unpacking Wide Packed SystemVerilog Structs (`> 64` bits)
With `wide_as_int=True` (default), packed structs like a 647-bit `instruction_t[646:0]` arrive as a full Python `int`. In SystemVerilog `typedef struct packed`, the **first field is MSB** and the **last field is LSB**:

```python
# Given a field width list [(name, width), ...] in declaration order (MSB -> LSB):
def build_struct_layout(fields: list[tuple[str, int]]) -> dict[str, tuple[int, int]]:
    pos = sum(w for _, w in fields)
    layout = {}
    for name, w in fields:
        layout[name] = (pos - 1, pos - w)
        pos -= w
    return layout

# Extract fields cleanly inside iter_clock():
valid = bits(entry_val, *layout["valid"])
eip   = bits(entry_val, *layout["eip"])
```

### Pattern D: Guarding Against `X`/`Z` Values
Because `X` and `Z` bits decode as `0` in `vals[i]`, check `flags[i]` whenever `0` vs `X`/`Z` matters (e.g. reset checks, uninitialized SRAM reads, or protocol assertions):

```python
if flags[i] & (VAL_HAS_X | VAL_HAS_Z):
    print(f"tick={tick}: signal has X/Z (flags=0x{flags[i]:x})")
```

### Pattern E: Tail Ring Buffer (`--tail N`) & Cycle-Windowed Profiling
Use `collections.deque(maxlen=N)` to keep memory constant when printing the last `N` retired instructions or pipeline cycles before a failure:

```python
from collections import deque

tail_lines = deque(maxlen=40)
for tick, ts, vals, flags in vcd.iter_clock(clk_sig, sig_names, scope=core):
    if vals[col["commit_valid"]]:
        tail_lines.append(f"cyc={tick:6d} eip=0x{vals[col['eip']]:08x}")
print("\n".join(tail_lines))
```

### Pattern F: Windowed / Sliced VCD Capture for Long Benchmarks (`+VCD_START` / `+VCD_END`)
Long benchmarks (>50k cycles) should disable unconditional `$dumpvars` so normal regression runs stay fast and don't produce >100 MB VCDs. Add opt-in plusarg hooks to the testbench and trigger them directly via `verilog_simulate(testbench="...", plusargs=["+VCD_START=5000", "+VCD_END=5200", "+VCD_STOP"])`:

```systemverilog
int vcd_start = -1, vcd_end = -1;
bit vcd_en = 1'b0, vcd_stop = 1'b0;

initial begin
    if ($value$plusargs("VCD_START=%d", vcd_start)) begin
        vcd_en = 1'b1;
        if (!$value$plusargs("VCD_END=%d", vcd_end)) vcd_end = vcd_start + 200;
        vcd_stop = $test$plusargs("VCD_STOP");
    end else if ($test$plusargs("dump")) begin
        $dumpfile("wave/dump_my_bench.vcd");
        $dumpvars(1, my_tb.dut); // scope to pipeline/core, not large RAMs
    end
end

// Inside the main simulation cycle loop:
if (vcd_en && cyc == vcd_start) begin
    $dumpfile("wave/dump_my_bench.vcd");
    $dumpvars(1, my_tb.dut);
end
tick();
cyc++;
if (vcd_en && cyc == vcd_end) begin
    $dumpoff;
    if (vcd_stop) $finish; // Verilator ignores $dumpoff once active
end
```

> **Verilator `$dumpoff` caveat**: Verilator ignores `$dumpoff` once a VCD dump is open. Delaying `$dumpfile`/`$dumpvars` until `cyc == vcd_start`, scoping `$dumpvars` to the pipeline/core (excluding large memory arrays), and passing `+VCD_STOP` to `$finish` at `cyc == vcd_end` keeps mid-benchmark slices tiny (< 1 MB) and fast to analyze.

### Pattern G: Recommended Custom Tools for CPU / SoC Projects
Two small `turbovcd.py` scripts pay back immediately on complex RTL designs:
1. **Architectural Execution Tracer (`tools/exectrace.py`)**:
   - Streams retired uOps/instructions, ring/privilege level, PC, changed-register deltas (with `--full-regs` option), flags, flushes, exceptions/faults, and I/O accesses.
   - Annotates each PC with disassembly from an ELF (`objdump -d -M intel <elf>`) or flat binary/BIOS (`objdump -D -b binary -m i8086|i386 -M intel --adjust-vma=0x<base> <bin>`).
   - Supports `--start N`, `--end N`, and `--tail N` (ring buffer of the last `N` events right before a fault/timeout).
2. **Pipeline Visualizer (`tools/pipeviz.py`)**:
   - Renders a compact Markdown report with: (1) window summary (IPC, N-wide commit %, flush count, ROB occupancy, stall-cause breakdown), (2) cycle-by-cycle pipeline stage table, and (3) instruction-per-row O3PipeView Gantt diagram (`D -> w -> I -> W -> r -> C`).

---

## 5. Native C11 Usage (`gcc -O2`)

For scanning tens of millions of cycles at native C speed:

```c
#include <stdio.h>
#include <turbovcd.h>

int main(int argc, char **argv) {
    char err[256];
    turbovcd_t *vcd = turbovcd_open(argv[1], err, sizeof(err));
    if (!vcd) { fprintf(stderr, "%s\n", err); return 1; }

    turbovcd_signal_t clk, pc, stall;
    turbovcd_find_signal(vcd, "clk", "tb.dut", &clk);
    turbovcd_find_signal(vcd, "pc", "tb.dut", &pc);
    turbovcd_find_signal(vcd, "stall", "tb.dut", &stall);

    size_t cols[2] = { pc.index, stall.index };
    turbovcd_iter_t *it = turbovcd_iter_create(vcd, clk.index, "posedge", cols, 2, 0, 0);
    turbovcd_row_t row;
    size_t stalled = 0, total = 0;
    while (turbovcd_iter_next(it, &row)) {
        total++;
        if (row.values[1]) stalled++;
        // Bit slicing on <=64-bit values:
        // uint64_t opcode = turbovcd_bits(row.values[0], 7, 0);
        // For >64-bit signals (TURBOVCD_VAL_WIDE), read the full MSB-first bitstring:
        // if (row.flags[0] & TURBOVCD_VAL_WIDE) {
        //     const char *raw_bits = turbovcd_iter_raw_str(it, 0);
        // }
    }
    printf("Stall rate: %.2f%% (%zu/%zu)\n", total ? 100.0 * stalled / total : 0.0, stalled, total);
    turbovcd_iter_destroy(it);
    turbovcd_close(vcd);
    return 0;
}
```

Compile with:
```bash
gcc -O2 analyze.c $(pkg-config --cflags --libs turbovcd) -o analyze
```
