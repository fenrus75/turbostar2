// Tested source file: src/plugins/verilog/turbovcd_c.cpp, src/plugins/verilog/vcd_parser.cpp

#include "plugins/verilog/turbovcd.h"
#include "test_watchdog.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

constexpr const char *kSampleVcd =
    "$date\n"
    "  2026-12-10\n"
    "$end\n"
    "$version\n"
    "  TurboVCD Test 1.0\n"
    "$end\n"
    "$timescale 1ns $end\n"
    "$scope module tb $end\n"
    "$scope module dut $end\n"
    "$var wire 1 ! clk $end\n"
    "$var reg 16 \" pc [15:0] $end\n"
    "$var wire 1 # stall $end\n"
    "$var wire 8 !! extra_bus [7:0] $end\n"
    "$var wire 72 \"$ wide_bus [71:0] $end\n"
    "$var wire 1 % unsubscribed_noise $end\n"
    "$upscope $end\n"
    "$upscope $end\n"
    "$enddefinitions $end\n"
    "$dumpvars\n"
    "0!\n"
    "b0000000000000000 \"\n"
    "0#\n"
    "b00000000 !!\n"
    "b000000000000000000000000000000000000000000000000000000000000000000000000 \"$\n"
    "0%\n"
    "$end\n"
    "#5\n"
    "1!\n"
    "b0000000000010000 \"\n" // pc = 0x10 (appears AFTER clk edge at same #5!)
    "b10100101 !!\n"         // extra_bus = 0xA5 (2-char VCD ID)
    "1%\n"
    "#10\n"
    "0!\n"
    "1#\n"
    "0%\n"
    "#15\n"
    "b0000000000100110 \"\n" // pc = 0x26 (appears BEFORE clk edge at #15!)
    "1!\n"
    "b111100001111000011110000111100001111000011110000111100001111000011111010 \"$\n" // 72-bit wide
    "#20\n"
    "0!\n"
    "x#\n" // stall = X
    "#25\n"
    "1!\n"
    "b0000000000110000 \"\n" // pc = 0x30
    "#30\n"
    "0!\n";

void test_mmap_open_streaming_and_random_access(const fs::path &tmp_dir)
{
	const fs::path vcd_path = tmp_dir / "sample.vcd";
	{
		std::ofstream ofs(vcd_path, std::ios::binary | std::ios::trunc);
		assert(ofs.is_open());
		ofs << kSampleVcd;
	}

	char err[256]{};
	turbovcd_t *vcd = turbovcd_open(vcd_path.c_str(), err, sizeof(err));
	assert(vcd != nullptr);
	assert(std::strcmp(turbovcd_timescale(vcd), "1ns") == 0);
	assert(turbovcd_signal_count(vcd) == 6);

	// Signal lookup & scope filtering
	turbovcd_signal_t clk_sig{}, pc_sig{}, stall_sig{}, extra_sig{}, wide_sig{};
	assert(turbovcd_find_signal(vcd, "clk", "tb.dut", &clk_sig));
	assert(turbovcd_find_signal(vcd, "pc", "tb.dut", &pc_sig));
	assert(turbovcd_find_signal(vcd, "stall", "tb.dut", &stall_sig));
	assert(turbovcd_find_signal(vcd, "extra_bus", "tb.dut", &extra_sig));
	assert(turbovcd_find_signal(vcd, "wide_bus", "tb.dut", &wide_sig));
	assert(pc_sig.bit_width == 16);
	assert(wide_sig.bit_width == 72);

	size_t filt_idx[8]{};
	size_t n_filt = turbovcd_filter_signals(vcd, "tb.dut", "*bus*", filt_idx, 8);
	assert(n_filt == 2);

	// Selective-signal mmap streaming on posedge clk (WITHOUT calling turbovcd_load_all!)
	const size_t cols[4] = {pc_sig.index, stall_sig.index, extra_sig.index, wide_sig.index};
	turbovcd_iter_t *it = turbovcd_iter_create(vcd, clk_sig.index, "posedge", cols, 4, 0, 0);
	assert(it != nullptr);

	turbovcd_row_t row{};
	// Tick 0: t=5, pc=0x10 (same-timestamp order invariant), stall=0, extra_bus=0xA5
	assert(turbovcd_iter_next(it, &row));
	assert(row.tick == 0);
	assert(row.timestamp == 5);
	assert(row.edge == TURBOVCD_EDGE_POSEDGE);
	assert(row.values[0] == 0x10);
	assert(row.flags[0] == TURBOVCD_VAL_OK);
	assert(row.values[1] == 0);
	assert(row.values[2] == 0xA5);
	assert(turbovcd_bits(row.values[2], 7, 4) == 0xA);
	assert(turbovcd_bits(row.values[2], 3, 0) == 0x5);

	// Tick 1: t=15, pc=0x26, stall=1, wide_bus > 64 bits
	assert(turbovcd_iter_next(it, &row));
	assert(row.tick == 1);
	assert(row.timestamp == 15);
	assert(row.values[0] == 0x26);
	assert(row.values[1] == 1);
	assert((row.flags[3] & TURBOVCD_VAL_WIDE) != 0);
	assert(turbovcd_bits(row.values[3], 7, 0) == 0xFA);
	const char *wide_raw = turbovcd_iter_raw_str(it, 3);
	assert(std::strlen(wide_raw) == 72);

	// Tick 2: t=25, pc=0x30, stall=X
	assert(turbovcd_iter_next(it, &row));
	assert(row.tick == 2);
	assert(row.timestamp == 25);
	assert(row.values[0] == 0x30);
	assert((row.flags[1] & TURBOVCD_VAL_HAS_X) != 0);

	// End of stream
	assert(!turbovcd_iter_next(it, &row));
	turbovcd_iter_destroy(it);

	// Windowed streaming (start_time=10, end_time=20, edge="both") -> negedge@10, posedge@15, negedge@20
	turbovcd_iter_t *win_it = turbovcd_iter_create(vcd, clk_sig.index, "both", cols, 1, 10, 20);
	assert(win_it != nullptr);
	std::vector<uint64_t> win_ts;
	std::vector<uint8_t> win_edges;
	while (turbovcd_iter_next(win_it, &row)) {
		win_ts.push_back(row.timestamp);
		win_edges.push_back(row.edge);
	}
	turbovcd_iter_destroy(win_it);
	assert(win_ts == (std::vector<uint64_t>{10, 15, 20}));
	assert(win_edges == (std::vector<uint8_t>{TURBOVCD_EDGE_NEGEDGE, TURBOVCD_EDGE_POSEDGE, TURBOVCD_EDGE_NEGEDGE}));

	// Lazy random-access queries: value_at, detect_clock, clock_edges, stats, formatting helpers
	uint64_t since_t = 0;
	const char *val_at_18 = turbovcd_value_at(vcd, pc_sig.index, 18, &since_t);
	assert(val_at_18 != nullptr);
	assert(since_t == 15);
	uint64_t u64_val = 0;
	assert(turbovcd_to_u64(val_at_18, &u64_val));
	assert(u64_val == 0x26);
	char hex_buf[32]{};
	assert(turbovcd_format_hex(val_at_18, hex_buf, sizeof(hex_buf)));
	assert(std::strcmp(hex_buf, "0x0026") == 0);

	turbovcd_clock_info_t clk_info{};
	assert(turbovcd_detect_clock(vcd, &clk_info));
	assert(clk_info.signal_index == clk_sig.index);
	assert(clk_info.period == 10);
	assert(clk_info.posedge_count == 3);

	turbovcd_stats_t st{};
	assert(turbovcd_compute_stats(vcd, pc_sig.index, clk_sig.index, &st));
	assert(st.has_transitions);
	assert(st.toggle_count >= 2);

	assert(turbovcd_start_time(vcd) == 5);
	assert(turbovcd_end_time(vcd) == 30);

	turbovcd_close(vcd);
}

void test_buffer_open_and_error_handling()
{
	char err[128]{};
	assert(turbovcd_open("/nonexistent/turbovcd_missing.vcd", err, sizeof(err)) == nullptr);
	assert(err[0] != '\0');

	turbovcd_t *buf_vcd = turbovcd_parse_buffer(kSampleVcd, std::strlen(kSampleVcd), err, sizeof(err));
	assert(buf_vcd != nullptr);
	assert(turbovcd_signal_count(buf_vcd) == 6);
	turbovcd_close(buf_vcd);
}

} // namespace

int main()
{
	test_watchdog::setup_watchdog();

	const fs::path tmp_dir = fs::temp_directory_path() / "turbostar_test_turbovcd";
	std::error_code ec;
	fs::remove_all(tmp_dir, ec);
	fs::create_directories(tmp_dir, ec);

	test_mmap_open_streaming_and_random_access(tmp_dir);
	test_buffer_open_and_error_handling();

	fs::remove_all(tmp_dir, ec);
	std::cout << "All test_turbovcd tests passed!\n";
	return 0;
}
