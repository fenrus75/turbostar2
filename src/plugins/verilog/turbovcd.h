#ifndef TURBOVCD_H
#define TURBOVCD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define TURBOVCD_API __attribute__((visibility("default")))
#else
#define TURBOVCD_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Opaque handle to an open VCD waveform file or buffer.
 * Header metadata and signal definitions are parsed on open (< 1 ms);
 * full transition indexing is performed lazily on demand, while clock-edge
 * iterators stream selectively over the mmap'd file with near-zero RAM.
 */
typedef struct turbovcd turbovcd_t;

/**
 * Opaque handle to a selective-signal clock-edge streaming iterator.
 */
typedef struct turbovcd_iter turbovcd_iter_t;

/** Value status flags for each column in a turbovcd_row_t. */
enum turbovcd_val_flags {
	TURBOVCD_VAL_OK = 0,          /**< Clean 2-state value <= 64 bits in values[i]. */
	TURBOVCD_VAL_HAS_X = 1 << 0,  /**< Signal contains at least one 'x'/'X' bit (0 in values[i]). */
	TURBOVCD_VAL_HAS_Z = 1 << 1,  /**< Signal contains at least one 'z'/'Z' bit (0 in values[i]). */
	TURBOVCD_VAL_WIDE = 1 << 2,   /**< Signal is > 64 bits; use turbovcd_iter_raw_str(it, i). */
	TURBOVCD_VAL_UNSET = 1 << 3,  /**< No value change seen yet for this signal. */
};

/** Clock edge kind reported in turbovcd_row_t.edge. */
enum turbovcd_edge_kind {
	TURBOVCD_EDGE_NONE = 0,
	TURBOVCD_EDGE_POSEDGE = 1,
	TURBOVCD_EDGE_NEGEDGE = 2,
};

/** Signal metadata returned by turbovcd_signal_get / turbovcd_find_signal. */
typedef struct {
	size_t index;           /**< Stable dense signal index [0, signal_count). */
	const char *full_name;  /**< Full hierarchical path, e.g. "tb.dut.u_alu.pc". */
	const char *short_name; /**< Leaf signal name, e.g. "pc". */
	const char *scope;      /**< Enclosing hierarchy scope, e.g. "tb.dut.u_alu". */
	const char *id_code;    /**< VCD identifier code, e.g. "!" or "ab". */
	const char *var_type;   /**< VCD var type, e.g. "wire", "reg". */
	int bit_width;          /**< Declared bit width. */
	const char *slice;      /**< Optional bit range string, e.g. "[31:0]". */
} turbovcd_signal_t;

/** Raw VCD value transition entry. */
typedef struct {
	uint64_t timestamp;
	const char *value; /**< Raw VCD value string ("0", "1", "b1010", "x", ...). */
} turbovcd_transition_t;

/** Detected or analyzed clock characteristics. */
typedef struct {
	size_t signal_index;
	uint64_t period;
	uint64_t first_edge_time;
	size_t posedge_count;
	size_t negedge_count;
} turbovcd_clock_info_t;

/** Toggle statistics for a single signal. */
typedef struct {
	bool has_transitions;
	bool has_first_toggle;
	size_t first_toggle_tick;
	uint64_t first_toggle_time;
	double toggle_rate_percent;
	size_t toggle_count;
} turbovcd_stats_t;

/**
 * Clock-aligned sampled row yielded by turbovcd_iter_next().
 * Pointers remain valid until the next call to turbovcd_iter_next() or turbovcd_iter_destroy().
 */
typedef struct {
	size_t tick;            /**< 0-based edge index among yielded rows. */
	uint64_t timestamp;     /**< Simulation timestamp in VCD timescale units. */
	uint8_t edge;           /**< TURBOVCD_EDGE_POSEDGE or TURBOVCD_EDGE_NEGEDGE. */
	const uint64_t *values; /**< Array of length num_signals (low 64 bits; X/Z bits are 0). */
	const uint8_t *flags;   /**< Array of length num_signals (bitmask of turbovcd_val_flags). */
} turbovcd_row_t;

/** Extract inclusive bit slice [hi:lo] from a 64-bit signal value. */
static inline uint64_t turbovcd_bits(uint64_t v, int hi, int lo)
{
	if (lo < 0 || hi < lo || lo >= 64) {
		return 0;
	}
	int width = hi - lo + 1;
	uint64_t shifted = v >> (unsigned)lo;
	if (width >= 64) {
		return shifted;
	}
	return shifted & ((1ULL << (unsigned)width) - 1ULL);
}

/* =========================================================================
 * Lifecycle & Loading
 * ========================================================================= */

/**
 * Open a VCD file via read-only mmap and parse its header definitions.
 * Returns NULL on failure and writes a human-readable message to err_buf (if non-NULL).
 */
TURBOVCD_API turbovcd_t *turbovcd_open(const char *path, char *err_buf, size_t err_cap);

/**
 * Open a VCD from an in-memory buffer (copied internally) and parse its header definitions.
 */
TURBOVCD_API turbovcd_t *turbovcd_parse_buffer(const char *data, size_t len, char *err_buf, size_t err_cap);

/**
 * Eagerly parse all signal transitions in the VCD body into memory.
 * Optional: random-access functions call this automatically when needed, whereas
 * turbovcd_iter_create() streams directly from mmap without calling this.
 */
TURBOVCD_API bool turbovcd_load_all(turbovcd_t *vcd, char *err_buf, size_t err_cap);

/** Close and release all resources (including mmap) for a VCD handle. Safe on NULL. */
TURBOVCD_API void turbovcd_close(turbovcd_t *vcd);

/* =========================================================================
 * Metadata
 * ========================================================================= */

TURBOVCD_API const char *turbovcd_timescale(const turbovcd_t *vcd);
TURBOVCD_API const char *turbovcd_date(const turbovcd_t *vcd);
TURBOVCD_API const char *turbovcd_version(const turbovcd_t *vcd);
TURBOVCD_API uint64_t turbovcd_start_time(turbovcd_t *vcd);
TURBOVCD_API uint64_t turbovcd_end_time(turbovcd_t *vcd);

/* =========================================================================
 * Signal Discovery & Lookup
 * ========================================================================= */

TURBOVCD_API size_t turbovcd_signal_count(const turbovcd_t *vcd);
TURBOVCD_API bool turbovcd_signal_get(const turbovcd_t *vcd, size_t idx, turbovcd_signal_t *out);

/**
 * Look up a signal by full name, unique suffix, or short leaf name.
 * preferred_scope may be NULL or "" when no scope preference is needed.
 */
TURBOVCD_API bool turbovcd_find_signal(const turbovcd_t *vcd,
                                       const char *name_or_path,
                                       const char *preferred_scope,
                                       turbovcd_signal_t *out);

/**
 * Filter signals by optional scope prefix and glob pattern (e.g. "*stall*").
 * Writes up to cap signal indices into out_indices and returns the total number of matches.
 * Pass out_indices=NULL, cap=0 to query the total match count.
 */
TURBOVCD_API size_t turbovcd_filter_signals(const turbovcd_t *vcd,
                                            const char *scope_filter,
                                            const char *glob_pattern,
                                            size_t *out_indices,
                                            size_t cap);

/* =========================================================================
 * Selective-Signal Clock-Edge Streaming Iterator (zero-copy mmap fast path)
 * ========================================================================= */

/**
 * Create a streaming clock-edge iterator subscribed to clk_sig_idx and sig_indices[0..num_signals-1].
 * edge_mode: "posedge" (default if NULL/empty), "negedge", or "both".
 * start_time: minimum timestamp to emit (0 = from beginning).
 * end_time: maximum timestamp to emit (0 = through end of file).
 * Returns NULL on invalid arguments.
 */
TURBOVCD_API turbovcd_iter_t *turbovcd_iter_create(turbovcd_t *vcd,
                                                   size_t clk_sig_idx,
                                                   const char *edge_mode,
                                                   const size_t *sig_indices,
                                                   size_t num_signals,
                                                   uint64_t start_time,
                                                   uint64_t end_time);

/**
 * Advance to the next matching clock edge and populate *out.
 * Returns true if a row was produced, or false at end of stream/window.
 */
TURBOVCD_API bool turbovcd_iter_next(turbovcd_iter_t *it, turbovcd_row_t *out);

/**
 * Return the raw VCD binary string for column col in the current row (useful for >64-bit
 * signals or exact X/Z bit inspection). Returns "" if unset or out of range.
 */
TURBOVCD_API const char *turbovcd_iter_raw_str(const turbovcd_iter_t *it, size_t col);

/** Destroy a streaming iterator. Safe on NULL. */
TURBOVCD_API void turbovcd_iter_destroy(turbovcd_iter_t *it);

/* =========================================================================
 * Random-Access Transitions, Point-in-Time Queries, Clocks & Stats
 * (lazily parses full VCD body on first call if not already loaded)
 * ========================================================================= */

TURBOVCD_API size_t turbovcd_transition_count(turbovcd_t *vcd, size_t sig_idx);
TURBOVCD_API bool turbovcd_transition_get(turbovcd_t *vcd, size_t sig_idx, size_t t_idx, turbovcd_transition_t *out);

/**
 * O(log N) point-in-time raw VCD value lookup at target_time.
 * Returns NULL if no transition occurred at or before target_time.
 * When out_since_time is non-NULL, receives the earliest timestamp the signal held this value.
 */
TURBOVCD_API const char *turbovcd_value_at(turbovcd_t *vcd, size_t sig_idx, uint64_t target_time,
                                           uint64_t *out_since_time);

TURBOVCD_API bool turbovcd_detect_clock(turbovcd_t *vcd, turbovcd_clock_info_t *out);
TURBOVCD_API bool turbovcd_analyze_clock(turbovcd_t *vcd, size_t clk_sig_idx, turbovcd_clock_info_t *out);

/**
 * Extract clock edge timestamps into out_times[0..cap-1] and return the total edge count.
 * Pass out_times=NULL, cap=0 to query the total count.
 */
TURBOVCD_API size_t turbovcd_clock_edges(turbovcd_t *vcd, size_t clk_sig_idx, const char *edge_mode,
                                         uint64_t *out_times, size_t cap);

/**
 * Compute toggle statistics for sig_idx. Pass clk_sig_idx == (size_t)-1 to auto-detect clock.
 */
TURBOVCD_API bool turbovcd_compute_stats(turbovcd_t *vcd, size_t sig_idx, size_t clk_sig_idx,
                                         turbovcd_stats_t *out);

/* =========================================================================
 * Value Formatting Helpers
 * ========================================================================= */

/** Format a raw VCD binary string (e.g. "b00110110" or "00110110") as hex ("0x36"). */
TURBOVCD_API bool turbovcd_format_hex(const char *raw_bin, char *buf, size_t cap);

/** Parse a clean 2-state <=64-bit raw VCD binary string into *out_val. Returns false on X/Z or >64 bits. */
TURBOVCD_API bool turbovcd_to_u64(const char *raw_bin, uint64_t *out_val);

#ifdef __cplusplus
}
#endif

#endif /* TURBOVCD_H */
