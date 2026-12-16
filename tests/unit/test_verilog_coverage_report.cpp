// Tested source file: src/plugins/verilog/verilog_coverage_report.cpp
#include "plugins/verilog/verilog_coverage_report.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "test_watchdog.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;

int main()
{
	test_watchdog::setup_watchdog(30);

	fs::path tmp_root = fs::temp_directory_path() / ("test_verilog_cov_" + std::to_string(getpid()));
	fs::remove_all(tmp_root);
	fs::create_directories(tmp_root / "src");

	fs::path rtl_file = tmp_root / "src" / "mini_alu.sv";
	{
		std::ofstream out(rtl_file);
		out << "module mini_alu(\n"
		    << "    input logic clk,\n"
		    << "    input logic carry_in,\n"
		    << "    input logic unused_in,\n"
		    << "    output logic [7:0] y\n"
		    << ");\n"
		    << "    always_comb begin\n"
		    << "        if (carry_in) y = 8'h01;\n"
		    << "        else y = 8'h00;\n"
		    << "    end\n"
		    << "endmodule\n";
	}
	std::vector<std::string> rtl_files = {rtl_file.string()};

	// Test 1: Verilator 5.032 format (no 't' field; type encoded in 'page'; bare toggle 'o' without :0->1/:1->0)
	{
		fs::path dat_5032 = tmp_root / "cov_5032.dat";
		{
			std::ofstream out(dat_5032, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "8\x01" "n\x02" "9\x01" "page\x02" "v_line/mini_alu\x01" "o\x02" "block\x01" "S\x02" "8\x01" "h\x02" "tb.dut' 10\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "9\x01" "n\x02" "9\x01" "page\x02" "v_line/mini_alu\x01" "o\x02" "block\x01" "S\x02" "9\x01" "h\x02" "tb.dut' 0\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "3\x01" "n\x02" "1\x01" "page\x02" "v_toggle/mini_alu\x01" "o\x02" "carry_in\x01" "h\x02" "tb.dut' 4\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "4\x01" "n\x02" "1\x01" "page\x02" "v_toggle/mini_alu\x01" "o\x02" "unused_in\x01" "h\x02" "tb.dut' 0\n";
			// Testbench file entry must be filtered out
			out << "C '\x01" "f\x02" "tb/mini_alu_tb.sv\x01" "l\x02" "5\x01" "n\x02" "1\x01" "page\x02" "v_line/mini_alu_tb\x01" "o\x02" "block\x01" "S\x02" "5\x01" "h\x02" "tb' 0\n";
		}

		std::vector<fs::path> dats = {dat_5032};
		auto stats = verilog::verilog_coverage_report::parse_and_merge(tmp_root, rtl_files, dats);
		assert(stats.size() == 1);
		assert(stats[0].module_name == "mini_alu");
		assert(stats[0].total_lines == 2);
		assert(stats[0].covered_lines == 1);
		assert(stats[0].uncovered_ranges.size() == 1);
		assert(stats[0].uncovered_ranges[0].start_line == 9);
		assert(stats[0].untoggled_ports.size() == 1);
		assert(stats[0].untoggled_ports[0].port_name == "unused_in");
	}

	// Test 2: Verilator 5.048 format (explicit 't' field and :0->1 / :1->0 toggle suffixes)
	{
		fs::path dat_5048 = tmp_root / "cov_5048.dat";
		{
			std::ofstream out(dat_5048, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "8\x01" "n\x02" "9\x01" "t\x02" "line\x01" "page\x02" "v_line/mini_alu\x01" "o\x02" "block\x01" "S\x02" "8-9\x01" "h\x02" "tb.dut' 5\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "3\x01" "n\x02" "1\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/mini_alu\x01" "o\x02" "carry_in:0->1\x01" "h\x02" "tb.dut' 2\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "3\x01" "n\x02" "1\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/mini_alu\x01" "o\x02" "carry_in:1->0\x01" "h\x02" "tb.dut' 0\n";
		}

		std::vector<fs::path> dats = {dat_5048};
		auto stats = verilog::verilog_coverage_report::parse_and_merge(tmp_root, rtl_files, dats);
		assert(stats.size() == 1);
		assert(stats[0].total_lines == 2);
		assert(stats[0].covered_lines == 2);
		assert(stats[0].untoggled_ports.size() == 1);
		assert(stats[0].untoggled_ports[0].port_name == "carry_in");
		assert(!stats[0].untoggled_ports[0].never_rose);
		assert(stats[0].untoggled_ports[0].never_fell);
	}

	// Test 3: 0/0 instrumented lines must report N/A (not 100.0% / "All instrumented lines covered")
	{
		fs::path dat_empty_lines = tmp_root / "cov_toggle_only.dat";
		{
			std::ofstream out(dat_empty_lines, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "f\x02" "src/mini_alu.sv\x01" "l\x02" "3\x01" "n\x02" "1\x01" "page\x02" "v_toggle/mini_alu\x01" "o\x02" "carry_in\x01" "h\x02" "tb.dut' 2\n";
		}
		std::vector<fs::path> dats = {dat_empty_lines};
		auto stats = verilog::verilog_coverage_report::parse_and_merge(tmp_root, rtl_files, dats);
		assert(stats.size() == 1);
		assert(stats[0].total_lines == 0);
		std::string summary = verilog::verilog_coverage_report::format_summary_markdown(stats, 1, false);
		assert(summary.find("N/A (0/0)") != std::string::npos);
		assert(summary.find("100.0%") == std::string::npos);
		std::string detail = verilog::verilog_coverage_report::format_detailed_markdown(stats, 1);
		assert(detail.find("All instrumented lines covered") == std::string::npos);
	}

	// Test 4: Delta state preserves per-module history across interleaved runs (alu8 -> decode_mod -> alu8)
	{
		fs::path state_path = tmp_root / "verilog_coverage_last.json";

		verilog::module_coverage_stats alu_run1;
		alu_run1.module_name = "alu8";
		alu_run1.total_lines = 100;
		alu_run1.covered_lines = 60;
		alu_run1.coverage_pct = 60.0;
		std::vector<verilog::module_coverage_stats> s1 = {alu_run1};
		verilog::verilog_coverage_report::apply_and_save_deltas(state_path, s1);
		assert(!s1[0].has_prev_pct);

		verilog::module_coverage_stats dec_run;
		dec_run.module_name = "decode_mod";
		dec_run.total_lines = 100;
		dec_run.covered_lines = 50;
		dec_run.coverage_pct = 50.0;
		std::vector<verilog::module_coverage_stats> s2 = {dec_run};
		verilog::verilog_coverage_report::apply_and_save_deltas(state_path, s2);
		assert(!s2[0].has_prev_pct);

		verilog::module_coverage_stats alu_run2 = alu_run1;
		alu_run2.covered_lines = 95;
		alu_run2.coverage_pct = 95.0;
		std::vector<verilog::module_coverage_stats> s3 = {alu_run2};
		verilog::verilog_coverage_report::apply_and_save_deltas(state_path, s3);
		assert(s3[0].has_prev_pct);
		assert(s3[0].prev_pct == 60.0);
	}

	// Test 5: Formal file discovery (excluded from synthesizable RTL) & formal coverpoint parsing
	{
		fs::create_directories(tmp_root / "formal");
		fs::path formal_file = tmp_root / "formal" / "mini_alu_props.sv";
		{
			std::ofstream out(formal_file);
			out << "module mini_alu_props(input logic clk, input logic carry_in);\n"
			    << "    always_ff @(posedge clk) begin\n"
			    << "        cover (carry_in == 1'b1);\n"
			    << "        cover (carry_in == 1'b0);\n"
			    << "    end\n"
			    << "endmodule\n";
		}

		// find_synthesizable_files must exclude formal/ while find_formal_files discovers it
		auto synth_files = verilog::verilog_module_scanner::find_synthesizable_files(tmp_root);
		for (const auto &sf : synth_files) {
			assert(sf.find("mini_alu_props.sv") == std::string::npos);
		}
		auto formal_files = verilog::verilog_module_scanner::find_formal_files(tmp_root);
		assert(formal_files.size() == 1);
		assert(formal_files[0].find("mini_alu_props.sv") != std::string::npos);

		fs::path dat_user = tmp_root / "cov_user.dat";
		{
			std::ofstream out(dat_user, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "f\x02" "formal/mini_alu_props.sv\x01" "l\x02" "3\x01" "n\x02" "9\x01" "t\x02" "user\x01" "page\x02" "v_user/mini_alu_props\x01" "o\x02" "cover\x01" "h\x02" "tb.dut.u_props' 7\n";
			out << "C '\x01" "f\x02" "formal/mini_alu_props.sv\x01" "l\x02" "4\x01" "n\x02" "9\x01" "page\x02" "v_user/mini_alu_props\x01" "o\x02" "cover\x01" "h\x02" "tb.dut.u_props' 0\n";
		}
		std::vector<fs::path> dats = {dat_user};
		auto covers = verilog::verilog_coverage_report::parse_formal_coverpoints(tmp_root, formal_files, dats);
		assert(covers.size() == 2);
		assert(covers[0].line == 3 && covers[0].hits == 7);
		assert(covers[1].line == 4 && covers[1].hits == 0);

		std::vector<verilog::module_coverage_stats> empty_stats;
		std::string summary = verilog::verilog_coverage_report::format_summary_markdown(empty_stats, 1, false, covers);
		assert(summary.find("1/2 hit (1 unhit)") != std::string::npos);
		std::string detail = verilog::verilog_coverage_report::format_detailed_markdown(empty_stats, 1, covers);
		assert(detail.find("Formal Coverpoints (1/2 hit)") != std::string::npos);
		assert(detail.find("HIT (7x)") != std::string::npos);
		assert(detail.find("MISSED (0x)") != std::string::npos);
	}

	// 6. Toggle-activity parsing, bus aggregation, Yosys synth.json fanout weighting, and RTL snippet column
	{
		fs::path rtl_tog = tmp_root / "src" / "tog_alu.sv";
		{
			std::ofstream out(rtl_tog);
			out << "module tog_alu(\n"
			    << "  input  logic       clk,\n"
			    << "  input  logic       rst,\n"
			    << "  input  logic [3:0] in1,\n"
			    << "  input  logic [3:0] addr\n"
			    << ");\n"
			    << "endmodule\n";
		}
		fs::path synth_dir = tmp_root / "synth_cache";
		fs::create_directories(synth_dir);
		{
			// Synthetic Yosys JSON where in1 bit 0 drives 4 cell inputs (fanout = 4)
			std::ofstream out(synth_dir / "compile_tog_alu_synth.json");
			out << R"JSON({
  "modules": {
    "tog_alu": {
      "netnames": {
        "in1": { "bits": [10, 11, 12, 13] }
      },
      "cells": {
        "c1": { "port_directions": {"A": "input"}, "connections": {"A": [10]} },
        "c2": { "port_directions": {"A": "input"}, "connections": {"A": [10]} },
        "c3": { "port_directions": {"A": "input"}, "connections": {"A": [10]} },
        "c4": { "port_directions": {"A": "input"}, "connections": {"A": [10]} }
      }
    }
  }
})JSON";
		}
		fs::path dat_tog = tmp_root / "cov_tog.dat";
		{
			std::ofstream out(dat_tog, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			// clk: 100 rises + 100 falls = 200 toggles -> 100 cycles (excluded from hot signals)
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "2\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "clk:0->1' 100\n";
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "2\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "clk:1->0' 100\n";
			// rst: excluded from hot signals
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "3\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "rst:0->1' 1\n";
			// in1[3:0]: uniform 50 toggles per bit (total 200, 2.0 tog/cyc, alpha=0.50, fanout=4 -> weighted=8.0)
			for (int b = 0; b < 4; ++b) {
				out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "4\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "in1[" << b << "]:0->1' 25\n";
				out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "4\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "in1[" << b << "]:1->0' 25\n";
			}
			// addr[3:0]: LSB-heavy (bits 0,1 = 40 toggles each; bits 2,3 = 2 toggles each)
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "addr[0]:0->1' 40\n";
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "addr[1]:0->1' 40\n";
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "addr[2]:0->1' 2\n";
			out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "addr[3]:0->1' 2\n";
			// 2D packed array fifo_data[7:0][7:0] (64 bits, 10 toggles per bit -> 640 total, 6.4 tog/cyc, alpha=0.10)
			for (int i = 0; i < 8; ++i) {
				for (int j = 0; j < 8; ++j) {
					out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "fifo_data[" << i << "][" << j << "]:0->1' 5\n";
					out << "C '\x01" "f\x02" "src/tog_alu.sv\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu\x01" "o\x02" "fifo_data[" << i << "][" << j << "]:1->0' 5\n";
				}
			}
		}

		std::vector<std::string> tog_rtl = {rtl_tog.string()};
		std::vector<fs::path> tog_dats = {dat_tog};
		auto tstats = verilog::verilog_coverage_report::parse_and_merge_toggles(tmp_root, tog_rtl, tog_dats, synth_dir);
		assert(tstats.size() == 1);
		assert(tstats[0].module_name == "tog_alu");
		assert(std::abs(tstats[0].cycles - 100.0) < 1e-6);
		assert(tstats[0].has_synth_fanout);
		assert(tstats[0].signals.size() == 3); // clk and rst excluded
		assert(tstats[0].signals[0].signal_name == "in1");
		assert(tstats[0].signals[0].fanout == 4);
		assert(tstats[0].signals[0].hot_bits_profile == "4/4 uniform");
		assert(tstats[0].signals[0].rtl_snippet == "input logic [3:0] in1,");
		assert(tstats[0].signals[1].signal_name == "fifo_data");
		assert(tstats[0].signals[1].width == 64);
		assert(std::abs(tstats[0].signals[1].avg_alpha - 0.10) < 1e-6);
		assert(tstats[0].signals[2].signal_name == "addr");
		assert(tstats[0].signals[2].hot_bits_profile == "4/4 LSB-heavy");

		std::string tsum = verilog::verilog_coverage_report::format_toggle_summary_markdown(tstats, 1, true);
		assert(tsum.find("Switching Activity / Toggle Proxy") != std::string::npos);
		assert(tsum.find("fanout-weighted via cached synth.json") != std::string::npos);
		assert(tsum.find("system://verilog/toggles.md") != std::string::npos);

		std::string tdet = verilog::verilog_coverage_report::format_toggle_detailed_markdown(tstats, 1);
		assert(tdet.find("| Signal | Width | Avg α | Tog/cyc | Fanout | Weighted | Hot Bits | Decl | RTL |") != std::string::npos);
		assert(tdet.find("`input logic [3:0] in1,`") != std::string::npos);
		assert(tdet.find("4/4 LSB-heavy") != std::string::npos);
	}

	// 7. Gate-level toggle parsing (Yosys gate_synth.json + Verilator coverage.dat) & hot RTL line attribution
	{
		fs::path gate_v = tmp_root / "gate_netlist.v";
		fs::path gate_json = tmp_root / "gate_synth.json";
		fs::path gate_dat = tmp_root / "gate_cov.dat";
		{
			std::ofstream out(gate_json);
			out << R"JSON({
  "modules": {
    "tog_alu$top.u_alu": {
      "attributes": { "src": "src/tog_alu.sv:1.1-7.10" },
      "netnames": {
        "_00_": { "bits": [20] },
        "in1": { "bits": [20], "attributes": { "src": "src/tog_alu.sv:4.3-4.24" } },
        "_01_": { "bits": [21] }
      },
      "cells": {
        "lut0": {
          "type": "$lut",
          "port_directions": { "A": "input", "Y": "output" },
          "connections": { "A": [10], "Y": [20] }
        },
        "dff0": {
          "type": "$_SDFF_PP0_",
          "attributes": { "src": "src/tog_alu.sv:5.3-5.25" },
          "port_directions": { "C": "input", "D": "input", "Q": "output" },
          "connections": { "C": [1], "D": [20], "Q": [21] }
        },
        "sink1": {
          "type": "$lut",
          "attributes": { "src": "src/tog_alu.sv:4.3-4.24" },
          "port_directions": { "A": "input", "Y": "output" },
          "connections": { "A": [20], "Y": [22] }
        }
      }
    }
  }
})JSON";
		}
		{
			std::ofstream out(gate_dat, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			// clk: 200 toggles -> 100 cycles
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "clk:0->1' 100\n";
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "5\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "clk:1->0' 100\n";
			// _00_ (comb LUT output, fanout=2): 80 toggles -> 0.80 tog/cyc, weighted 1.60
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "10\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "_00_:0->1' 40\n";
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "10\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "_00_:1->0' 40\n";
			// _01_ (FF output, fanout=1): 20 toggles -> 0.20 tog/cyc, weighted 0.20
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "11\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "_01_:0->1' 10\n";
			out << "C '\x01" "f\x02" "gate_netlist.v\x01" "l\x02" "11\x01" "t\x02" "toggle\x01" "page\x02" "v_toggle/tog_alu__024top__02eu_alu\x01" "o\x02" "_01_:1->0' 10\n";
		}

		std::vector<fs::path> gdats = {gate_dat};
		auto gstats = verilog::verilog_coverage_report::parse_and_merge_gate_toggles(tmp_root, gate_v, gate_json, gdats);
		assert(gstats.size() == 1);
		assert(gstats[0].module_name == "tog_alu");
		assert(gstats[0].comb_cells == 2 && gstats[0].ff_cells == 1);
		assert(std::abs(gstats[0].comb_tog_per_cyc - 0.80) < 1e-6);
		assert(std::abs(gstats[0].ff_tog_per_cyc - 0.20) < 1e-6);
		assert(std::abs(gstats[0].weighted_tog_per_cyc - 1.80) < 1e-6);
		assert(!gstats[0].hot_lines.empty());
		assert(gstats[0].hot_lines[0].line == 4);
		assert(gstats[0].hot_lines[0].rtl_snippet == "input logic [3:0] in1,");

		std::string gsum = verilog::verilog_coverage_report::format_gate_toggle_summary_markdown(gstats, 1, 2, 1, "LUT4/DFF", true);
		assert(gsum.find("Gate-Level Switching Activity / Power Judgment (LUT4/DFF, 1/2 testbenches, 1 skipped due to internal probes)") != std::string::npos);
		assert(gsum.find("1.80 weighted tog/cyc") != std::string::npos);
		assert(gsum.find("system://verilog/gate_toggles.md") != std::string::npos);

		std::string gdet = verilog::verilog_coverage_report::format_gate_toggle_detailed_markdown(gstats, 1, 2, 1, "LUT4/DFF");
		assert(gdet.find("`src/tog_alu.sv:4`") != std::string::npos);
		assert(gdet.find("`input logic [3:0] in1,`") != std::string::npos);
	}

	// 8. SystemVerilog covergroup / coverpoint / cross parsing, multi-TB merging, and formatting
	{
		fs::path cg_dat1 = tmp_root / "cg_tb1.dat";
		fs::path cg_dat2 = tmp_root / "cg_tb2.dat";
		{
			std::ofstream out(cg_dat1, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "12\x01" "B\x02" "add\x01" "h\x02" "tb.cg_alu.cp_op.add' 3\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "12\x01" "B\x02" "sub\x01" "h\x02" "tb.cg_alu.cp_op.sub' 0\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "14\x01" "B\x02" "<add,zero>\x01" "C\x02" "1\x01" "h\x02" "tb.cg_alu.op_x_zero.<add,zero>' 1\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "14\x01" "B\x02" "<sub,zero>\x01" "C\x02" "1\x01" "h\x02" "tb.cg_alu.op_x_zero.<sub,zero>' 0\n";
		}
		{
			std::ofstream out(cg_dat2, std::ios::binary);
			out << "# SystemC::Coverage-3\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "12\x01" "B\x02" "add\x01" "h\x02" "tb.cg_alu.cp_op.add' 2\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "12\x01" "B\x02" "sub\x01" "h\x02" "tb.cg_alu.cp_op.sub' 4\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "14\x01" "B\x02" "<add,zero>\x01" "C\x02" "1\x01" "h\x02" "tb.cg_alu.op_x_zero.<add,zero>' 0\n";
			out << "C '\x01" "t\x02" "covergroup\x01" "page\x02" "v_covergroup/tb.cg_alu\x01" "f\x02" "tb/alu_tb.sv\x01" "l\x02" "14\x01" "B\x02" "<sub,zero>\x01" "C\x02" "1\x01" "h\x02" "tb.cg_alu.op_x_zero.<sub,zero>' 0\n";
		}
		std::vector<fs::path> cg_dats = {cg_dat1, cg_dat2};
		auto cgs = verilog::verilog_coverage_report::parse_covergroups(tmp_root, cg_dats);
		assert(cgs.size() == 1);
		assert(cgs[0].covergroup_name == "tb.cg_alu");
		assert(cgs[0].hit_bins == 3 && cgs[0].total_bins == 4);
		assert(cgs[0].coverpoints.size() == 2);

		std::string cg_sum = verilog::verilog_coverage_report::format_summary_markdown({}, 2, false, {}, cgs);
		assert(cg_sum.find("Functional Coverage (Covergroups)") != std::string::npos);
		assert(cg_sum.find("`cp_op`") != std::string::npos);
		assert(cg_sum.find("100.0% (2/2)") != std::string::npos);
		assert(cg_sum.find("`op_x_zero` (cross)") != std::string::npos);
		assert(cg_sum.find("`<sub,zero>`") != std::string::npos);
		assert(cg_sum.find("**75.0% (3/4)**") != std::string::npos);

		std::string cg_det = verilog::verilog_coverage_report::format_detailed_markdown({}, 2, {}, cgs);
		assert(cg_det.find("## Functional Coverage — Covergroups (75.0%, 3/4 bins hit)") != std::string::npos);
		assert(cg_det.find("HIT (5x)") != std::string::npos);
		assert(cg_det.find("MISSED (0x)") != std::string::npos);

		// Verify fpga_project_settings::format_summary annotates Verilator covergroup support
		verilog::fpga_target_config fcfg;
		verilog::fpga_system_tools ftools;
		ftools.verilator_path = "/usr/bin/verilator";
		ftools.verilator_version = "Verilator 5.055";
		ftools.verilator_has_covergroups = true;
		std::string fsum = verilog::fpga_project_settings::format_summary(fcfg, ftools, {});
		assert(fsum.find("*(supports covergroups)*") != std::string::npos);
	}

	fs::remove_all(tmp_root);
	std::cout << "test_verilog_coverage_report passed!\n";
	return 0;
}
