"""Python ctypes bindings for libturbovcd (TurboStar's mmap-backed VCD library).

See ``turbovcd.md`` (installed alongside this module) for the full API reference,
performance guide (header-only selective mmap streaming vs lazy body indexing),
and agent patterns (DUT scope auto-detection, wide SV struct unpacking, pipeline
visualizers, architectural execution tracers, and C11 pkg-config usage).

Example:
    from turbovcd import TurboVCD, bits

    with TurboVCD("wave/dump.vcd") as vcd:
        for tick, ts, vals, flags in vcd.iter_clock(
            "clk", ["cur_ip", "rob_count", "stall_raw"],
            scope="tb.dut", edge="posedge"
        ):
            pc, rob_cnt, stall = vals
            if rob_cnt == 2 and stall:
                print(f"tick={tick} t={ts} pc=0x{pc:x}")
                break
"""

from __future__ import annotations

import ctypes
import os
from dataclasses import dataclass
from pathlib import Path
from typing import Iterator, Optional, Sequence, Tuple, Union

VAL_OK = 0
VAL_HAS_X = 1 << 0
VAL_HAS_Z = 1 << 1
VAL_WIDE = 1 << 2
VAL_UNSET = 1 << 3

EDGE_NONE = 0
EDGE_POSEDGE = 1
EDGE_NEGEDGE = 2


def bits(v: int, hi: int, lo: int) -> int:
    """Extract inclusive bit slice [hi:lo] from an integer value."""
    if lo < 0 or hi < lo:
        return 0
    return (v >> lo) & ((1 << (hi - lo + 1)) - 1)


class _SignalStruct(ctypes.Structure):
    _fields_ = [
        ("index", ctypes.c_size_t),
        ("full_name", ctypes.c_char_p),
        ("short_name", ctypes.c_char_p),
        ("scope", ctypes.c_char_p),
        ("id_code", ctypes.c_char_p),
        ("var_type", ctypes.c_char_p),
        ("bit_width", ctypes.c_int),
        ("slice", ctypes.c_char_p),
    ]


class _ClockInfoStruct(ctypes.Structure):
    _fields_ = [
        ("signal_index", ctypes.c_size_t),
        ("period", ctypes.c_uint64),
        ("first_edge_time", ctypes.c_uint64),
        ("posedge_count", ctypes.c_size_t),
        ("negedge_count", ctypes.c_size_t),
    ]


class _StatsStruct(ctypes.Structure):
    _fields_ = [
        ("has_transitions", ctypes.c_bool),
        ("has_first_toggle", ctypes.c_bool),
        ("first_toggle_tick", ctypes.c_size_t),
        ("first_toggle_time", ctypes.c_uint64),
        ("toggle_rate_percent", ctypes.c_double),
        ("toggle_count", ctypes.c_size_t),
    ]


class _RowStruct(ctypes.Structure):
    _fields_ = [
        ("tick", ctypes.c_size_t),
        ("timestamp", ctypes.c_uint64),
        ("edge", ctypes.c_uint8),
        ("values", ctypes.POINTER(ctypes.c_uint64)),
        ("flags", ctypes.POINTER(ctypes.c_uint8)),
    ]


@dataclass(frozen=True)
class SignalInfo:
    index: int
    full_name: str
    short_name: str
    scope: str
    id_code: str
    var_type: str
    bit_width: int
    slice: str


@dataclass(frozen=True)
class ClockInfo:
    signal_index: int
    period: int
    first_edge_time: int
    posedge_count: int
    negedge_count: int


@dataclass(frozen=True)
class SignalStats:
    has_transitions: bool
    first_toggle_tick: Optional[int]
    first_toggle_time: Optional[int]
    toggle_rate_percent: float
    toggle_count: int


def _load_library(lib_path: Optional[Union[str, os.PathLike[str]]] = None) -> ctypes.CDLL:
    candidates = []
    if lib_path:
        candidates.append(str(lib_path))
    env_lib = os.environ.get("TURBOVCD_LIB")
    if env_lib:
        candidates.append(env_lib)

    here = Path(__file__).resolve().parent
    # Installed layout: <prefix>/share/turbostar/python/turbovcd.py -> <prefix>/lib*/libturbovcd.so
    prefix = here.parent.parent.parent
    for libdir in ("lib", "lib64", "lib/x86_64-linux-gnu", "lib/aarch64-linux-gnu"):
        candidates.append(str(prefix / libdir / "libturbovcd.so.0"))
        candidates.append(str(prefix / libdir / "libturbovcd.so"))

    # Standard dynamic linker search
    candidates.extend(["libturbovcd.so.0", "libturbovcd.so"])

    last_err: Optional[OSError] = None
    for cand in candidates:
        try:
            lib = ctypes.CDLL(cand)
            _configure_signatures(lib)
            return lib
        except OSError as e:
            last_err = e
    raise OSError(f"Could not load libturbovcd.so (set TURBOVCD_LIB if installed in a custom path): {last_err}")


def _configure_signatures(lib: ctypes.CDLL) -> None:
    c_vp = ctypes.c_void_p
    c_cp = ctypes.c_char_p
    c_sz = ctypes.c_size_t
    c_u64 = ctypes.c_uint64

    lib.turbovcd_open.argtypes = [c_cp, c_cp, c_sz]
    lib.turbovcd_open.restype = c_vp
    lib.turbovcd_parse_buffer.argtypes = [c_cp, c_sz, c_cp, c_sz]
    lib.turbovcd_parse_buffer.restype = c_vp
    lib.turbovcd_load_all.argtypes = [c_vp, c_cp, c_sz]
    lib.turbovcd_load_all.restype = ctypes.c_bool
    lib.turbovcd_close.argtypes = [c_vp]
    lib.turbovcd_close.restype = None

    lib.turbovcd_timescale.argtypes = [c_vp]
    lib.turbovcd_timescale.restype = c_cp
    lib.turbovcd_start_time.argtypes = [c_vp]
    lib.turbovcd_start_time.restype = c_u64
    lib.turbovcd_end_time.argtypes = [c_vp]
    lib.turbovcd_end_time.restype = c_u64

    lib.turbovcd_signal_count.argtypes = [c_vp]
    lib.turbovcd_signal_count.restype = c_sz
    lib.turbovcd_signal_get.argtypes = [c_vp, c_sz, ctypes.POINTER(_SignalStruct)]
    lib.turbovcd_signal_get.restype = ctypes.c_bool
    lib.turbovcd_find_signal.argtypes = [c_vp, c_cp, c_cp, ctypes.POINTER(_SignalStruct)]
    lib.turbovcd_find_signal.restype = ctypes.c_bool
    lib.turbovcd_filter_signals.argtypes = [c_vp, c_cp, c_cp, ctypes.POINTER(c_sz), c_sz]
    lib.turbovcd_filter_signals.restype = c_sz

    lib.turbovcd_iter_create.argtypes = [c_vp, c_sz, c_cp, ctypes.POINTER(c_sz), c_sz, c_u64, c_u64]
    lib.turbovcd_iter_create.restype = c_vp
    lib.turbovcd_iter_next.argtypes = [c_vp, ctypes.POINTER(_RowStruct)]
    lib.turbovcd_iter_next.restype = ctypes.c_bool
    lib.turbovcd_iter_raw_str.argtypes = [c_vp, c_sz]
    lib.turbovcd_iter_raw_str.restype = c_cp
    lib.turbovcd_iter_destroy.argtypes = [c_vp]
    lib.turbovcd_iter_destroy.restype = None

    lib.turbovcd_value_at.argtypes = [c_vp, c_sz, c_u64, ctypes.POINTER(c_u64)]
    lib.turbovcd_value_at.restype = c_cp
    lib.turbovcd_detect_clock.argtypes = [c_vp, ctypes.POINTER(_ClockInfoStruct)]
    lib.turbovcd_detect_clock.restype = ctypes.c_bool
    lib.turbovcd_compute_stats.argtypes = [c_vp, c_sz, c_sz, ctypes.POINTER(_StatsStruct)]
    lib.turbovcd_compute_stats.restype = ctypes.c_bool


class TurboVCD:
    """Context-managed handle to an mmap-backed VCD waveform."""

    def __init__(self, path: Union[str, os.PathLike[str]], lib_path: Optional[Union[str, os.PathLike[str]]] = None):
        self._lib = _load_library(lib_path)
        err_buf = ctypes.create_string_buffer(512)
        self._handle = self._lib.turbovcd_open(os.fsencode(path), err_buf, len(err_buf))
        if not self._handle:
            raise RuntimeError(err_buf.value.decode("utf-8", errors="replace") or f"Failed to open {path}")

    def close(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.turbovcd_close(self._handle)
            self._handle = None

    def __enter__(self) -> "TurboVCD":
        return self

    def __exit__(self, *args: object) -> None:
        self.close()

    def __del__(self) -> None:
        self.close()

    @property
    def timescale(self) -> str:
        raw = self._lib.turbovcd_timescale(self._handle)
        return raw.decode("utf-8", errors="replace") if raw else ""

    @property
    def start_time(self) -> int:
        return int(self._lib.turbovcd_start_time(self._handle))

    @property
    def end_time(self) -> int:
        return int(self._lib.turbovcd_end_time(self._handle))

    @property
    def signal_count(self) -> int:
        return int(self._lib.turbovcd_signal_count(self._handle))

    def _to_signal_info(self, s: _SignalStruct) -> SignalInfo:
        return SignalInfo(
            index=int(s.index),
            full_name=(s.full_name or b"").decode("utf-8", errors="replace"),
            short_name=(s.short_name or b"").decode("utf-8", errors="replace"),
            scope=(s.scope or b"").decode("utf-8", errors="replace"),
            id_code=(s.id_code or b"").decode("utf-8", errors="replace"),
            var_type=(s.var_type or b"").decode("utf-8", errors="replace"),
            bit_width=int(s.bit_width),
            slice=(s.slice or b"").decode("utf-8", errors="replace"),
        )

    def signal(self, idx: int) -> SignalInfo:
        s = _SignalStruct()
        if not self._lib.turbovcd_signal_get(self._handle, idx, ctypes.byref(s)):
            raise IndexError(f"Signal index out of range: {idx}")
        return self._to_signal_info(s)

    def find(self, name: str, scope: Optional[str] = None) -> SignalInfo:
        s = _SignalStruct()
        scope_b = scope.encode("utf-8") if scope else None
        if not self._lib.turbovcd_find_signal(self._handle, name.encode("utf-8"), scope_b, ctypes.byref(s)):
            raise KeyError(f"Signal not found: {name!r} (scope={scope!r})")
        return self._to_signal_info(s)

    def filter_signals(self, scope: Optional[str] = None, glob: Optional[str] = None) -> list[SignalInfo]:
        scope_b = scope.encode("utf-8") if scope else None
        glob_b = glob.encode("utf-8") if glob else None
        n = int(self._lib.turbovcd_filter_signals(self._handle, scope_b, glob_b, None, 0))
        if n == 0:
            return []
        arr = (ctypes.c_size_t * n)()
        self._lib.turbovcd_filter_signals(self._handle, scope_b, glob_b, arr, n)
        return [self.signal(int(arr[i])) for i in range(n)]

    def detect_clock(self) -> Optional[ClockInfo]:
        info = _ClockInfoStruct()
        if not self._lib.turbovcd_detect_clock(self._handle, ctypes.byref(info)):
            return None
        return ClockInfo(
            signal_index=int(info.signal_index),
            period=int(info.period),
            first_edge_time=int(info.first_edge_time),
            posedge_count=int(info.posedge_count),
            negedge_count=int(info.negedge_count),
        )

    def value_at(self, sig: Union[int, str, SignalInfo], time: int, scope: Optional[str] = None) -> Tuple[Optional[str], int]:
        idx = self._resolve_idx(sig, scope)
        since = ctypes.c_uint64(0)
        raw = self._lib.turbovcd_value_at(self._handle, idx, time, ctypes.byref(since))
        return (raw.decode("utf-8", errors="replace") if raw else None, int(since.value))

    def compute_stats(self, sig: Union[int, str, SignalInfo], clock: Optional[Union[int, str, SignalInfo]] = None,
                      scope: Optional[str] = None) -> SignalStats:
        idx = self._resolve_idx(sig, scope)
        clk_idx = ctypes.c_size_t(-1).value if clock is None else self._resolve_idx(clock, scope)
        st = _StatsStruct()
        if not self._lib.turbovcd_compute_stats(self._handle, idx, clk_idx, ctypes.byref(st)):
            raise RuntimeError(f"Failed to compute stats for signal {sig!r}")
        return SignalStats(
            has_transitions=bool(st.has_transitions),
            first_toggle_tick=int(st.first_toggle_tick) if st.has_first_toggle else None,
            first_toggle_time=int(st.first_toggle_time) if st.has_first_toggle else None,
            toggle_rate_percent=float(st.toggle_rate_percent),
            toggle_count=int(st.toggle_count),
        )

    def _resolve_idx(self, sig: Union[int, str, SignalInfo], scope: Optional[str]) -> int:
        if isinstance(sig, int):
            return sig
        if isinstance(sig, SignalInfo):
            return sig.index
        return self.find(sig, scope=scope).index

    def iter_clock(
        self,
        clock: Union[int, str, SignalInfo],
        signals: Sequence[Union[int, str, SignalInfo]],
        edge: str = "posedge",
        start_time: int = 0,
        end_time: int = 0,
        scope: Optional[str] = None,
        wide_as_int: bool = True,
    ) -> Iterator[Tuple[int, int, Tuple[int, ...], Tuple[int, ...]]]:
        """Stream (tick, timestamp, values_tuple, flags_tuple) on every matching clock edge.

        When wide_as_int=True (default), signals wider than 64 bits (VAL_WIDE) are decoded
        from turbovcd_iter_raw_str() into full arbitrary-precision Python ints so bits(val, hi, lo)
        works seamlessly on wide structs (e.g. 632-bit pipeline bundles). Any X/Z bits decode as 0
        while flags[i] still reports VAL_HAS_X / VAL_HAS_Z / VAL_WIDE.
        """
        clk_idx = self._resolve_idx(clock, scope)
        sig_indices = [self._resolve_idx(s, scope) for s in signals]
        n = len(sig_indices)
        arr = (ctypes.c_size_t * n)(*sig_indices) if n > 0 else None
        it = self._lib.turbovcd_iter_create(
            self._handle, clk_idx, edge.encode("utf-8"), arr, n, start_time, end_time
        )
        if not it:
            raise ValueError(f"Failed to create VCD iterator (clock={clock!r}, edge={edge!r})")
        row = _RowStruct()
        xz_mask = VAL_HAS_X | VAL_HAS_Z
        try:
            while self._lib.turbovcd_iter_next(it, ctypes.byref(row)):
                if n == 0:
                    yield (int(row.tick), int(row.timestamp), (), ())
                    continue
                flgs = tuple(int(row.flags[i]) for i in range(n))
                if wide_as_int:
                    vals_list = []
                    for i in range(n):
                        flg = flgs[i]
                        if flg & VAL_WIDE:
                            raw = self._lib.turbovcd_iter_raw_str(it, i)
                            if not raw:
                                vals_list.append(0)
                            elif flg & xz_mask:
                                s = raw.decode("ascii", errors="ignore").lower().replace("x", "0").replace("z", "0")
                                vals_list.append(int(s, 2) if s else 0)
                            else:
                                vals_list.append(int(raw, 2))
                        else:
                            vals_list.append(int(row.values[i]))
                    vals = tuple(vals_list)
                else:
                    vals = tuple(int(row.values[i]) for i in range(n))
                yield (int(row.tick), int(row.timestamp), vals, flgs)
        finally:
            self._lib.turbovcd_iter_destroy(it)
