// Tested source file: src/plugins/verilog/vcd_compare_tool.cpp, src/plugins/verilog/vcd_parser.cpp

#include "plugins/verilog/vcd_compare_tool.h"
#include "plugins/verilog/vcd_label_manager.h"
#include "plugins/verilog/vcd_parser.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "test_watchdog.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace
{

void write_text_file(const fs::path &p, std::string_view content)
{
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	assert(ofs.is_open());
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	assert(ofs.good());
}

void test_identical_and_make_identical_summary(const fs::path &tmp_dir)
{
	const fs::path vcd_a = tmp_dir / "ident_a.vcd";
	const fs::path vcd_b = tmp_dir / "ident_b.vcd";

	const std::string body =
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$scope module uut $end\n"
		"$var reg 8 \" data $end\n"
		"$var wire 1 # valid $end\n"
		"$upscope $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\nb00000000 \"\n0#\n"
		"#5\n1!\nb00000101 \"\n1#\n"
		"#10\n0!\n"
		"#15\n1!\nb00001010 \"\n1#\n"
		"#20\n0!\n"
		"#25\n1!\nb00001111 \"\n0#\n";

	write_text_file(vcd_a, body);
	write_text_file(vcd_b, body);

	auto cmp = tools::vcd_compare_tool::quick_compare(vcd_a.string(), vcd_b.string(), "tb.uut");
	assert(cmp.ok);
	assert(cmp.identical);
	assert(cmp.common_signals == 2);
	assert(cmp.unique_a_signals == 0);
	assert(cmp.unique_b_signals == 0);
	assert(cmp.cycles_a == 3);
	assert(cmp.cycles_b == 3);
	assert(cmp.divergent_cycles == 0);
	assert(cmp.divergent_signals == 0);

	// Verify make_identical_summary matches quick_compare exactly
	verilog::vcd_parser parser;
	std::string err;
	assert(parser.parse_all(vcd_a.string(), err));
	auto fast = tools::vcd_compare_tool::make_identical_summary(parser, "tb.uut");
	assert(fast.ok == cmp.ok);
	assert(fast.identical == cmp.identical);
	assert(fast.common_signals == cmp.common_signals);
	assert(fast.cycles_a == cmp.cycles_a);
	assert(fast.cycles_b == cmp.cycles_b);
	assert(fast.divergent_cycles == 0);
	assert(fast.divergent_signals == 0);
}

void test_diverged_and_hex_normalization_and_dup_timestamps(const fs::path &tmp_dir)
{
	const fs::path vcd_a = tmp_dir / "div_a.vcd";
	const fs::path vcd_b = tmp_dir / "div_b.vcd";

	// Notice:
	// - tick 0 (#5): A has b0010 (with duplicate #5 overwrite), B has b10 -> same hex ("0x2")
	// - tick 1 (#15): A has b00001010, B has b00001011 -> diverges at tick 1 (1 signal)
	// - tick 2 (#25): A has valid=0, B has valid=1 -> both data (still differs) and valid differ (2 signals)
	// - tick 3 (#35): both converge to b00000000 and valid=0 -> not divergent on tick 3
	write_text_file(vcd_a,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$scope module uut $end\n"
		"$var reg 8 \" data $end\n"
		"$var wire 1 # valid $end\n"
		"$var wire 1 $ only_a $end\n"
		"$upscope $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\nb0000 \"\n0#\n0$\n"
		"#5\n1!\nb1111 \"\n#5\nb0010 \"\n1#\n"
		"#10\n0!\n"
		"#15\n1!\nb00001010 \"\n1#\n"
		"#20\n0!\n"
		"#25\n1!\n0#\n"
		"#30\n0!\n"
		"#35\n1!\nb00000000 \"\n0#\n");

	write_text_file(vcd_b,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$scope module uut $end\n"
		"$var reg 8 \" data $end\n"
		"$var wire 1 # valid $end\n"
		"$var wire 1 % only_b $end\n"
		"$upscope $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\nb0000 \"\n0#\n0%\n"
		"#5\n1!\nb10 \"\n1#\n"
		"#10\n0!\n"
		"#15\n1!\nb00001011 \"\n1#\n"
		"#20\n0!\n"
		"#25\n1!\n1#\n"
		"#30\n0!\n"
		"#35\n1!\nb00000000 \"\n0#\n");

	auto cmp = tools::vcd_compare_tool::quick_compare(vcd_a.string(), vcd_b.string(), "tb.uut");
	assert(cmp.ok);
	assert(!cmp.identical);
	assert(cmp.common_signals == 2);
	assert(cmp.unique_a_signals == 1);
	assert(cmp.unique_b_signals == 1);
	assert(cmp.cycles_a == 4);
	assert(cmp.cycles_b == 4);
	assert(cmp.first_divergent_tick == 1);
	assert(cmp.divergent_cycles == 2);
	assert(cmp.divergent_signals == 2);
}

void test_length_mismatch(const fs::path &tmp_dir)
{
	const fs::path vcd_a = tmp_dir / "len_a.vcd";
	const fs::path vcd_b = tmp_dir / "len_b.vcd";

	write_text_file(vcd_a,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$var reg 4 \" cnt $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\nb0000 \"\n"
		"#5\n1!\nb0001 \"\n"
		"#10\n0!\n"
		"#15\n1!\nb0010 \"\n");

	write_text_file(vcd_b,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$var reg 4 \" cnt $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\nb0000 \"\n"
		"#5\n1!\nb0001 \"\n");

	auto cmp = tools::vcd_compare_tool::quick_compare(vcd_a.string(), vcd_b.string(), "tb");
	assert(cmp.ok);
	assert(!cmp.identical);
	assert(cmp.cycles_a == 2);
	assert(cmp.cycles_b == 1);
	assert(cmp.divergent_cycles == 0);
	assert(cmp.divergent_signals == 0);
}

void test_large_waveform_streaming_performance(const fs::path &tmp_dir)
{
	// Generate two 50,000-cycle VCDs with 32 signals that diverge on a single late cycle
	const fs::path vcd_a = tmp_dir / "perf_a.vcd";
	const fs::path vcd_b = tmp_dir / "perf_b.vcd";

	constexpr size_t num_cycles = 50000;
	constexpr size_t num_signals = 32;

	std::string header = "$timescale 1ns $end\n$scope module tb $end\n$var wire 1 ! clk $end\n$scope module uut $end\n";
	for (size_t s = 0; s < num_signals; ++s) {
		char id = static_cast<char>('"' + s);
		header += std::format("$var reg 8 {} sig_{} $end\n", id, s);
	}
	header += "$upscope $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n";
	for (size_t s = 0; s < num_signals; ++s) {
		char id = static_cast<char>('"' + s);
		header += std::format("b00000000 {}\n", id);
	}

	std::string body_a = header;
	std::string body_b = header;
	body_a.reserve(header.size() + num_cycles * 40);
	body_b.reserve(header.size() + num_cycles * 40);

	for (size_t c = 0; c < num_cycles; ++c) {
		uint64_t t_rise = c * 10 + 5;
		uint64_t t_fall = c * 10 + 10;
		char sig_id = static_cast<char>('"' + (c % num_signals));
		unsigned val = static_cast<unsigned>(c & 0xFFU);
		std::string bits(8, '0');
		for (int b = 0; b < 8; ++b) {
			if ((val & (1U << (7 - b))) != 0U) {
				bits[static_cast<size_t>(b)] = '1';
			}
		}

		std::string chunk = std::format("#{}\n1!\nb{} {}\n#{}\n0!\n", t_rise, bits, sig_id, t_fall);
		body_a += chunk;
		if (c == 42000) {
			bits[7] = (bits[7] == '0') ? '1' : '0';
			body_b += std::format("#{}\n1!\nb{} {}\n#{}\n0!\n", t_rise, bits, sig_id, t_fall);
		} else {
			body_b += chunk;
		}
	}

	write_text_file(vcd_a, body_a);
	write_text_file(vcd_b, body_b);

	auto t0 = std::chrono::steady_clock::now();
	auto cmp = tools::vcd_compare_tool::quick_compare(vcd_a.string(), vcd_b.string(), "tb.uut");
	auto t1 = std::chrono::steady_clock::now();
	auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

	std::cout << std::format("[perf] 50k cycles x 32 signals parse+quick_compare: {} ms\n", elapsed_ms);

	assert(cmp.ok);
	assert(!cmp.identical);
	assert(cmp.common_signals == num_signals);
	assert(cmp.cycles_a == num_cycles);
	assert(cmp.cycles_b == num_cycles);
	assert(cmp.first_divergent_tick == 42000);
	assert(cmp.divergent_signals == 1);
	// Signal sig_(42000 % 32) diverges on cycle 42000 and is overwritten 32 cycles later at cycle 42032
	assert(cmp.divergent_cycles == 32);
	// Sanity bound: streaming compare + parse of two 50k-cycle VCDs should easily finish in < 3000 ms even under sanitizers
	assert(elapsed_ms < 3000);
}

void test_dumpvars_and_string_transitions(const fs::path &tmp_dir)
{
	// IEEE-1364 VCD with $dumpvars ... $end initial values, $comment ... $end,
	// $dumpall ... $end, and GTKWave/Verilator string value changes (s<str> <id>).
	const fs::path vcd_path = tmp_dir / "dumpvars.vcd";
	write_text_file(vcd_path,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$var wire 1 ! clk $end\n"
		"$var wire 1 \" tie_hi $end\n"
		"$var reg 4 # cnt $end\n"
		"$var string 0 $ state_str $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"$comment ignored 1! b1111 # $end\n"
		"#0\n"
		"$dumpvars\n"
		"0!\n"
		"1\"\n"
		"b0000 #\n"
		"sIDLE $\n"
		"$end\n"
		"#5\n"
		"1!\n"
		"b0001 #\n"
		"sRUN $\n"
		"#10\n"
		"$dumpall\n"
		"0!\n"
		"b0010 #\n"
		"$end\n");

	verilog::vcd_parser parser;
	std::string err;
	assert(parser.parse_all(vcd_path.string(), err));

	// Signals inside $dumpvars must be recorded at t=0
	const auto *clk_tr = parser.get_transitions("!");
	assert(clk_tr != nullptr && clk_tr->size() == 3);
	assert((*clk_tr)[0].timestamp == 0 && (*clk_tr)[0].value == "0");
	assert((*clk_tr)[1].timestamp == 5 && (*clk_tr)[1].value == "1");
	assert((*clk_tr)[2].timestamp == 10 && (*clk_tr)[2].value == "0");

	// Tie-off signal only present inside $dumpvars must not be lost
	const auto *tie_tr = parser.get_transitions("\"");
	assert(tie_tr != nullptr && tie_tr->size() == 1);
	assert((*tie_tr)[0].timestamp == 0 && (*tie_tr)[0].value == "1");

	// Vector signal inside $dumpvars and $dumpall must be recorded
	const auto *cnt_tr = parser.get_transitions("#");
	assert(cnt_tr != nullptr && cnt_tr->size() == 3);
	assert((*cnt_tr)[0].timestamp == 0 && (*cnt_tr)[0].value == "0000");
	assert((*cnt_tr)[1].timestamp == 5 && (*cnt_tr)[1].value == "0001");
	assert((*cnt_tr)[2].timestamp == 10 && (*cnt_tr)[2].value == "0010");

	// String transitions s<str> <id> must be parsed as (val, id) pairs
	const auto *str_tr = parser.get_transitions("$");
	assert(str_tr != nullptr && str_tr->size() == 2);
	assert((*str_tr)[0].timestamp == 0 && (*str_tr)[0].value == "IDLE");
	assert((*str_tr)[1].timestamp == 5 && (*str_tr)[1].value == "RUN");

	// MED-6: IEEE-1364 x/z left-extension in format_binary_as_hex
	assert(verilog::vcd_parser::format_binary_as_hex("x") == "0xx");
	assert(verilog::vcd_parser::format_binary_as_hex("z01") == "0xz");
	assert(verilog::vcd_parser::format_binary_as_hex("101") == "0x5");

	// MED-5: find_signal matches dot-delimited segments, not raw char prefix ("tb.alu1" vs "tb.alu16")
	const fs::path seg_vcd = tmp_dir / "seg_match.vcd";
	write_text_file(seg_vcd,
		"$timescale 1ns $end\n"
		"$scope module tb $end\n"
		"$scope module alu16 $end\n"
		"$scope module sub $end\n"
		"$var wire 1 ! out $end\n"
		"$upscope $end\n"
		"$upscope $end\n"
		"$var wire 1 \" out $end\n"
		"$upscope $end\n"
		"$enddefinitions $end\n"
		"#0\n0!\n1\"\n");
	verilog::vcd_parser seg_parser;
	assert(seg_parser.parse_all(seg_vcd.string(), err));
	const auto *picked = seg_parser.find_signal("out", "tb.alu1");
	assert(picked != nullptr && picked->full_name == "tb.out");
}

} // namespace

int main()
{
	test_watchdog::setup_watchdog();

	const fs::path tmp_dir = fs::temp_directory_path() / "turbostar_test_vcd_quick_compare";
	std::error_code ec;
	fs::remove_all(tmp_dir, ec);
	fs::create_directories(tmp_dir, ec);

	test_identical_and_make_identical_summary(tmp_dir);
	test_diverged_and_hex_normalization_and_dup_timestamps(tmp_dir);
	test_length_mismatch(tmp_dir);
	test_large_waveform_streaming_performance(tmp_dir);
	test_dumpvars_and_string_transitions(tmp_dir);

	fs::remove_all(tmp_dir, ec);
	std::cout << "All test_vcd_quick_compare tests passed!\n";
	return 0;
}
