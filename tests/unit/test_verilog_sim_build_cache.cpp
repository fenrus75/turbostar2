// Tested source file: src/plugins/verilog/verilog_sim_build_cache.cpp, src/project_manager.cpp
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "mapped_file.h"
#include "project_manager.h"
#include "test_watchdog.h"

#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace fs = std::filesystem;

static void write_text(const fs::path &p, const std::string &s)
{
	fs::create_directories(p.parent_path());
	std::ofstream out(p, std::ios::binary | std::ios::trunc);
	out << s;
}

static void test_signature_and_cache()
{
	fs::path tmp = fs::temp_directory_path() / ("test_sim_cache_" + std::to_string(getpid()));
	fs::remove_all(tmp);
	fs::create_directories(tmp / "src");
	fs::create_directories(tmp / "tb");

	fs::path alu = tmp / "src" / "alu.sv";
	fs::path cpu = tmp / "src" / "cpu.sv";
	fs::path tb = tmp / "tb" / "tb_alu.sv";
	write_text(alu, "module alu(input logic a, output logic b); assign b = a; endmodule\n");
	write_text(cpu, "module cpu(input logic a, output logic b); alu u0(.a(a), .b(b)); endmodule\n");
	write_text(tb, "module tb_alu; logic a, b; alu dut(.a(a), .b(b)); endmodule\n");

	std::vector<std::string> rtl = {alu.string(), cpu.string()};
	auto scoped = verilog::verilog_sim_build_cache::collect_tb_sources(tb.string(), rtl, {});
	// tb_alu only instantiates alu, so cpu.sv must NOT be included
	bool has_alu = false;
	bool has_cpu = false;
	for (const auto &s : scoped) {
		if (s.find("alu.sv") != std::string::npos) has_alu = true;
		if (s.find("cpu.sv") != std::string::npos) has_cpu = true;
	}
	assert(has_alu);
	assert(!has_cpu);

	std::string sig1 = verilog::verilog_sim_build_cache::compute_build_signature(scoped, "tb_alu", false, false);
	std::string sig_cov = verilog::verilog_sim_build_cache::compute_build_signature(scoped, "tb_alu", true, false);
	assert(!sig1.empty());
	assert(sig1 != sig_cov);

	fs::path mdir = tmp / "mdir";
	fs::path bin = mdir / "Vtb_alu";
	write_text(bin, "fake-elf");
	assert(!verilog::verilog_sim_build_cache::is_build_up_to_date(mdir, bin, sig1));

	verilog::verilog_sim_build_cache::write_build_signature(mdir, sig1);
	assert(verilog::verilog_sim_build_cache::is_build_up_to_date(mdir, bin, sig1));
	assert(!verilog::verilog_sim_build_cache::is_build_up_to_date(mdir, bin, sig_cov));

	// Editing alu.sv changes size/mtime -> signature invalidates
	write_text(alu, "module alu(input logic a, output logic b); assign b = ~a; /* edited */ endmodule\n");
	std::string sig2 = verilog::verilog_sim_build_cache::compute_build_signature(scoped, "tb_alu", false, false);
	assert(sig2 != sig1);
	assert(!verilog::verilog_sim_build_cache::is_build_up_to_date(mdir, bin, sig2));

	// Testbench instantiating both `cpu dut` AND helper `bram mem` must include BOTH files
	fs::path bram = tmp / "src" / "ram.sv";
	fs::path tb_cpu = tmp / "tb" / "tb_cpu.sv";
	write_text(bram, "module initialized_bram(input logic a, output logic b); assign b = a; endmodule\n");
	write_text(tb_cpu, "module tb_cpu; logic a, b, c; cpu dut(.a(a), .b(b)); initialized_bram mem(.a(b), .b(c)); endmodule\n");
	std::vector<std::string> rtl_with_bram = {alu.string(), cpu.string(), bram.string()};
	auto cpu_scoped = verilog::verilog_sim_build_cache::collect_tb_sources(tb_cpu.string(), rtl_with_bram, {});
	bool has_bram = false;
	bool has_cpu_mod = false;
	for (const auto &s : cpu_scoped) {
		if (s.find("ram.sv") != std::string::npos) has_bram = true;
		if (s.find("cpu.sv") != std::string::npos) has_cpu_mod = true;
	}
	assert(has_bram);
	assert(has_cpu_mod);

	// `include header edits must invalidate the build signature
	fs::path hdr = tmp / "src" / "defs.svh";
	write_text(hdr, "`define VAL 1'b0\n");
	write_text(alu, "`include \"defs.svh\"\nmodule alu(input logic a, output logic b); assign b = `VAL; endmodule\n");
	std::string sig_h1 = verilog::verilog_sim_build_cache::compute_build_signature(scoped, "tb_alu", false, false);
	write_text(hdr, "`define VAL 1'b1 // changed\n");
	std::string sig_h2 = verilog::verilog_sim_build_cache::compute_build_signature(scoped, "tb_alu", false, false);
	assert(sig_h1 != sig_h2);

	fs::remove_all(tmp);
}

static void test_aot_session_gate_and_listener()
{
	auto &cache = verilog::verilog_sim_build_cache::get_instance();
	cache.reset_session_for_testing();
	assert(!cache.is_aot_session_active());

	// CLI mode must never activate AOT background pre-compilation
	verilog::fpga_project_settings::set_cli_mode(true);
	cache.record_simulation_session("/tmp/fake_proj", false, true);
	assert(!cache.is_aot_session_active());

	// Interactive/MCP mode activates AOT after first simulate call
	verilog::fpga_project_settings::set_cli_mode(false);
	cache.record_simulation_session("/tmp/fake_proj", false, true);
	assert(cache.is_aot_session_active());

	// project_manager file-change listener registration & fan-out
	std::atomic<int> hits{0};
	uint64_t lid = project_manager::get_instance().register_file_change_listener([&](const std::string &p) {
		if (p.find("alu.sv") != std::string::npos) {
			hits.fetch_add(1);
		}
	});
	project_manager::get_instance().notify_file_changed("/tmp/fake_proj/src/alu.sv");
	assert(hits.load() == 1);
	project_manager::get_instance().unregister_file_change_listener(lid);
	project_manager::get_instance().notify_file_changed("/tmp/fake_proj/src/alu.sv");
	assert(hits.load() == 1);

	cache.shutdown();
	assert(!cache.is_aot_session_active());
}

static void test_immediate_binary_invalidation_on_edit()
{
	fs::path tmp = fs::temp_directory_path() / ("test_sim_inval_" + std::to_string(getpid()));
	fs::remove_all(tmp);
	fs::create_directories(tmp / "src");
	fs::create_directories(tmp / "tb");

	fs::path alu = tmp / "src" / "alu.sv";
	fs::path tb = tmp / "tb" / "tb_alu.sv";
	write_text(alu, "module alu(input logic a, output logic b); assign b = a; endmodule\n");
	write_text(tb, "module tb_alu; logic a, b; alu dut(.a(a), .b(b)); endmodule\n");

	std::string out_path, err;
	verilog::testbench_entry entry;
	entry.testbench = "tb/tb_alu.sv";
	entry.modules = {"alu"};
	entry.level = "quick";
	std::vector<verilog::testbench_entry> entries = {entry};
	assert(verilog::fpga_project_settings::save_testbenches(tmp.string(), entries, out_path, err));

	fs::path mdir = verilog::verilog_sim_build_cache::compute_mdir_path(tmp, "tb/tb_alu.sv", "tb_alu", 0, false, true);
	fs::path sim_bin = mdir / "Vtb_alu";
	write_text(sim_bin, "old-binary");
	verilog::verilog_sim_build_cache::write_build_signature(mdir, "old-sig");
	assert(fs::exists(sim_bin));

	auto &cache = verilog::verilog_sim_build_cache::get_instance();
	cache.reset_session_for_testing();
	verilog::fpga_project_settings::set_cli_mode(false);
	cache.record_simulation_session(tmp.string(), false, true);

	// File modification notification must asynchronously delete the outdated executable and signature
	// on the background worker thread without blocking the caller thread.
	cache.on_file_changed(alu.string());
	for (int i = 0; i < 200 && (fs::exists(sim_bin) || fs::exists(mdir / ".turbostar_build.sig")); ++i) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	assert(!fs::exists(sim_bin));
	assert(!fs::exists(mdir / ".turbostar_build.sig"));

	// Intermediate artifact pruning must remove *.gch / *.o / *.a / *.cpp while keeping V<top>, sig, and coverage.dat
	write_text(sim_bin, "elf");
	verilog::verilog_sim_build_cache::write_build_signature(mdir, "sig-keep");
	write_text(mdir / "coverage.dat", "cov");
	write_text(mdir / "Vtb_alu__pch.h.fast.gch", "huge-pch");
	write_text(mdir / "Vtb_alu__pch.h.slow.gch", "huge-pch");
	write_text(mdir / "Vtb_alu___024root__0.o", "obj");
	write_text(mdir / "Vtb_alu__ALL.a", "archive");
	verilog::verilog_sim_build_cache::prune_intermediate_mdir_artifacts(mdir, sim_bin);
	assert(fs::exists(sim_bin));
	assert(fs::exists(mdir / ".turbostar_build.sig"));
	assert(fs::exists(mdir / "coverage.dat"));
	assert(!fs::exists(mdir / "Vtb_alu__pch.h.fast.gch"));
	assert(!fs::exists(mdir / "Vtb_alu__pch.h.slow.gch"));
	assert(!fs::exists(mdir / "Vtb_alu___024root__0.o"));
	assert(!fs::exists(mdir / "Vtb_alu__ALL.a"));

	// Verify EDA concurrency permit acquires and releases cleanly
	{
		verilog::verilog_sim_build_cache::scoped_eda_permit p1(cache);
		verilog::verilog_sim_build_cache::scoped_eda_permit p2(cache);
	}

	cache.shutdown();
	fs::remove_all(tmp);
}

static void test_timing_comment_does_not_invalidate_build_or_vcd()
{
	fs::path tmp = fs::temp_directory_path() / ("test_timing_comment_cache_" + std::to_string(getpid()));
	fs::remove_all(tmp);
	fs::create_directories(tmp / "src");
	fs::create_directories(tmp / "wave");

	fs::path sv = tmp / "src" / "alu.sv";
	fs::path vcd = tmp / "wave" / "dump_alu.vcd";
	write_text(sv, "module alu (\n    input logic clk,\n    input logic [7:0] a,\n    output logic [7:0] y\n);\n    assign y = a;\nendmodule\n");
	write_text(vcd, "$timescale 1ns $end\n$enddefinitions $end\n#0\n");

	std::vector<std::string> srcs = {sv.string()};
	std::string sig_before = verilog::verilog_sim_build_cache::compute_build_signature(srcs, "alu", false, false);

	// Adding `// [timing: ...]` annotations must NOT change the build signature
	write_text(sv, "module alu (\n    input logic clk,       // [timing: clock]\n    input logic [7:0] a,   // [timing: 0 -> Reg]\n    output logic [7:0] y   // [timing: 4 <- Reg]\n);\n    assign y = a;\nendmodule\n");
	mapped_file::notify_changed(sv.string());

	// Bump sv mtime ahead of vcd and record comment-only edit -> no Stale VCD warning
	auto vcd_t = fs::last_write_time(vcd);
	fs::last_write_time(sv, vcd_t + std::chrono::seconds(2));
	verilog::vcd_parser_cache::record_comment_only_edit(sv.string());

	std::string sig_after_timing = verilog::verilog_sim_build_cache::compute_build_signature(srcs, "alu", false, false);
	assert(sig_before == sig_after_timing);
	assert(verilog::vcd_parser_cache::check_stale_rtl_warning(vcd.string()).empty());

	// A real RTL edit (and newer mtime) MUST change signature AND trigger Stale VCD warning
	write_text(sv, "module alu (\n    input logic clk,       // [timing: clock]\n    input logic [7:0] a,   // [timing: 0 -> Reg]\n    output logic [7:0] y   // [timing: 4 <- Reg]\n);\n    assign y = a + 8'd1;\nendmodule\n");
	mapped_file::notify_changed(sv.string());
	fs::last_write_time(sv, vcd_t + std::chrono::seconds(4));

	std::string sig_after_rtl = verilog::verilog_sim_build_cache::compute_build_signature(srcs, "alu", false, false);
	assert(sig_before != sig_after_rtl);
	assert(verilog::vcd_parser_cache::check_stale_rtl_warning(vcd.string()).find("Stale VCD") != std::string::npos);

	verilog::vcd_parser_cache::get_instance().clear();
	fs::remove_all(tmp);
}

static void test_mdir_no_cross_dir_collision_and_no_workspace_pollution()
{
	fs::path fake_repo = fs::temp_directory_path() / "turbostar_test_mdir_repo";
	fs::path mdir_alu = verilog::verilog_sim_build_cache::compute_mdir_path(
		fake_repo, "tb/alu/tb_unit.sv", "tb_unit", 0, false, false);
	fs::path mdir_fpu = verilog::verilog_sim_build_cache::compute_mdir_path(
		fake_repo, "tb/fpu/tb_unit.sv", "tb_unit", 0, false, false);

	// Same filename in different subdirectories MUST map to distinct Mdirs
	assert(mdir_alu != mdir_fpu);

	// Must NOT place .turbostar_tmp directly inside the user's repository
	assert(mdir_alu.string().find(".turbostar_tmp") == std::string::npos);
}

int main()
{
	test_watchdog::setup_watchdog(30);

	test_signature_and_cache();
	test_aot_session_gate_and_listener();
	test_immediate_binary_invalidation_on_edit();
	test_timing_comment_does_not_invalidate_build_or_vcd();
	test_mdir_no_cross_dir_collision_and_no_workspace_pollution();

	std::cout << "PASS: test_verilog_sim_build_cache\n";
	return 0;
}
