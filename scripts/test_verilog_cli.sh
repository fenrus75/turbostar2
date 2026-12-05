#!/usr/bin/env bash
# End-to-end CLI smoke test for `turbostar-verilog` against `examples/vibe8086`.
# Exercises real external EDA tools (verilator, yosys, read_slang, sby, nextpnr-ice40)
# on a small module (`agi_mod`) with an isolated HOME so the repo stays completely clean.
#
# Usage:
#   ./scripts/test_verilog_cli.sh [path/to/turbostar-verilog] [module]

set -u

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${1:-${REPO_ROOT}/build/turbostar-verilog}"
MOD="${2:-agi_mod}"
EXAMPLE_DIR="${REPO_ROOT}/examples/vibe8086"

if [[ ! -x "${BIN}" ]]; then
	echo "ERROR: turbostar-verilog binary not found or not executable: ${BIN}" >&2
	echo "Build it first with: ninja -C build turbostar-verilog" >&2
	exit 1
fi
BIN="$(realpath "${BIN}")"

if [[ ! -d "${EXAMPLE_DIR}" ]]; then
	echo "ERROR: Example directory not found: ${EXAMPLE_DIR}" >&2
	exit 1
fi

# Create temp workspace under build/ (NOT /tmp) because TurboStar's systemd-run sandbox
# uses PrivateTmp=true, which hides /tmp paths from sandboxed child processes.
ORIG_HOME="${HOME}"
WORK_TMP="$(mktemp -d "${REPO_ROOT}/build/cli_smoke_tmp.XXXXXX")"
trap 'rm -rf "${WORK_TMP}"' EXIT

# Copy example workspace into temp dir so simulations/VCDs/annotations never dirty git
TEST_WS="${WORK_TMP}/vibe8086"
cp -a "${EXAMPLE_DIR}" "${TEST_WS}"

# Isolate HOME under WORK_TMP so caches/configs don't touch the user's ~/.cache/turbostar,
# while preserving PATH to any user-installed oss-cad-suite / ~/.local/bin tools.
for extra_bin in "${ORIG_HOME}/external/oss-cad-suite/bin" "${ORIG_HOME}/oss-cad-suite/bin" "/opt/oss-cad-suite/bin" "${ORIG_HOME}/.local/bin"; do
	if [[ -d "${extra_bin}" ]]; then
		export PATH="${extra_bin}:${PATH}"
	fi
done
export HOME="${WORK_TMP}/home"
mkdir -p "${HOME}"

PASS_COUNT=0
FAIL_COUNT=0
SKIP_COUNT=0
RESULTS=()

run_case() {
	local name="$1"
	local expect_regex="$2"
	shift 2

	local out_file="${WORK_TMP}/out_${PASS_COUNT}_${FAIL_COUNT}.log"
	local t0 t1 elapsed rc
	t0="$(date +%s%3N)"
	(cd "${TEST_WS}" && "${BIN}" "$@" >"${out_file}" 2>&1)
	rc=$?
	t1="$(date +%s%3N)"
	elapsed="$(( (t1 - t0) ))"

	if [[ ${rc} -ne 0 ]]; then
		FAIL_COUNT=$((FAIL_COUNT + 1))
		RESULTS+=("FAIL | ${name} (${elapsed}ms, rc=${rc})")
		echo "=== FAIL: ${name} (rc=${rc}) ==="
		echo "Command: ${BIN} $*"
		tail -n 40 "${out_file}"
		echo ""
		return 1
	fi

	if [[ -n "${expect_regex}" ]] && ! grep -Eq "${expect_regex}" "${out_file}"; then
		FAIL_COUNT=$((FAIL_COUNT + 1))
		RESULTS+=("FAIL | ${name} (${elapsed}ms, output mismatch)")
		echo "=== FAIL: ${name} (missing expected pattern: ${expect_regex}) ==="
		echo "Command: ${BIN} $*"
		tail -n 40 "${out_file}"
		echo ""
		return 1
	fi

	PASS_COUNT=$((PASS_COUNT + 1))
	RESULTS+=("PASS | ${name} (${elapsed}ms)")
	return 0
}

echo "Running turbostar-verilog CLI smoke suite"
echo "  Binary:    ${BIN}"
echo "  Workspace: ${TEST_WS} (copy of examples/vibe8086)"
echo "  Module:    ${MOD}"
echo ""

# 1. Config & toolchain inspection
run_case "tool-status"       "verilator|yosys"     tool-status
run_case "config"            "hx8k|ice40"          config
run_case "map"               "${MOD}"              map

# 2. Lint, synthesis, logic depth, dry-run timing update
run_case "compile --lint-only"  "PASSED"           compile --lint-only -m "${MOD}"
run_case "compile --synth-only" "PASSED"           compile --synth-only -m "${MOD}"
run_case "timing (logic depth)" "${MOD}"           timing -m "${MOD}"
run_case "timing --update --dry-run" "${MOD}"      timing -u -d -m "${MOD}"

# 3. Physical PnR timing on FPGA top module (fits pins.pcf I/O budget)
if command -v nextpnr-ice40 >/dev/null 2>&1; then
	run_case "timing --pnr --seeds 1 (top)" "MHz"  timing --pnr --seeds 1 -m top
else
	SKIP_COUNT=$((SKIP_COUNT + 1))
	RESULTS+=("SKIP | timing --pnr --seeds 1 (nextpnr-ice40 not found)")
fi

# 4. Simulation + VCD tools
run_case "sim"               "PASS|Passed|0 fail"  sim -m "${MOD}"

VCD_FILE="$(find "${TEST_WS}" -maxdepth 3 -name "*${MOD}*.vcd" 2>/dev/null | head -n 1)"
if [[ -n "${VCD_FILE}" && -f "${VCD_FILE}" ]]; then
	VCD_REL="${VCD_FILE#${TEST_WS}/}"
	run_case "vcd-info"      "Timescale|Signals"   vcd-info "${VCD_REL}"
	run_case "vcd-wave"      "clk|Cycle|Time"      vcd-wave "${VCD_REL}" -m "${MOD}" --cycles 5
	run_case "vcd-labels"    "."                   vcd-labels "${VCD_REL}"
	run_case "vcd-qualifier" "."                   vcd-qualifier "${VCD_REL}"
else
	SKIP_COUNT=$((SKIP_COUNT + 1))
	RESULTS+=("SKIP | vcd-* (no *${MOD}*.vcd generated)")
fi

# 5. Formal verification + mutation coverage (if sby is available)
if command -v sby >/dev/null 2>&1; then
	run_case "formal (prove/bmc/cover)" "PASS|passed" formal -m "${MOD}"
	run_case "formal --mode mutate"     "Formal Mutation Coverage" \
		formal --mode mutate --mutations 8 --include-submodules -m "${MOD}"
else
	SKIP_COUNT=$((SKIP_COUNT + 1))
	RESULTS+=("SKIP | formal / mutate (sby not found)")
fi

# 6. GridCAD scene export
GRIDCAD_OUT="${WORK_TMP}/${MOD}.gridcad.json"
run_case "gridcad-export"    "Exported|gridcad|written|${MOD}" gridcad-export "${MOD}" -o "${GRIDCAD_OUT}"
if [[ -s "${GRIDCAD_OUT}" ]]; then
	PASS_COUNT=$((PASS_COUNT + 1))
	RESULTS+=("PASS | gridcad-export output non-empty")
else
	FAIL_COUNT=$((FAIL_COUNT + 1))
	RESULTS+=("FAIL | gridcad-export output missing or empty")
fi

echo "=========================================="
echo "turbostar-verilog CLI Smoke Test Summary"
echo "=========================================="
for r in "${RESULTS[@]}"; do
	echo "  ${r}"
done
echo "------------------------------------------"
echo "Passed: ${PASS_COUNT}  Failed: ${FAIL_COUNT}  Skipped: ${SKIP_COUNT}"

if [[ ${FAIL_COUNT} -ne 0 ]]; then
	exit 1
fi
exit 0
