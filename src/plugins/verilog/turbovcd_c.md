# turbovcd (`libturbovcd.so`)

Standalone C11 shared library exposing TurboStar's VCD parser and a zero-copy selective-signal `mmap` streaming clock-edge iterator for external C/C++/Python (`ctypes`) waveform analysis tools.

## Goals & Constraints

- **Zero External Dependencies**: Compiles `vcd_parser.cpp` + `turbovcd_c.cpp` against `libc`/`libstdc++` only, with `-fvisibility=hidden` and explicit `TURBOVCD_API` exports.
- **Selective-Signal Streaming**: `turbovcd_open()` mmaps the file and parses only the header (`$enddefinitions`, < 1 ms). `turbovcd_iter_create()` streams directly over the mmap'd body bytes, skipping unsubscribed lines via `memchr('\n')` and decoding `<= 64`-bit signals directly into `uint64_t` values + `X`/`Z`/`WIDE` flags with near-zero RAM.
- **Lazy Random Access**: Full transition indexing (`turbovcd_value_at`, `turbovcd_transition_*`, `turbovcd_detect_clock`, `turbovcd_compute_stats`) runs lazily on first call.
- **TurboStar Integration**: TurboStar's own binaries continue to link `vcd_parser.cpp` directly into `libverilog_core.a` (no runtime `.so` dependency for `turbostar` or `turbostar-verilog`).

## Lessons Learned

- **Same-Timestamp Signal Ordering**: Within a VCD `#T` block, clock and data transitions can appear in any order. Emitting the row for `#T` upon reaching the next `#T_next` (or EOF) guarantees every subscribed signal reflects its post-transition value at `#T`, matching `vcd_parser::sample_wave()` semantics in a single linear pass.
- **Decoupled Qualifier Hooks**: `vcd_parser` uses optional static function-pointer hooks (`set_qualifier_hooks`) registered automatically by `vcd_label_manager.cpp` when linked into TurboStar, keeping `vcd_parser.cpp` 100% standalone for `libturbovcd.so`.
