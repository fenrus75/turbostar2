// Tested source file: src/plugins/verilog/verilog_module_scanner.cpp, src/plugins/verilog/fpga_project_settings.cpp, src/plugins/verilog/verilog_project_settings_validator.cpp, src/plugins/verilog/verilog_compile_validator.cpp, src/plugins/verilog/verilog_compile_tool.cpp, src/plugins/verilog/verilog_logic_depth_validator.cpp, src/plugins/verilog/netlist_graph_analyzer.cpp, src/plugins/verilog/yosys_netlist_reader.cpp, src/plugins/verilog/verilog_pnr_timing_validator.cpp, src/plugins/verilog/nextpnr_timing_analyzer.cpp

#include "agentlib/file_security_manager.h"
#include "agentlib/tool_context.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/nextpnr_timing_analyzer.h"
#include "plugins/verilog/vcd_parser.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "plugins/verilog/vcd_search_validator.h"
#include "plugins/verilog/vcd_signal_labels_validator.h"
#include "plugins/verilog/vcd_signal_qualifier_validator.h"
#include "plugins/verilog/vcd_wave_validator.h"
#include "plugins/verilog/verilog_compile_validator.h"
#include "plugins/verilog/verilog_formal_validator.h"
#include "plugins/verilog/verilog_logic_depth_validator.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_pnr_timing_validator.h"
#include "plugins/verilog/verilog_project_map_tool.h"
#include "plugins/verilog/verilog_project_map_validator.h"
#include "plugins/verilog/verilog_project_settings_validator.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/verilog_simulate_validator.h"
#include "plugins/verilog/verilog_update_timing_validator.h"
#include "plugins/verilog/verilog_area_analyzer.h"
#include "plugins/verilog/opensta_timing_analyzer.h"
#include "plugins/verilog/verilog_area_info_validator.h"
#include "plugins/verilog/yosys_netlist_reader.h"
#include "plugins/verilog/yosys_ooc_synthesizer.h"
#include "project_template_manager.h"
#include "test_watchdog.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{

void write_text_file(const fs::path &p, std::string_view content)
{
	std::error_code ec;
	fs::create_directories(p.parent_path(), ec);
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	assert(ofs.is_open());
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	assert(ofs.good());
}

void test_readmem_sandbox_blocks_ancestor_and_symlink_escape(const fs::path &sandbox_base)
{
	// Directory layout:
	//   sandbox_base/
	//     secret_outside.hex            <-- outside project_root (1 level above project_root)
	//     sibling_repo/secret.hex       <-- outside project_root (sibling repo)
	//     project/                      <-- project_root
	//       data/init.hex               <-- legitimate in-project file
	//       src/rom.sv                  <-- references data/init.hex, secret_outside.hex,
	//                                       sibling_repo/secret.hex, and data/evil_link.hex
	//       data/evil_link.hex -> ../../secret_outside.hex
	//       work/                       <-- work_dir
	const fs::path outside_secret = sandbox_base / "secret_outside.hex";
	const fs::path sibling_secret = sandbox_base / "sibling_repo" / "secret.hex";
	const fs::path project_root = sandbox_base / "project";
	const fs::path good_init = project_root / "data" / "init.hex";
	const fs::path good_vec = project_root / "tb" / "vectors" / "vec.txt";
	const fs::path evil_symlink = project_root / "data" / "evil_link.hex";
	const fs::path rom_sv = project_root / "src" / "rom.sv";
	const fs::path work_dir = project_root / "work";

	write_text_file(outside_secret, "DEADBEEF\n");
	write_text_file(sibling_secret, "CAFEBABE\n");
	write_text_file(good_init, "01234567\n");
	write_text_file(good_vec, "1.0 2.0 3.0\n");

	std::error_code ec;
	fs::create_directories(work_dir, ec);
	fs::create_symlink(outside_secret, evil_symlink, ec);
	assert(!ec);

	write_text_file(rom_sv,
		"module rom;\n"
		"  logic [31:0] m0 [0:3];\n"
		"  logic [31:0] m1 [0:3];\n"
		"  logic [31:0] m2 [0:3];\n"
		"  logic [31:0] m3 [0:3];\n"
		"  int fd;\n"
		"  initial begin\n"
		"    $readmemh(\"data/init.hex\", m0);\n"
		"    $readmemh(\"secret_outside.hex\", m1);\n"
		"    $readmemh(\"sibling_repo/secret.hex\", m2);\n"
		"    $readmemh(\"data/evil_link.hex\", m3);\n"
		"    fd = $fopen(\"tb/vectors/vec.txt\", \"r\");\n"
		"  end\n"
		"endmodule\n");

	std::vector<std::string> sources{rom_sv.string()};
	auto staged = verilog::verilog_module_scanner::stage_readmem_files(sources, work_dir, project_root);

	// Legitimate in-project $readmemh and $fopen files must be staged
	assert(fs::exists(work_dir / "data" / "init.hex"));
	assert(fs::exists(work_dir / "tb" / "vectors" / "vec.txt"));

	// Files outside project_root MUST NOT be staged via ancestor walk or symlink escape
	assert(!fs::exists(work_dir / "secret_outside.hex"));
	assert(!fs::exists(work_dir / "sibling_repo" / "secret.hex"));
	assert(!fs::exists(work_dir / "data" / "evil_link.hex"));
	assert(staged.size() == 2);
}

void test_fpga_settings_and_compile_reject_injection(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "fpga_proj";
	std::error_code ec;
	fs::create_directories(proj_dir, ec);

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::write);

	agentlib::tool_context ctx;
	ctx.fs_security = sec;
	tools::verilog_project_settings_validator settings_val;
	std::string err;

	// Shell injection via device
	assert(!settings_val.validate_args(
		nlohmann::json{{"action", "set"}, {"device", "hx8k; touch /tmp/pwned"}}, ctx, err));
	// Shell injection via package
	assert(!settings_val.validate_args(
		nlohmann::json{{"action", "set"}, {"package", "ct256 $(id)"}}, ctx, err));
	// Yosys -p shell escape (!cmd) via yosys_synth_args
	assert(!settings_val.validate_args(
		nlohmann::json{{"action", "set"}, {"yosys_synth_args", "-abc9; !touch /tmp/pwned"}}, ctx, err));
	// Yosys -p shell escape via top_module
	assert(!settings_val.validate_args(
		nlohmann::json{{"action", "set"}, {"top_module", "top; !id #"}}, ctx, err));
	// Invalid target
	assert(!settings_val.validate_args(
		nlohmann::json{{"action", "set"}, {"target", "ice40; id"}}, ctx, err));

	// Valid settings must still be accepted
	assert(settings_val.validate_args(
		nlohmann::json{
			{"action", "set"},
			{"target", "ice40"},
			{"device", "hx8k"},
			{"package", "ct256"},
			{"top_module", "cpu_top"},
			{"yosys_synth_args", "-abc9 -dffe_min_ce_use 4"}},
		ctx, err));

	// verilog_compile must also reject Yosys -p injection in module name
	tools::verilog_compile_validator compile_val;
	assert(!compile_val.validate_args(
		nlohmann::json{{"module", "top; !touch /tmp/pwned"}}, ctx, err));
	assert(compile_val.validate_args(
		nlohmann::json{{"module", "cpu_top"}}, ctx, err));
}

void test_logic_depth_injection_and_netlist_src_sandbox(const fs::path &sandbox_base)
{
	const fs::path outside_secret = sandbox_base / "host_secret.txt";
	const fs::path proj_dir = sandbox_base / "depth_proj";
	const fs::path good_rtl = proj_dir / "src" / "alu.sv";
	const fs::path evil_link = proj_dir / "src" / "evil_link.sv";

	write_text_file(outside_secret, "TOP_SECRET_CREDENTIAL=12345\n");
	write_text_file(good_rtl, "module alu(input logic a, output logic y);\n  assign y = a;\nendmodule\n");
	std::error_code ec;
	fs::create_symlink(outside_secret, evil_link, ec);
	assert(!ec);

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::read);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;

	// 1. Read-only verilog_logic_depth must reject Yosys -p injection in 'module' and invalid 'target'
	tools::verilog_logic_depth_validator depth_val;
	std::string err;
	assert(!depth_val.validate_args(
		nlohmann::json{{"module", "top; !touch /tmp/pwned #"}}, ctx, err));
	assert(!depth_val.validate_args(
		nlohmann::json{{"module", "alu"}, {"target", "iCE40; !id"}}, ctx, err));
	assert(depth_val.validate_args(
		nlohmann::json{{"module", "alu"}, {"target", "iCE40"}}, ctx, err));

	// 2. netlist_graph_analyzer::synthesize_and_load must reject invalid module identifiers directly
	verilog::netlist_graph_analyzer analyzer;
	std::vector<std::string> srcs{good_rtl.string()};
	assert(!analyzer.synthesize_and_load("top; !id #", srcs, "Generic LUT4", err));

	// 3. yosys_netlist_reader::extract_source_snippet must block arbitrary host file reads
	//    via crafted attributes.src (absolute path, .. traversal, ancestor walk, or symlink)
	std::string abs_leak = verilog::yosys_netlist_reader::extract_source_snippet(
		outside_secret.string() + ":1.1-1.20", "", proj_dir.string(), 5);
	assert(abs_leak.empty());

	std::string rel_leak = verilog::yosys_netlist_reader::extract_source_snippet(
		"../host_secret.txt:1.1-1.20", "", proj_dir.string(), 5);
	assert(rel_leak.empty());

	std::string ancestor_leak = verilog::yosys_netlist_reader::extract_source_snippet(
		"host_secret.txt:1.1-1.20", "", proj_dir.string(), 5);
	assert(ancestor_leak.empty());

	std::string symlink_leak = verilog::yosys_netlist_reader::extract_source_snippet(
		"src/evil_link.sv:1.1-1.20", "", proj_dir.string(), 5);
	assert(symlink_leak.empty());

	// Legitimate in-project RTL snippet must still succeed
	std::string good_snip = verilog::yosys_netlist_reader::extract_source_snippet(
		"src/alu.sv:2.1-2.15", "", proj_dir.string(), 5);
	assert(good_snip.find("assign y = a") != std::string::npos);
}

void test_pnr_timing_rejects_injection(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "pnr_proj";
	const fs::path rtl_file = proj_dir / "src" / "top.sv";
	write_text_file(rtl_file, "module top(input logic a, output logic y); assign y = a; endmodule\n");

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::read);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;

	// 1. Read-only verilog_pnr_timing validator must reject injection in 'module'
	tools::verilog_pnr_timing_validator pnr_val;
	std::string err;
	assert(!pnr_val.validate_args(
		nlohmann::json{{"module", "top; !touch /tmp/pwned #"}}, ctx, err));
	assert(pnr_val.validate_args(
		nlohmann::json{{"module", "top"}}, ctx, err));

	// 2. nextpnr_timing_analyzer::synthesize_and_route must reject malicious fpga_target_config
	//    fields BEFORE launching Yosys or nextpnr
	verilog::nextpnr_timing_analyzer pnr;
	std::vector<std::string> srcs{rtl_file.string()};

	verilog::fpga_target_config bad_mod;
	bad_mod.target = "ice40";
	bad_mod.top_module = "top; !id #";
	assert(!pnr.synthesize_and_route(bad_mod, srcs, err));
	assert(err.find("Invalid") != std::string::npos);

	verilog::fpga_target_config bad_yosys;
	bad_yosys.target = "ice40";
	bad_yosys.top_module = "top";
	bad_yosys.yosys_synth_args = "-abc9; !id";
	assert(!pnr.synthesize_and_route(bad_yosys, srcs, err));
	assert(err.find("Invalid") != std::string::npos);

	verilog::fpga_target_config bad_dev;
	bad_dev.target = "ice40";
	bad_dev.top_module = "top";
	bad_dev.device = "hx8k; touch /tmp/pwned";
	assert(!pnr.synthesize_and_route(bad_dev, srcs, err));
	assert(err.find("Invalid") != std::string::npos);

	verilog::fpga_target_config bad_pkg;
	bad_pkg.target = "ice40";
	bad_pkg.top_module = "top";
	bad_pkg.device = "hx8k";
	bad_pkg.package = "ct256 $(id)";
	assert(!pnr.synthesize_and_route(bad_pkg, srcs, err));
	assert(err.find("Invalid") != std::string::npos);
}

void test_stale_rtl_warning_blocks_parent_escape(const fs::path &sandbox_base)
{
	// Directory layout:
	//   sandbox_base/
	//     src/outside_secret.sv   <-- newer than dump.vcd, OUTSIDE project_root
	//     vcd_proj/               <-- project_root
	//       dump.vcd              <-- VCD in project root
	//       aaa_broken.sv -> /nonexistent_target_xyz  (broken symlink sorted first)
	const fs::path outside_sv = sandbox_base / "src" / "outside_secret.sv";
	const fs::path proj_root = sandbox_base / "vcd_proj";
	const fs::path vcd_file = proj_root / "dump.vcd";
	const fs::path broken_link = proj_root / "aaa_broken.sv";

	write_text_file(vcd_file, "$enddefinitions $end\n#0\n");
	write_text_file(outside_sv, "module outside_secret; endmodule\n");

	// Make outside_sv strictly newer than dump.vcd
	std::error_code ec;
	auto vcd_time = fs::last_write_time(vcd_file, ec);
	assert(!ec);
	fs::last_write_time(outside_sv, vcd_time + std::chrono::seconds(60), ec);
	assert(!ec);
	fs::create_symlink("/nonexistent_turbostar_target_12345", broken_link, ec);

	std::string prev_proj = fs_utils::get_project_dir();
	fs_utils::set_override_project_dir(proj_root.string());

	std::string warn = verilog::vcd_parser_cache::check_stale_rtl_warning(vcd_file.string(), "dump.vcd");
	// Must NOT leak outside_secret.sv from ../src/ outside project_root!
	assert(warn.empty());

	// Now add a legitimately newer RTL file inside proj_root alongside the broken symlink:
	// the broken symlink must NOT abort directory iteration.
	const fs::path inner_sv = proj_root / "zzz_newer.sv";
	write_text_file(inner_sv, "module zzz_newer; endmodule\n");
	fs::last_write_time(inner_sv, vcd_time + std::chrono::seconds(60), ec);
	assert(!ec);

	std::string inner_warn = verilog::vcd_parser_cache::check_stale_rtl_warning(vcd_file.string(), "dump.vcd");
	fs_utils::set_override_project_dir(prev_proj);
	assert(inner_warn.find("zzz_newer.sv") != std::string::npos);
}

void test_vcd_tools_purity_and_sidecar_write_validation(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "vcd_purity_proj";
	const fs::path vcd_file = proj_dir / "dump.vcd";
	write_text_file(vcd_file, "$enddefinitions $end\n#0\n");

	// 1. vcd_wave_validator::is_pure(args)
	tools::vcd_wave_validator wave_val;
	assert(wave_val.is_pure(nlohmann::json{{"path", vcd_file.string()}}));
	assert(wave_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"gtkw_output", "tmp://debug.gtkw"}}));
	assert(!wave_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"gtkw_output", "workspace.gtkw"}}));

	// 2. vcd_signal_labels_validator::is_pure(args)
	tools::vcd_signal_labels_validator labels_val;
	assert(labels_val.is_pure(nlohmann::json{{"path", vcd_file.string()}}));
	assert(!labels_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"signal", "op"}, {"labels", {{"0x00", "NOP"}}}}));
	assert(!labels_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"clear", true}}));

	// 3. vcd_signal_qualifier_validator::is_pure(args)
	tools::vcd_signal_qualifier_validator qual_val;
	assert(qual_val.is_pure(nlohmann::json{{"path", vcd_file.string()}}));
	assert(!qual_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"signal", "d"}, {"qualifier", "v"}}));
	assert(!qual_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"bindings", {{"d", "v"}}}}));
	assert(!qual_val.is_pure(nlohmann::json{{"path", vcd_file.string()}, {"clear", true}}));

	// 4. Sidecar write validation: read-only root allows listing, rejects mutations
	agentlib::file_security_manager ro_sec;
	ro_sec.set_working_directory(proj_dir.string());
	ro_sec.add_allowed_root(proj_dir, agentlib::access_type::read);
	agentlib::tool_context ro_ctx;
	ro_ctx.fs_security = ro_sec;
	std::string err;

	assert(labels_val.validate_args(nlohmann::json{{"path", "dump.vcd"}}, ro_ctx, err));
	assert(!labels_val.validate_args(
		nlohmann::json{{"path", "dump.vcd"}, {"signal", "op"}, {"labels", {{"0x00", "NOP"}}}}, ro_ctx, err));
	assert(!labels_val.validate_args(
		nlohmann::json{{"path", "dump.vcd"}, {"clear", true}}, ro_ctx, err));

	assert(qual_val.validate_args(nlohmann::json{{"path", "dump.vcd"}}, ro_ctx, err));
	assert(!qual_val.validate_args(
		nlohmann::json{{"path", "dump.vcd"}, {"signal", "d"}, {"qualifier", "v"}}, ro_ctx, err));
	assert(!qual_val.validate_args(
		nlohmann::json{{"path", "dump.vcd"}, {"clear", true}}, ro_ctx, err));
}

void test_module_scanner_ignores_ancestor_dot_or_build_dirs(const fs::path &sandbox_base)
{
	// Workspace nested inside dot-prefixed and "build" ancestor directories
	// (e.g. ~/.cache/..., .worktrees/..., /build/workspace/...)
	const fs::path proj_root = sandbox_base / ".dot_cache" / "build" / "rtl_proj";
	const fs::path rtl_file = proj_root / "src" / "alu.sv";
	const fs::path tb_file = proj_root / "tb" / "tb_alu.sv";
	const fs::path git_junk = proj_root / ".git" / "junk.sv";
	const fs::path build_junk = proj_root / "build" / "gen.sv";

	write_text_file(rtl_file, "module alu(input logic a, output logic y); assign y = a; endmodule\n");
	write_text_file(tb_file, "module tb_alu; endmodule\n");
	write_text_file(git_junk, "module junk; endmodule\n");
	write_text_file(build_junk, "module gen; endmodule\n");

	auto rtl = verilog::verilog_module_scanner::find_synthesizable_files(proj_root);
	assert(rtl.size() == 1);
	assert(fs::path(rtl[0]).filename() == "alu.sv");

	auto tbs = verilog::verilog_module_scanner::find_testbench_files(proj_root);
	assert(tbs.size() == 1);
	assert(fs::path(tbs[0]).filename() == "tb_alu.sv");
}

void test_project_map_family_and_compile_settings_purity()
{
	// HIGH-8: verilog_project_map must belong to the "verilog" family, not global "base"
	tools::verilog_project_map_validator map_val;
	assert(map_val.get_family() == "verilog");

	// HIGH-7: verilog_compile(lint_only=true) is pure iff output_file is tmp:// (or omitted)
	tools::verilog_compile_validator compile_val;
	assert(compile_val.is_pure(nlohmann::json{{"lint_only", true}}));
	assert(compile_val.is_pure(nlohmann::json{{"lint_only", true}, {"output_file", "tmp://lint.log"}}));
	assert(!compile_val.is_pure(nlohmann::json{{"lint_only", true}, {"output_file", "lint.log"}}));
	assert(!compile_val.is_pure(nlohmann::json{{"lint_only", false}}));

	// verilog_project_settings is pure iff reading ("get" with no setter fields)
	tools::verilog_project_settings_validator settings_val;
	assert(settings_val.is_pure(nlohmann::json{{"action", "get"}}));
	assert(settings_val.is_pure(nlohmann::json::object()));
	assert(!settings_val.is_pure(nlohmann::json{{"action", "set"}}));
	assert(!settings_val.is_pure(nlohmann::json{{"top_module", "cpu"}}));

	// HIGH-13: verilog_formal must reject path traversal & Yosys injection in 'module'
	agentlib::file_security_manager sec;
	agentlib::tool_context ctx;
	ctx.fs_security = sec;
	tools::verilog_formal_validator formal_val;
	std::string err;
	assert(!formal_val.validate_args(nlohmann::json{{"module", "../../etc/passwd"}}, ctx, err));
	assert(!formal_val.validate_args(nlohmann::json{{"module", "top; !touch /tmp/pwned #"}}, ctx, err));
	assert(formal_val.validate_args(nlohmann::json{{"module", "alu_mod"}}, ctx, err));

	// HIGH-14: verilog_update_timing must require write access and validate 'target'
	const fs::path ro_dir = fs::temp_directory_path() / "turbostar_test_upd_timing_ro";
	std::error_code ec;
	fs::create_directories(ro_dir, ec);
	const fs::path ro_sv = ro_dir / "alu.sv";
	write_text_file(ro_sv, "module alu; endmodule\n");
	agentlib::file_security_manager ro_sec;
	ro_sec.set_working_directory(ro_dir.string());
	ro_sec.add_allowed_root(ro_dir, agentlib::access_type::read);
	agentlib::tool_context ro_ctx;
	ro_ctx.fs_security = ro_sec;

	tools::verilog_update_timing_validator upd_val;
	assert(!upd_val.validate_args(nlohmann::json{{"path", "alu.sv"}}, ro_ctx, err));

	agentlib::file_security_manager rw_sec;
	rw_sec.set_working_directory(ro_dir.string());
	rw_sec.add_allowed_root(ro_dir, agentlib::access_type::write);
	agentlib::tool_context rw_ctx;
	rw_ctx.fs_security = rw_sec;
	assert(!upd_val.validate_args(nlohmann::json{{"path", "alu.sv"}, {"target", "iCE40; !id"}}, rw_ctx, err));
	assert(upd_val.validate_args(nlohmann::json{{"path", "alu.sv"}, {"target", "ECP5"}}, rw_ctx, err));
	fs::remove_all(ro_dir, ec);
}

void test_port_timing_change_tracking_and_ranking()
{
	using verilog::netlist_graph_analyzer;
	using verilog::port_timing_change;
	using verilog::port_timing_change_kind;

	// 1. Classification of all 4 priority tiers
	auto c_over = netlist_graph_analyzer::classify_port_timing_change("alu", "res", "comb <- Reg", "24 <- Reg!", 20, 24);
	assert(c_over.has_value() && c_over->kind == port_timing_change_kind::regressed_over_spec);

	auto c_deeper = netlist_graph_analyzer::classify_port_timing_change("alu", "res", "21 <- Reg!", "25 <- Reg!", 20, 25);
	assert(c_deeper.has_value() && c_deeper->kind == port_timing_change_kind::regressed_over_spec);

	auto c_lost_reg = netlist_graph_analyzer::classify_port_timing_change("fetch", "inst_len", "0 <- Reg", "comb <- Reg", 20, 4);
	assert(c_lost_reg.has_value() && c_lost_reg->kind == port_timing_change_kind::regressed_from_zero);

	auto c_in_spec = netlist_graph_analyzer::classify_port_timing_change("alu", "flags", "23 <- Reg!", "comb <- Reg", 20, 10);
	assert(c_in_spec.has_value() && c_in_spec->kind == port_timing_change_kind::improved_into_spec);

	auto c_to_zero = netlist_graph_analyzer::classify_port_timing_change("fetch", "valid", "comb <- Reg", "0 <- Reg", 20, 0);
	assert(c_to_zero.has_value() && c_to_zero->kind == port_timing_change_kind::improved_to_zero);

	// 2. Legacy exact-number migration within goal produces no false noise; over-goal -> in-spec is an improvement
	assert(!netlist_graph_analyzer::classify_port_timing_change("alu", "a", "7 -> Reg", "comb -> Reg", 20, 7).has_value());
	assert(!netlist_graph_analyzer::classify_port_timing_change("alu", "a", "comb -> Reg", "comb -> Reg", 20, 9).has_value());
	auto c_legacy_fix = netlist_graph_analyzer::classify_port_timing_change("alu", "b", "24 -> Reg", "comb -> Reg", 20, 12);
	assert(c_legacy_fix.has_value() && c_legacy_fix->kind == port_timing_change_kind::improved_into_spec);

	// 3. Ranking & top-5 cap in format_notable_changes_markdown
	std::vector<port_timing_change> many{
	    *c_to_zero,
	    *c_in_spec,
	    *c_lost_reg,
	    *c_over,
	    *c_deeper,
	    *netlist_graph_analyzer::classify_port_timing_change("dec", "op", "comb -> Reg", "0 -> Reg", 20, 0),
	};
	std::string md = netlist_graph_analyzer::format_notable_changes_markdown(many, 5);
	size_t pos_deeper = md.find("21 <- Reg!` -> `25 <- Reg!");
	size_t pos_over = md.find("comb <- Reg` -> `24 <- Reg!");
	size_t pos_lost = md.find("fetch.inst_len");
	size_t pos_inspec = md.find("alu.flags");
	size_t pos_tozero = md.find("dec.op");
	assert(pos_deeper != std::string::npos);
	assert(pos_over != std::string::npos);
	assert(pos_lost != std::string::npos);
	assert(pos_inspec != std::string::npos);
	assert(pos_tozero != std::string::npos);
	assert(pos_deeper < pos_over);
	assert(pos_over < pos_lost);
	assert(pos_lost < pos_inspec);
	assert(pos_inspec < pos_tozero);
	assert(md.find("and 1 more port timing change") != std::string::npos);

	// 4. End-to-end annotate_verilog_source change extraction (first run = 0 changes, re-run = exact changes)
	const std::string netlist_json = R"JSON({
	  "modules": {
	    "mini": {
	      "ports": {
	        "clk":  { "direction": "input",  "bits": [2] },
	        "in_a": { "direction": "input",  "bits": [3] },
	        "out_y":{ "direction": "output", "bits": [5] }
	      },
	      "cells": {
	        "u_ff": {
	          "type": "$dff",
	          "port_directions": { "CLK": "input", "D": "input", "Q": "output" },
	          "connections": { "CLK": [2], "D": [3], "Q": [4] }
	        },
	        "u_lut": {
	          "type": "$lut",
	          "port_directions": { "A": "input", "Y": "output" },
	          "connections": { "A": [4], "Y": [5] }
	        }
	      }
	    }
	  }
	})JSON";
	netlist_graph_analyzer analyzer;
	std::string err;
	assert(analyzer.load_from_json_string(netlist_json, err, "mini"));

	// First-time annotation: no prior [timing: ...] -> 0 notable changes
	const std::string sv_fresh =
	    "module mini (\n"
	    "    input logic clk,\n"
	    "    input logic in_a,\n"
	    "    output logic out_y\n"
	    ");\n"
	    "endmodule\n";
	size_t count = 0;
	std::vector<port_timing_change> changes_fresh;
	(void)analyzer.annotate_verilog_source(sv_fresh, count, 20, &changes_fresh);
	assert(count == 3);
	assert(changes_fresh.empty());

	// Re-annotation: in_a improved from 25 -> Reg! to 0 -> Reg, out_y regressed from 0 <- Reg to comb <- Reg
	const std::string sv_prev =
	    "module mini (\n"
	    "    input logic clk,    // [timing: clock]\n"
	    "    input logic in_a,   // [timing: 25 -> Reg!]\n"
	    "    output logic out_y  // [timing: 0 <- Reg]\n"
	    ");\n"
	    "endmodule\n";
	std::vector<port_timing_change> changes_rerun;
	(void)analyzer.annotate_verilog_source(sv_prev, count, 20, &changes_rerun);
	assert(changes_rerun.size() == 2);
	std::string rerun_md = netlist_graph_analyzer::format_notable_changes_markdown(changes_rerun, 5);
	// Regression (out_y lost reg) must appear before improvement (in_a in goal)
	size_t p_out = rerun_md.find("mini.out_y");
	size_t p_in = rerun_md.find("mini.in_a");
	assert(p_out != std::string::npos && p_in != std::string::npos && p_out < p_in);
	assert(rerun_md.find("[REGRESSION: lost reg]") != std::string::npos);
	assert(rerun_md.find("[IMPROVED: in goal]") != std::string::npos);
}

void test_compile_style_and_alt_linter_parsers()
{
	// 1. Validator accepts style=true and aliases while preserving purity on tmp:// output
	tools::verilog_compile_validator val;
	assert(val.is_pure(nlohmann::json{{"lint_only", true}, {"style", true}}));

	// Regression test: quote_yosys_path must NOT wrap normal paths in literal double quotes
	// because Yosys `read_slang` treats surrounding quotes as part of the filename.
	std::string qpath;
	std::string qerr;
	assert(verilog::fpga_project_settings::quote_yosys_path("src/agi_mod.sv", qpath, qerr));
	assert(qpath == "src/agi_mod.sv");
	assert(verilog::fpga_project_settings::quote_yosys_path("dir with space/agi_mod.sv", qpath, qerr));
	assert(qpath == "\"dir with space/agi_mod.sv\"");
	assert(!verilog::fpga_project_settings::quote_yosys_path("src/agi.sv; !id", qpath, qerr));
	assert(!verilog::fpga_project_settings::quote_yosys_path("src/\"agi\".sv", qpath, qerr));

	// 2. iverilog parser separates errors from warnings and skips exit-code trailer
	std::vector<std::string> iv_err;
	std::vector<std::string> iv_warn;
	tools::verilog_compile_tool::parse_iverilog_output(
	    "src/alu.sv:14: syntax error\n"
	    "src/alu.sv:22: warning: implicit net 'foo'\n"
	    "Process exited with code 1\n",
	    iv_err, iv_warn);
	assert(iv_err.size() == 1 && iv_err[0].find("syntax error") != std::string::npos);
	assert(iv_warn.size() == 1 && iv_warn[0].find("implicit net") != std::string::npos);

	// 3. Verible and svlint parsers extract findings cleanly
	auto vb = tools::verilog_compile_tool::parse_verible_lint_output(
	    "src/alu.sv:10:1: Line length exceeds 100 [Style: line-length]\n"
	    "Process exited with code 1\n");
	assert(vb.size() == 1 && vb[0].find("line-length") != std::string::npos);

	auto sv = tools::verilog_compile_tool::parse_svlint_output(
	    "Fail src/alu.sv:18:5 hint: prefer always_comb\n"
	    "Process exited with code 1\n");
	assert(sv.size() == 1 && sv[0].find("always_comb") != std::string::npos);

	// 4. Markdown formatting handles not-installed, clean, and capped lists
	tools::parsed_style_diagnostics empty_diag;
	assert(tools::verilog_compile_tool::format_style_diagnostics_markdown(empty_diag, "system://verilog/synthesis.log")
	           .find("Style linting skipped") != std::string::npos);

	tools::parsed_style_diagnostics capped_diag;
	capped_diag.tools_ran = {"verible-verilog-lint", "svlint"};
	capped_diag.findings = {"f1", "f2", "f3"};
	std::string md = tools::verilog_compile_tool::format_style_diagnostics_markdown(
	    capped_diag, "system://verilog/synthesis.log", 2);
	assert(md.find("verible-verilog-lint, svlint") != std::string::npos);
	assert(md.find("and 1 more style finding(s)") != std::string::npos);
}

void test_formal_git_equiv_validation()
{
	// 1. Safe git_ref allowlist blocks option injection, traversal, and shell metacharacters
	assert(tools::verilog_formal_tool::is_valid_git_ref("HEAD"));
	assert(tools::verilog_formal_tool::is_valid_git_ref("HEAD~1"));
	assert(tools::verilog_formal_tool::is_valid_git_ref("main"));
	assert(tools::verilog_formal_tool::is_valid_git_ref("origin/main"));
	assert(tools::verilog_formal_tool::is_valid_git_ref("a1b2c3d4"));
	assert(!tools::verilog_formal_tool::is_valid_git_ref(""));
	assert(!tools::verilog_formal_tool::is_valid_git_ref("--upload-pack=id"));
	assert(!tools::verilog_formal_tool::is_valid_git_ref("-n"));
	assert(!tools::verilog_formal_tool::is_valid_git_ref("HEAD..main"));
	assert(!tools::verilog_formal_tool::is_valid_git_ref("HEAD; id"));
	assert(!tools::verilog_formal_tool::is_valid_git_ref("HEAD $(id)"));

	// 2. Validator accepts git_equiv + aliases (gitequiv, equiv) and validates git_ref
	tools::verilog_formal_validator fval;
	agentlib::tool_context ctx;
	std::string err;
	assert(fval.validate_args(nlohmann::json{{"mode", "git_equiv"}, {"module", "alu_mod"}, {"git_ref", "HEAD~1"}}, ctx, err));
	assert(fval.validate_args(nlohmann::json{{"mode", "gitequiv"}, {"module", "alu_mod"}}, ctx, err));
	assert(fval.validate_args(nlohmann::json{{"mode", "equiv"}, {"module", "alu_mod"}, {"ref", "main"}}, ctx, err));
	assert(!fval.validate_args(nlohmann::json{{"mode", "git_equiv"}, {"git_ref", "--evil"}}, ctx, err));
	assert(!fval.validate_args(nlohmann::json{{"mode", "git_equiv"}, {"git_ref", "HEAD; id"}}, ctx, err));
}

void test_project_map_dag_no_exponential_blowup(const fs::path &sandbox_base)
{
	// Build a 14-level binary DAG: m0 -> 2x m1 -> 2x m2 -> ... -> 2x m14 (2^14 = 16,384 paths).
	// Without non-leaf sibling grouping & DAG deduplication, print_tree expands 16k+ lines.
	const fs::path dag_dir = sandbox_base / "dag_map_proj";
	std::error_code ec;
	fs::remove_all(dag_dir, ec);
	fs::create_directories(dag_dir / "src", ec);

	for (int i = 0; i < 14; ++i) {
		std::string code = std::format(
		    "module m{}(input logic a, output logic y);\n"
		    "  logic t0, t1;\n"
		    "  m{} u0 (.a(a), .y(t0));\n"
		    "  m{} u1 (.a(a), .y(t1));\n"
		    "  assign y = t0 ^ t1;\n"
		    "endmodule\n",
		    i, i + 1, i + 1);
		write_text_file(dag_dir / "src" / std::format("m{}.sv", i), code);
	}
	write_text_file(dag_dir / "src" / "m14.sv",
	                "module m14(input logic a, output logic y); assign y = ~a; endmodule\n");

	std::string prev_proj = fs_utils::get_project_dir();
	fs_utils::set_override_project_dir(dag_dir.string());

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(dag_dir.string());
	ctx.fs_security.add_allowed_root(dag_dir, agentlib::access_type::read);

	tools::verilog_project_map_args map_args;
	map_args.max_depth = 20;
	tools::verilog_project_map_tool map_tool(map_args);
	std::string out = map_tool.execute(ctx);

	fs_utils::set_override_project_dir(prev_proj);
	fs::remove_all(dag_dir, ec);

	size_t line_count = static_cast<size_t>(std::count(out.begin(), out.end(), '\n'));
	// With O(V+E) grouping & deduplication, a 15-module DAG must render well under 200 lines.
	assert(line_count < 200);
	assert(out.find("m0") != std::string::npos);
	assert(out.find("m14") != std::string::npos);
}

void test_yosys_scc_parsing_and_attribution(const fs::path &tmp_dir)
{
	// 1. Single post-techmap/abc9 SCC with 3 Yosys log lines must be counted as 1 SCC (not 3).
	// Include ABC9_OPS sub-passes to verify they do not overwrite the parent ABC9 pass prefix.
	const std::string yosys_abc9_log =
	    "21.47. Executing ABC9 pass.\n"
	    "21.47.1. Executing ABC9_OPS pass (helper functions for ABC9).\n"
	    "21.47.2. Executing ABC9_OPS pass (helper functions for ABC9).\n"
	    "21.47.8. Executing SCC pass (detecting logic loops).\n"
	    "Found an SCC: $auto$simplemap.cc:298:simplemap_mux$10 $auto$ff.cc:567:convert_ce_over_srst$20\n"
	    "Found 1 SCCs in module top.\n"
	    "Found 1 SCCs.\n";
	auto entries = tools::verilog_compile_tool::parse_yosys_scc_entries(yosys_abc9_log);
	assert(entries.size() == 1);
	assert(entries[0].is_post_techmap);
	assert(entries[0].from_abc9_internal);
	assert(entries[0].cells.size() == 2);
	assert(entries[0].cells[0] == "$auto$simplemap.cc:298:simplemap_mux$10");
	assert(entries[0].cells[1] == "$auto$ff.cc:567:convert_ce_over_srst$20");

	// 1b. SCC emitted during final CHECK pass after ABC9 must NOT be marked from_abc9_internal.
	const std::string yosys_check_scc_log =
	    "21.46. Executing ABC9 pass.\n"
	    "22. Executing CHECK pass (checking for obvious problems).\n"
	    "Found an SCC: $lut_a $lut_b\n"
	    "Found 1 SCCs in module top.\n";
	auto check_entries = tools::verilog_compile_tool::parse_yosys_scc_entries(yosys_check_scc_log);
	assert(check_entries.size() == 1);
	assert(check_entries[0].is_post_techmap);
	assert(!check_entries[0].from_abc9_internal);

	// 2. Pure RTL SCC before techmap/abc9 has is_post_techmap == false and from_abc9_internal == false.
	const std::string yosys_rtl_log =
	    "3. Executing SCC pass (detecting logic loops).\n"
	    "Found an SCC: $add$rtl/alu.sv:42$1 $mux$rtl/alu.sv:45$2\n"
	    "Found 1 SCCs in module alu.\n"
	    "Found 1 SCCs.\n";
	auto rtl_entries = tools::verilog_compile_tool::parse_yosys_scc_entries(yosys_rtl_log);
	assert(rtl_entries.size() == 1);
	assert(!rtl_entries[0].is_post_techmap);
	assert(!rtl_entries[0].from_abc9_internal);
	assert(rtl_entries[0].cells.size() == 2);

	// 3. Fallback summary-only log still reports 1 SCC instead of silently dropping it.
	const std::string yosys_summary_only =
	    "21.46.8. Executing SCC pass (detecting logic loops).\n"
	    "Found 2 SCCs in module top.\n"
	    "Found 2 SCCs.\n";
	auto summary_entries = tools::verilog_compile_tool::parse_yosys_scc_entries(yosys_summary_only);
	assert(summary_entries.size() == 1);
	assert(summary_entries[0].cells.empty());
	assert(summary_entries[0].raw_note.find("Found 2 SCCs") != std::string::npos);

	// 4. Attribute SCC cells from Yosys JSON back to RTL file:line, snippet, and public signals.
	fs::path scc_dir = tmp_dir / "scc_proj";
	std::error_code ec;
	fs::remove_all(scc_dir, ec);
	write_text_file(scc_dir / "rtl" / "dcache.sv",
	                "module dcache;\n"
	                "  logic replay_lookup;\n"
	                "  assign replay_lookup = stall_q & ~hit;\n"
	                "endmodule\n");

	nlohmann::json top_mod_json = {
	    {"cells",
	     {
	         {"$auto$simplemap.cc:298:simplemap_mux$10",
	          {{"type", "$_MUX_"},
	           {"attributes",
	            {{"src", (scc_dir / "rtl" / "dcache.sv").string() +
	                         ":3.10-3.41|/home/arjan/external/oss-cad-suite/share/yosys/ecp5/arith_map_ccu2c.v:12.1-12.5"}}},
	           {"connections", {{"A", {10}}, {"B", {11}}, {"S", {12}}, {"Y", {13}}}}}},
	         {"$auto$ff.cc:567:convert_ce_over_srst$20",
	          {{"type", "$_AND_"},
	           {"attributes", {{"src", (scc_dir / "rtl" / "dcache.sv").string() + ":3.10-3.41"}}},
	           {"connections", {{"A", {13}}, {"B", {10}}, {"Y", {14}}}}}},
	         {"$unrelated_cell",
	          {{"type", "$_NOT_"},
	           {"attributes", {{"src", (scc_dir / "rtl" / "other.sv").string() + ":99.1-99.10"}}},
	           {"connections", {{"A", {99}}, {"Y", {100}}}}}},
	     }},
	    {"netnames",
	     {
	         {"u_cpu.dcache.replay_lookup", {{"hide_name", 0}, {"bits", {10, 13}}}},
	         {"$auto$internal$1", {{"hide_name", 1}, {"bits", {11, 12}}}},
	         {"u_cpu.other_sig", {{"hide_name", 0}, {"bits", {99}}}},
	     }},
	};

	auto attr = tools::verilog_compile_tool::attribute_scc_from_yosys_json(
	    top_mod_json, entries[0].cells, scc_dir.string(), entries[0].is_post_techmap);
	assert(attr.is_post_techmap);
	assert(attr.total_cells == 2);
	assert(attr.matched_cells == 2);
	assert(attr.rtl_locations.size() == 1);
	assert(attr.rtl_locations[0].location == "rtl/dcache.sv:3");
	assert(attr.rtl_locations[0].cell_count == 2);
	assert(attr.rtl_locations[0].snippet.find("replay_lookup") != std::string::npos);
	assert(attr.rtl_signals.size() == 1);
	assert(attr.rtl_signals[0] == "u_cpu.dcache.replay_lookup");
	assert(!attr.cell_types.empty());

	// 5. Markdown formatter renders actionable RTL attribution and never dumps raw massive cell lines.
	std::vector<tools::scc_attribution> attrs = {attr};
	std::string md = tools::verilog_compile_tool::format_scc_diagnostics_markdown(
	    entries, attrs, "system://verilog/synthesis.log");
	assert(md.find("Combinational Loop #1") != std::string::npos);
	assert(md.find("post-techmap / abc9") != std::string::npos);
	assert(md.find("rtl/dcache.sv:3") != std::string::npos);
	assert(md.find("u_cpu.dcache.replay_lookup") != std::string::npos);
	assert(md.find("$_MUX_") != std::string::npos);

	// Fallback when attribution matched 0 cells must truncate cell preview cleanly.
	tools::yosys_scc_entry big_entry;
	big_entry.is_post_techmap = true;
	big_entry.cells = {"c1", "c2", "c3", "c4", "c5", "c6", "c7", "c8"};
	tools::scc_attribution empty_attr;
	empty_attr.is_post_techmap = true;
	empty_attr.total_cells = 8;
	empty_attr.matched_cells = 0;
	std::vector<tools::yosys_scc_entry> big_entries = {big_entry};
	std::vector<tools::scc_attribution> empty_attrs = {empty_attr};
	std::string fb_md = tools::verilog_compile_tool::format_scc_diagnostics_markdown(
	    big_entries, empty_attrs, "system://verilog/synthesis.log");
	assert(fb_md.find("+3 more in `system://verilog/synthesis.log`") != std::string::npos);
	assert(fb_md.find("`c8`") == std::string::npos);

	// 6. Sequential/box cells (e.g. TRELLIS_FF) must NEVER be dropped by the top-6 cell-type cap,
	// and passing through FF cells must emit the false-abc9-loop diagnostic hint.
	nlohmann::json ff_mod_json = {{"cells", nlohmann::json::object()}, {"netnames", nlohmann::json::object()}};
	std::vector<std::string> ff_scc_cells;
	const std::vector<std::string> comb_types = {"$_MUX_", "$_AND_", "$_NOT_", "$_OR_", "CCU2C", "$_XOR_", "$_NAND_"};
	for (size_t t = 0; t < comb_types.size(); ++t) {
		for (size_t k = 0; k < 3; ++k) {
			std::string cname = std::format("$comb_{}_{}", t, k);
			ff_scc_cells.push_back(cname);
			ff_mod_json["cells"][cname] = {{"type", comb_types[t]}, {"attributes", {}}, {"connections", {}}};
		}
	}
	ff_scc_cells.push_back("$auto$ff.cc:337:slice$1");
	ff_mod_json["cells"]["$auto$ff.cc:337:slice$1"] = {{"type", "TRELLIS_FF"}, {"attributes", {}}, {"connections", {}}};

	auto ff_attr = tools::verilog_compile_tool::attribute_scc_from_yosys_json(
	    ff_mod_json, ff_scc_cells, scc_dir.string(), /*is_post_techmap=*/true);
	assert(ff_attr.ff_cell_count == 1);
	bool found_trellis_ff = false;
	for (const auto &[ctype, cnt] : ff_attr.cell_types) {
		if (ctype == "TRELLIS_FF" && cnt == 1) {
			found_trellis_ff = true;
		}
	}
	assert(found_trellis_ff);

	tools::yosys_scc_entry ff_entry;
	ff_entry.is_post_techmap = true;
	ff_entry.from_abc9_internal = true;
	ff_entry.cells = ff_scc_cells;
	std::vector<tools::yosys_scc_entry> ff_entries = {ff_entry};
	std::vector<tools::scc_attribution> ff_attrs = {ff_attr};
	std::string ff_md = tools::verilog_compile_tool::format_scc_diagnostics_markdown(
	    ff_entries, ff_attrs, "system://verilog/synthesis.log", /*check_pass_clean=*/true);
	assert(ff_md.find("TRELLIS_FF") != std::string::npos);
	assert(ff_md.find("passes through 1 legalized FF cell(s)") != std::string::npos);
	assert(ff_md.find("final `check` pass reported 0 problems") != std::string::npos);

	fs::remove_all(scc_dir, ec);
}

void test_verilog_include_dirs_and_yosys_flags(const fs::path &tmp_dir)
{
	fs::path proj = tmp_dir / "inc_proj";
	std::error_code ec;
	fs::remove_all(proj, ec);
	write_text_file(proj / "rtl" / "myriscv.vh", "`define CONFIG 1\n");
	write_text_file(proj / "rtl" / "inc" / "defs.svh", "`define WIDTH 32\n");
	write_text_file(proj / "rtl" / "rng.sv", "`include \"rtl/myriscv.vh\"\nmodule rng_zkr; endmodule\n");
	write_text_file(proj / "formal" / "rng_zkr_props.sv", "module rng_zkr_props; endmodule\n");

	std::vector<std::string> srcs = {
	    (proj / "rtl" / "rng.sv").string(),
	    (proj / "formal" / "rng_zkr_props.sv").string(),
	};
	auto dirs = verilog::fpga_project_settings::collect_include_dirs(proj.string(), "rtl", srcs);
	const std::string canon_proj = fs::weakly_canonical(proj, ec).string();
	const std::string canon_rtl = fs::weakly_canonical(proj / "rtl", ec).string();
	const std::string canon_inc = fs::weakly_canonical(proj / "rtl" / "inc", ec).string();
	const std::string canon_formal = fs::weakly_canonical(proj / "formal", ec).string();

	assert(std::find(dirs.begin(), dirs.end(), canon_proj) != dirs.end());
	assert(std::find(dirs.begin(), dirs.end(), canon_rtl) != dirs.end());
	assert(std::find(dirs.begin(), dirs.end(), canon_inc) != dirs.end());
	assert(std::find(dirs.begin(), dirs.end(), canon_formal) != dirs.end());

	// Format for Yosys/SBY scripts: normal paths unquoted, spaced paths quoted, injection rejected.
	std::vector<std::string> mixed = {canon_proj, canon_rtl, "/tmp/dir with space", "/tmp/evil; !id"};
	std::string flags = verilog::fpga_project_settings::format_yosys_include_flags(mixed);
	assert(flags.find(" -I" + canon_proj) != std::string::npos);
	assert(flags.find(" -I" + canon_rtl) != std::string::npos);
	assert(flags.find(" \"-I/tmp/dir with space\"") != std::string::npos);
	assert(flags.find("evil") == std::string::npos);

	// ECP5 sequential/BRAM cell classification in netlist_graph_analyzer
	assert(verilog::netlist_graph_analyzer::is_sequential_cell_type("TRELLIS_FF"));
	assert(!verilog::netlist_graph_analyzer::is_ram_cell_type("TRELLIS_FF"));
	assert(verilog::netlist_graph_analyzer::is_ram_cell_type("DP16KD"));
	assert(verilog::netlist_graph_analyzer::is_ram_cell_type("PDPW16KD"));
	assert(verilog::netlist_graph_analyzer::is_ram_cell_type("TRELLIS_DPR16X4"));
	assert(verilog::netlist_graph_analyzer::is_sequential_cell_type("DP16KD"));
	assert(verilog::netlist_graph_analyzer::is_clock_pin("DP16KD", "CLKA"));
	assert(verilog::netlist_graph_analyzer::is_clock_pin("TRELLIS_DPR16X4", "WCK"));

	// ECP5 CCU2C carry-chain intermediate net-name collapsing
	assert(verilog::yosys_netlist_reader::normalize_net_name(
	           "u_alu.sum_CCU2C_COUT_CIN_CCU2C_COUT_CIN_CCU2C_S0") == "u_alu.sum");
	assert(verilog::yosys_netlist_reader::normalize_net_name(
	           "u_cpu.pc_TRELLIS_FF_Q_LUT4_Z") == "u_cpu.pc");

	// Deeply nested $readmemh("src/a/b/c/foo.hex", mem) resolves relative to project_root
	fs::path deep_sv = proj / "src" / "a" / "b" / "c" / "rom.sv";
	fs::path deep_hex = proj / "src" / "a" / "b" / "c" / "foo.hex";
	write_text_file(deep_hex, "deadbeef\n");
	write_text_file(deep_sv, "module rom; reg [31:0] m[0:0]; initial $readmemh(\"src/a/b/c/foo.hex\", m); endmodule\n");
	fs::path stage_work = tmp_dir / "stage_deep_readmem";
	fs::remove_all(stage_work, ec);
	fs::create_directories(stage_work, ec);
	std::vector<std::string> deep_srcs = {deep_sv.string()};
	auto staged = verilog::verilog_module_scanner::stage_readmem_files(deep_srcs, stage_work, proj);
	assert(staged.size() == 1);
	assert(staged[0] == "src/a/b/c/foo.hex");
	assert(fs::is_regular_file(stage_work / "src" / "a" / "b" / "c" / "foo.hex", ec));
	fs::remove_all(stage_work, ec);

	fs::remove_all(proj, ec);
}

void test_formal_parallel_workdir_and_task_locks(const fs::path &tmp_dir)
{
	// 1. Unique per-invocation workdirs prevent parallel prove + cover (or prove + prove)
	//    on the same module from colliding on the shared SBY workdir.
	const fs::path root = tmp_dir / "sby_formal";
	const fs::path w_prove1 = tools::verilog_formal_tool::make_unique_formal_workdir(root, "cpu_mmu", "prove");
	const fs::path w_cover1 = tools::verilog_formal_tool::make_unique_formal_workdir(root, "cpu_mmu", "cover");
	const fs::path w_prove2 = tools::verilog_formal_tool::make_unique_formal_workdir(root, "cpu_mmu", "prove");
	assert(w_prove1 != w_cover1);
	assert(w_prove1 != w_prove2);
	assert(w_cover1 != w_prove2);
	assert(w_prove1.parent_path() == root);
	assert(w_prove1.filename().string().find("cpu_mmu_prove_") == 0);
	assert(w_cover1.filename().string().find("cpu_mmu_cover_") == 0);

	// 2. Disjoint tasks (prove vs cover) on the same module must NOT block each other.
	const std::vector<std::string> prove_tasks = {"prove"};
	const std::vector<std::string> cover_tasks = {"cover"};
	const std::vector<std::string> all_tasks = {"bmc", "cover"};
	{
		auto lock_prove = tools::verilog_formal_tool::acquire_formal_task_locks("/proj/a", "cpu_mmu", prove_tasks);
		std::atomic<bool> cover_acquired{false};
		std::thread t_cover([&]() {
			auto lock_cover = tools::verilog_formal_tool::acquire_formal_task_locks("/proj/a", "cpu_mmu", cover_tasks);
			cover_acquired.store(true);
		});
		t_cover.join();
		assert(cover_acquired.load());
	}

	// 3. Overlapping tasks (all={bmc,cover} vs cover) on the same module MUST serialize cleanly.
	std::atomic<bool> second_entered{false};
	std::atomic<bool> first_released{false};
	{
		auto lock_all = tools::verilog_formal_tool::acquire_formal_task_locks("/proj/a", "cpu_mmu", all_tasks);
		std::thread t_overlap([&]() {
			auto lock_cov = tools::verilog_formal_tool::acquire_formal_task_locks("/proj/a", "cpu_mmu", cover_tasks);
			assert(first_released.load());
			second_entered.store(true);
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		assert(!second_entered.load());
		first_released.store(true);
		lock_all.locks.clear();
		t_overlap.join();
	}
	assert(second_entered.load());

	// 4. One-shot timeout pragma hint fires once per session and suppresses repeats.
	tools::verilog_formal_tool::reset_session_hints_for_test();
	std::string h1 = tools::verilog_formal_tool::maybe_format_timeout_pragma_hint(600, "formal/cpu_mmu_props.sv");
	assert(h1.find("// formal: timeout=1200") != std::string::npos);
	assert(h1.find("formal/cpu_mmu_props.sv") != std::string::npos);
	std::string h2 = tools::verilog_formal_tool::maybe_format_timeout_pragma_hint(600, "formal/cpu_mmu_props.sv");
	assert(h2.empty());
	tools::verilog_formal_tool::reset_session_hints_for_test();
}

void test_artix7_xc7_target_support(const fs::path &sandbox_base)
{
	// 1. fpga_project_settings accepts xc7, artix7, and xilinx targets.
	assert(verilog::fpga_project_settings::is_valid_target("xc7"));
	assert(verilog::fpga_project_settings::is_valid_target("artix7"));
	assert(verilog::fpga_project_settings::is_valid_target("xilinx"));

	const fs::path proj_dir = sandbox_base / "xc7_proj";
	std::error_code ec;
	fs::create_directories(proj_dir, ec);

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::write);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;

	// 2. verilog_project_settings_validator accepts xc7, artix7, xilinx.
	tools::verilog_project_settings_validator settings_val;
	std::string err;
	for (const char *tgt : {"xc7", "artix7", "xilinx"}) {
		assert(settings_val.validate_args(
			nlohmann::json{{"action", "set"}, {"target", tgt}}, ctx, err));
	}

	// 3. verilog_logic_depth_validator & verilog_update_timing_validator accept XC7 and aliases.
	tools::verilog_logic_depth_validator depth_val;
	tools::verilog_update_timing_validator timing_val;
	for (const char *tgt : {"XC7", "xc7", "artix7", "Artix-7", "xilinx"}) {
		assert(depth_val.validate_args(
			nlohmann::json{{"module", "alu"}, {"target", tgt}}, ctx, err));
		assert(timing_val.validate_args(
			nlohmann::json{{"path", "."}, {"target", tgt}}, ctx, err));
	}

	// 4. yosys_netlist_reader::normalize_net_name strips Xilinx 7-series techmap suffixes.
	assert(verilog::yosys_netlist_reader::normalize_net_name("alu_sum_CARRY4_CO_CARRY4_CI") == "alu_sum");
	assert(verilog::yosys_netlist_reader::normalize_net_name("dec_valid_LUT6_O_LUT6_I0") == "dec_valid");
	assert(verilog::yosys_netlist_reader::normalize_net_name("pipe_q_FDRE_Q") == "pipe_q");
	assert(verilog::yosys_netlist_reader::normalize_net_name("mux_out_MUXF7_O_MUXF8_I0") == "mux_out");
}

void test_sv_package_ordering_hierarchy_and_slang(const fs::path & /*sandbox_base*/)
{
	// Place under current working directory (not /tmp) so systemd-run PrivateTmp sandboxes
	// inside execute_command_sync can see the test RTL files when running yosys -m slang.
	const fs::path proj_dir = fs::current_path() / ".turbostar_test_sv_pkg";
	std::error_code ec;
	fs::remove_all(proj_dir, ec);
	struct scoped_dir_cleanup {
		fs::path dir;
		~scoped_dir_cleanup()
		{
			std::error_code rm_ec;
			fs::remove_all(dir, rm_ec);
		}
	} cleanup{proj_dir};

	const fs::path src_dir = proj_dir / "src";
	const fs::path z_pkg = src_dir / "z_types_pkg.sv";
	const fs::path m_pkg = src_dir / "m_ops_pkg.sv";
	const fs::path a_mod = src_dir / "a_alu.sv";
	const fs::path other_mod = src_dir / "b_unrelated.sv";

	write_text_file(z_pkg,
		"package z_types_pkg;\n"
		"  typedef struct packed {\n"
		"    logic valid;\n"
		"    logic [3:0] tag;\n"
		"  } pkt_t;\n"
		"endpackage\n");
	write_text_file(m_pkg,
		"package m_ops_pkg;\n"
		"  import z_types_pkg::*;\n"
		"  localparam logic [3:0] TAG_INC = 4'd1;\n"
		"endpackage\n");
	write_text_file(a_mod,
		"module a_alu import z_types_pkg::*, m_ops_pkg::*; (\n"
		"  input logic clk,\n"
		"  input logic [3:0] in_tag,\n"
		"  output pkt_t out_pkt\n"
		");\n"
		"  always_ff @(posedge clk) begin\n"
		"    out_pkt <= '{valid: 1'b1, tag: in_tag + TAG_INC};\n"
		"  end\n"
		"endmodule\n");
	write_text_file(other_mod,
		"module b_unrelated(input logic x, output logic y);\n"
		"  assign y = ~x;\n"
		"endmodule\n");

	// 1. find_synthesizable_files orders packages before modules AND respects inter-package import order
	//    (z_types_pkg.sv before m_ops_pkg.sv despite 'z' > 'm', and both before a_alu.sv / b_unrelated.sv).
	std::vector<std::string> files = verilog::verilog_module_scanner::find_synthesizable_files(proj_dir);
	assert(files.size() == 4);
	assert(fs::path(files[0]).filename() == "z_types_pkg.sv");
	assert(fs::path(files[1]).filename() == "m_ops_pkg.sv");
	assert(fs::path(files[2]).filename() == "a_alu.sv");
	assert(fs::path(files[3]).filename() == "b_unrelated.sv");

	// 2. collect_hierarchy_sources includes package-only files (ordered first) + target hierarchy,
	//    excludes unrelated modules, and returns empty for unknown modules.
	auto discovered = verilog::verilog_module_scanner::discover_modules_in_files(files);
	std::vector<std::string> hier_srcs =
	    verilog::verilog_module_scanner::collect_hierarchy_sources("a_alu", files, discovered);
	assert(hier_srcs.size() == 3);
	assert(fs::path(hier_srcs[0]).filename() == "z_types_pkg.sv");
	assert(fs::path(hier_srcs[1]).filename() == "m_ops_pkg.sv");
	assert(fs::path(hier_srcs[2]).filename() == "a_alu.sv");

	std::vector<std::string> missing_srcs =
	    verilog::verilog_module_scanner::collect_hierarchy_sources("does_not_exist", files, discovered);
	assert(missing_srcs.empty());

	// 3. If yosys -m slang is installed, verify netlist_graph_analyzer synthesizes SV package +
	//    typedef struct packed + named assignment pattern ('{valid: ..., tag: ...}) end-to-end.
	std::string yosys_bin = verilog::fpga_project_settings::detect_system_tools("", false).yosys_path;
	if (!yosys_bin.empty() && verilog::fpga_project_settings::yosys_supports_slang(yosys_bin)) {
		verilog::netlist_graph_analyzer analyzer;
		std::string synth_err;
		bool ok = analyzer.synthesize_and_load("a_alu", hier_srcs, "Generic LUT4", synth_err, 60);
		if (!ok) {
			std::cerr << "test_sv_package_ordering_hierarchy_and_slang synth_err: " << synth_err << "\n";
		}
		assert(ok);
	}
}

void test_vcd_search_condition_and_scope(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "vcd_search_proj";
	const fs::path vcd_file = proj_dir / "wave" / "dump.vcd";
	write_text_file(vcd_file, "$timescale 1ns $end\n$enddefinitions $end\n#0\n");

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::read);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;

	tools::vcd_search_validator val;
	std::string err;

	// Exact shorthand form: condition + scope
	assert(val.validate_args(
		nlohmann::json{
			{"path", "wave/dump.vcd"},
			{"condition", "cur_ip == 0x26"},
			{"scope", "cpu386_stack_tb.dut32.u_pipe_fetch"}
		},
		ctx, err));

	// Multi-clause && expression
	assert(val.validate_args(
		nlohmann::json{
			{"path", "wave/dump.vcd"},
			{"condition", "valid == 1 && cur_ip == 0x26"}
		},
		ctx, err));

	// Malformed condition (missing operator) must fail validation cleanly
	assert(!val.validate_args(
		nlohmann::json{
			{"path", "wave/dump.vcd"},
			{"condition", "cur_ip_without_value"}
		},
		ctx, err));
}

void test_verilog_simulate_plusargs_validation(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "sim_plusargs_proj";
	std::error_code ec;
	fs::create_directories(proj_dir, ec);

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::read);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;

	tools::verilog_simulate_validator val;
	std::string err;

	// Valid plusargs (also verify harness-injected 'toolSummary' is silently ignored and not advertised)
	assert(!val.get_parameters_schema()["properties"].contains("toolSummary"));
	assert(val.validate_args(
		nlohmann::json{
			{"plusargs", nlohmann::json::array({"+VCD_START=10000", "+VCD_END=10200", "+TRACE_FILE=wave/out.vcd"})},
			{"toolSummary", "Run windowed VCD simulation"}
		},
		ctx, err));

	// Missing '+' prefix rejected
	assert(!val.validate_args(
		nlohmann::json{{"plusargs", nlohmann::json::array({"VCD_START=10000"})}},
		ctx, err));

	// Shell injection metacharacters rejected
	assert(!val.validate_args(
		nlohmann::json{{"plusargs", nlohmann::json::array({"+VCD_START=10;id"})}},
		ctx, err));
	assert(!val.validate_args(
		nlohmann::json{{"plusargs", nlohmann::json::array({"+VCD_START=$(whoami)"})}},
		ctx, err));

	// MCP/agent mode caps timeout_sec at 3600 (default 600); CLI mode allows up to 86400 (default 86400)
	assert(ctx.default_tool_timeout_sec() == 600);
	assert(!val.validate_args(nlohmann::json{{"timeout_sec", 7200}}, ctx, err));
	ctx.is_cli_mode = true;
	assert(ctx.default_tool_timeout_sec() == 86400);
	assert(val.validate_args(nlohmann::json{{"timeout_sec", 7200}}, ctx, err));

	// no_flatten & no_abc9 options round-trip in turbostar.json, are accepted by settings/compile/pnr_timing/logic_depth,
	// and build_yosys_fpga_synth_script generates the expected Yosys 0.71+ map_luts split pipelines.
	{
		sec.add_allowed_root(proj_dir, agentlib::access_type::write);
		ctx.fs_security = sec;

		verilog::fpga_target_config cfg;
		cfg.target = "ecp5";
		cfg.no_flatten = true;
		cfg.no_abc9 = true;
		std::string used_path, save_err;
		assert(verilog::fpga_project_settings::save_to_project(proj_dir.string(), cfg, used_path, save_err));
		verilog::fpga_target_config loaded;
		std::string load_err;
		assert(verilog::fpga_project_settings::load_from_project(proj_dir.string(), loaded, load_err));
		assert(loaded.no_flatten);
		assert(loaded.no_abc9);

		tools::verilog_project_settings_validator ps_val;
		tools::verilog_compile_validator cmp_val;
		tools::verilog_pnr_timing_validator pnr_val;
		tools::verilog_logic_depth_validator ld_val;
		assert(ps_val.validate_args(nlohmann::json{{"no_flatten", true}, {"no_abc9", true}}, ctx, err));
		assert(cmp_val.validate_args(nlohmann::json{{"no_flatten", true}, {"no_abc9", true}}, ctx, err));
		assert(pnr_val.validate_args(nlohmann::json{{"no_flatten", true}, {"no_abc9", true}}, ctx, err));
		assert(ld_val.validate_args(nlohmann::json{{"module", "alu"}, {"no_flatten", true}, {"no_abc9", true}}, ctx, err));

		// Default ECP5 (abc9, flat)
		const std::string ecp5_def = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = "ecp5",
		    .top_module = "top",
		    .quoted_out_json = "\"out.json\"",
		    .safe_yosys_args = "",
		    .no_flatten = false,
		    .no_abc9 = false,
		    .run_check = true,
		});
		assert(ecp5_def == "synth_ecp5 -abc9 -top top -json \"out.json\"; check");

		// ECP5 no_abc9 (splits around map_luts, no -abc9 flag)
		const std::string ecp5_noabc9 = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = "ecp5",
		    .top_module = "top",
		    .quoted_out_json = "\"out.json\"",
		    .safe_yosys_args = "",
		    .no_flatten = false,
		    .no_abc9 = true,
		    .run_check = false,
		});
		assert(ecp5_noabc9.find("-abc9") == std::string::npos);
		assert(ecp5_noabc9.find("synth_ecp5 -top top -run :map_luts") != std::string::npos);
		assert(ecp5_noabc9.find("techmap -map +/lattice/latches_map.v; abc -lut 4; clean") != std::string::npos);
		assert(ecp5_noabc9.find("synth_ecp5 -top top -run map_cells: -json \"out.json\"") != std::string::npos);

		// ECP5 no_abc9 + no_flatten + run_check
		const std::string ecp5_both = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = "ecp5",
		    .top_module = "top",
		    .quoted_out_json = "\"out.json\"",
		    .safe_yosys_args = "",
		    .no_flatten = true,
		    .no_abc9 = true,
		    .run_check = true,
		});
		assert(ecp5_both.find("synth_ecp5 -noflatten -top top -run :map_luts") != std::string::npos);
		assert(ecp5_both.find("synth_ecp5 -noflatten -top top -run map_cells:; flatten; opt_clean; check; write_json \"out.json\"") != std::string::npos);

		// XC7 no_abc9 uses abc -lut 6 and resumes at finalize:
		const std::string xc7_noabc9 = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = "XC7",
		    .top_module = "top",
		    .quoted_out_json = "\"out.json\"",
		    .safe_yosys_args = "",
		    .no_flatten = false,
		    .no_abc9 = true,
		    .run_check = false,
		});
		assert(xc7_noabc9.find("abc -lut 6") != std::string::npos);
		assert(xc7_noabc9.find("-run finalize:") != std::string::npos);

		// Generic target returns empty string so callers use generic LUT4/LUT6 pipeline
		const std::string gen = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = "Generic LUT4",
		    .top_module = "top",
		    .quoted_out_json = "\"out.json\"",
		    .safe_yosys_args = "",
		    .no_flatten = false,
		    .no_abc9 = false,
		    .run_check = false,
		});
		assert(gen.empty());
	}
}

void test_yosys_ooc_synthesizer()
{
	using verilog::yosys_ooc_synthesizer;

	// 1. RTLIL module parser & transitive slice extraction
	const std::string sample_rtlil =
	    "autoidx 10\n"
	    "attribute \\src \"a.sv:1\"\n"
	    "module \\leaf$top.u0.u_leaf\n"
	    "  wire input 1 \\a\n"
	    "end\n"
	    "attribute \\src \"b.sv:1\"\n"
	    "module \\mid$top.u0\n"
	    "  cell \\leaf$top.u0.u_leaf \\u_leaf\n"
	    "  end\n"
	    "end\n"
	    "module \\other$top.u1\n"
	    "  wire output 1 \\y\n"
	    "end\n";
	auto parsed = yosys_ooc_synthesizer::parse_rtlil_modules(sample_rtlil);
	assert(parsed.size() == 3);
	assert(parsed.contains("leaf$top.u0.u_leaf"));
	assert(parsed.contains("mid$top.u0"));
	assert(parsed.contains("other$top.u1"));
	assert(parsed["mid$top.u0"].find("attribute \\src \"b.sv:1\"") != std::string::npos);

	std::map<std::string, std::vector<std::string>> children{
	    {"mid$top.u0", {"leaf$top.u0.u_leaf"}},
	};
	std::string slice = yosys_ooc_synthesizer::extract_module_slice(parsed, children, "mid$top.u0");
	assert(slice.find("module \\leaf$top.u0.u_leaf") != std::string::npos);
	assert(slice.find("module \\mid$top.u0") != std::string::npos);
	assert(slice.find("other$top.u1") == std::string::npos);
	assert(yosys_ooc_synthesizer::hash_cache_key(slice).size() == 32);

	// 2. Display name & progress formatting (single outstanding module explicitly named!)
	assert(yosys_ooc_synthesizer::format_display_name("cpu_decode$fenrus86_core.u_dec") == "cpu_decode (u_dec)");
	assert(yosys_ooc_synthesizer::format_display_name("cpu_alu") == "cpu_alu");

	std::set<std::string> one_active{"cpu_decode (u_dec)"};
	assert(yosys_ooc_synthesizer::format_progress_message(11, 12, 5, one_active) ==
	       "OOC synth 11/12, 5 cached (waiting on: cpu_decode (u_dec))");

	std::set<std::string> three_active{"cpu_alu (u_alu)", "cpu_decode (u_dec)", "cpu_rob (u_rob)"};
	assert(yosys_ooc_synthesizer::format_progress_message(4, 12, 0, three_active) ==
	       "OOC synth 4/12 (running: cpu_alu (u_alu), cpu_decode (u_dec), +1 more)");

	// 3. End-to-end real-Yosys OOC test with non-default parameterized submodules + warm cache verification
	const auto sys_tools = verilog::fpga_project_settings::detect_system_tools("", false);
	if (!sys_tools.yosys_path.empty()) {
		// Place E2E scratch files under the project directory (not /tmp) so systemd-run PrivateTmp=true can access them.
		const fs::path ooc_dir =
		    fs::current_path() / std::format(".turbostar_ooc_test_{}", static_cast<long>(getpid()));
		std::error_code ooc_ec;
		fs::remove_all(ooc_dir, ooc_ec);
		struct ooc_test_cleanup {
			fs::path dir;
			~ooc_test_cleanup()
			{
				std::error_code ec;
				fs::remove_all(dir, ec);
			}
		} ooc_cleanup{ooc_dir};
		const fs::path ooc_cache = ooc_dir / "cache";
		fs::create_directories(ooc_dir, ooc_ec);
		const fs::path sv_path = ooc_dir / "top.sv";
		write_text_file(sv_path,
		                "module sub_param #(parameter int W = 8) (\n"
		                "  input logic clk,\n"
		                "  input logic [W-1:0] a, b,\n"
		                "  output logic [W-1:0] y\n"
		                ");\n"
		                "  logic [W-1:0] r;\n"
		                "  always_ff @(posedge clk) r <= (a + b) ^ (a & b);\n"
		                "  assign y = r;\n"
		                "endmodule\n"
		                "module top(\n"
		                "  input logic clk,\n"
		                "  input logic [7:0] a8, b8,\n"
		                "  input logic [15:0] a16, b16,\n"
		                "  output logic [7:0] y8,\n"
		                "  output logic [15:0] y16\n"
		                ");\n"
		                "  sub_param #(.W(8))  u8 (.clk(clk), .a(a8),  .b(b8),  .y(y8));\n"
		                "  sub_param #(.W(16)) u16(.clk(clk), .a(a16), .b(b16), .y(y16));\n"
		                "endmodule\n");

		std::vector<std::string> sources{sv_path.string()};
		const bool use_slang = verilog::fpga_project_settings::yosys_supports_slang(sys_tools.yosys_path);
		const fs::path out_json_1 = ooc_dir / "out1.json";
		std::vector<std::string> progress_msgs;

		verilog::yosys_ooc_result res1;
		bool ok1 = yosys_ooc_synthesizer::synthesize(
		    verilog::yosys_ooc_options{
		        .yosys_bin = sys_tools.yosys_path,
		        .use_slang = use_slang,
		        .yosys_inc_flags = "",
		        .source_files = sources,
		        .target = "ecp5",
		        .top_module = "top",
		        .out_json_path = out_json_1.string(),
		        .safe_yosys_args = "",
		        .no_abc9 = false,
		        .run_check = true,
		        .timeout_sec = 60,
		        .min_ooc_cells = 1,
		        .cache_dir = ooc_cache.string(),
		        .is_cancelled = nullptr,
		        .on_progress = [&](int64_t, int64_t, std::string_view stage) {
			        progress_msgs.emplace_back(stage);
		        },
		    },
		    res1);
		if (!ok1) {
			std::cerr << "OOC test failed: used_ooc=" << res1.used_ooc
			          << " yosys=" << sys_tools.yosys_path
			          << " use_slang=" << use_slang
			          << " failed_mod=" << res1.failed_module
			          << " err=" << res1.error << "\n"
			          << res1.combined_log << "\n";
		}
		assert(ok1);
		assert(res1.ok);
		assert(res1.used_ooc);
		assert(res1.total_submodules == 2);
		assert(res1.cache_hits == 0);
		assert(res1.synthesized == 2);
		assert(res1.combined_log.find("did not match any module") == std::string::npos);
		assert(fs::exists(out_json_1));
		bool saw_waiting_on = false;
		for (const auto &m : progress_msgs) {
			if (m.find("waiting on:") != std::string::npos) {
				saw_waiting_on = true;
			}
		}
		assert(saw_waiting_on);

		// Verify linked flat JSON loads cleanly in netlist_graph_analyzer
		verilog::netlist_graph_analyzer nga;
		std::string load_err;
		assert(nga.load_from_file(out_json_1.string(), load_err, "top"));

		// Second run with same RTL should hit 100% OOC cache (0 submodules re-synthesized)
		const fs::path out_json_2 = ooc_dir / "out2.json";
		verilog::yosys_ooc_result res2;
		bool ok2 = yosys_ooc_synthesizer::synthesize(
		    verilog::yosys_ooc_options{
		        .yosys_bin = sys_tools.yosys_path,
		        .use_slang = use_slang,
		        .yosys_inc_flags = "",
		        .source_files = sources,
		        .target = "ecp5",
		        .top_module = "top",
		        .out_json_path = out_json_2.string(),
		        .safe_yosys_args = "",
		        .no_abc9 = false,
		        .run_check = true,
		        .timeout_sec = 60,
		        .min_ooc_cells = 1,
		        .cache_dir = ooc_cache.string(),
		        .is_cancelled = nullptr,
		        .on_progress = nullptr,
		    },
		    res2);
		assert(ok2);
		assert(res2.ok);
		assert(res2.used_ooc);
		assert(res2.total_submodules == 2);
		assert(res2.cache_hits == 2);
		assert(res2.synthesized == 0);

		// Concurrent OOC runs on the same design & cold cache (e.g. verilog_area_info + verilog_pnr_timing)
		// must coalesce cleanly via single-flight deduplication without colliding on temp files.
		const fs::path conc_cache = ooc_dir / "conc_cache";
		const fs::path out_c1 = ooc_dir / "out_c1.json";
		const fs::path out_c2 = ooc_dir / "out_c2.json";
		verilog::yosys_ooc_result rc1, rc2;
		bool ok_c1 = false, ok_c2 = false;
		std::thread t1([&]() {
			ok_c1 = yosys_ooc_synthesizer::synthesize(
			    verilog::yosys_ooc_options{
			        .yosys_bin = sys_tools.yosys_path,
			        .use_slang = use_slang,
			        .yosys_inc_flags = "",
			        .source_files = sources,
			        .target = "ecp5",
			        .top_module = "top",
			        .out_json_path = out_c1.string(),
			        .safe_yosys_args = "",
			        .no_abc9 = false,
			        .run_check = true,
			        .timeout_sec = 60,
			        .min_ooc_cells = 1,
			        .cache_dir = conc_cache.string(),
			        .is_cancelled = nullptr,
			        .on_progress = nullptr,
			    },
			    rc1);
		});
		std::thread t2([&]() {
			ok_c2 = yosys_ooc_synthesizer::synthesize(
			    verilog::yosys_ooc_options{
			        .yosys_bin = sys_tools.yosys_path,
			        .use_slang = use_slang,
			        .yosys_inc_flags = "",
			        .source_files = sources,
			        .target = "ecp5",
			        .top_module = "top",
			        .out_json_path = out_c2.string(),
			        .safe_yosys_args = "",
			        .no_abc9 = false,
			        .run_check = true,
			        .timeout_sec = 60,
			        .min_ooc_cells = 1,
			        .cache_dir = conc_cache.string(),
			        .is_cancelled = nullptr,
			        .on_progress = nullptr,
			    },
			    rc2);
		});
		t1.join();
		t2.join();
		assert(ok_c1 && rc1.ok && fs::exists(out_c1));
		assert(ok_c2 && rc2.ok && fs::exists(out_c2));
		// Total synthesized across both concurrent callers should not exceed 2 (shared via single-flight!)
		assert(rc1.synthesized + rc2.synthesized == 2);
	}
}

void test_verilog_area_info(const fs::path &tmp_dir)
{
	using verilog::area_analysis_report;
	using verilog::verilog_area_analyzer;

	// 1. Device capacity lookup
	auto cap85 = verilog_area_analyzer::lookup_device_capacity("ecp5", "--85k");
	assert(cap85.valid() && cap85.luts == 83640 && cap85.brams == 208 && cap85.dsps == 156);
	auto cap_ice = verilog_area_analyzer::lookup_device_capacity("ice40", "hx8k");
	assert(cap_ice.valid() && cap_ice.luts == 7680);
	auto cap_xc7 = verilog_area_analyzer::lookup_device_capacity("xc7", "xc7a100t");
	assert(cap_xc7.valid() && cap_xc7.luts == 63400);

	// 2. Mapped netlist analysis (post-flatten per-instance, netnames fallback, control sets, split src)
	const fs::path area_dir = tmp_dir / "area_unit";
	const fs::path src_file = area_dir / "src" / "alu.sv";
	write_text_file(src_file,
	                "module alu;\n"
	                "  assign y = a ^ b;\n"
	                "  assign z = a + b;\n"
	                "endmodule\n");

	nlohmann::json mapped_j = {
	    {"modules", {
	        {"top", {
	            {"attributes", {{"top", "00000000000000000000000000000001"}}},
	            {"netnames", {
	                {"u_alu.y", {{"bits", {10}}}},
	            }},
	            {"cells", {
	                {"u_alu.$abc$1$lut0", {
	                    {"type", "LUT4"},
	                    {"attributes", {{"src", src_file.string() + ":2.3-2.20|" + src_file.string() + ":3.3-3.20"}}},
	                    {"connections", {{"Z", {11}}}}
	                }},
	                {"$abc$2$anon_lut", {
	                    {"type", "LUT4"},
	                    {"attributes", {{"src", src_file.string() + ":2.3-2.20"}}},
	                    {"connections", {{"Z", {10}}}}
	                }},
	                {"u_alu.r0", {
	                    {"type", "TRELLIS_FF"},
	                    {"attributes", {{"src", src_file.string() + ":3.3-3.20"}}},
	                    {"connections", {{"CLK", {1}}, {"LSR", {2}}, {"CE", {3}}}}
	                }},
	                {"u_alu.r1", {
	                    {"type", "TRELLIS_FF"},
	                    {"attributes", {{"src", src_file.string() + ":3.3-3.20"}}},
	                    {"connections", {{"CLK", {1}}, {"LSR", {4}}, {"CE", {3}}}}
	                }},
	                {"u_mem.bram0", {
	                    {"type", "DP16KD"},
	                    {"connections", {}}
	                }},
	                {"u_fetch.dpr0", {
	                    {"type", "TRELLIS_DPR16X4"},
	                    {"connections", {}}
	                }},
	                {"top_mux0", {
	                    {"type", "PFUMX"},
	                    {"connections", {}}
	                }},
	            }}
	        }}
	    }}
	};

	// Regression: anonymous LUT4 without cell src gets attributed via driven net's src in netnames
	mapped_j["modules"]["top"]["netnames"]["u_alu.y"]["attributes"] = {{"src", src_file.string() + ":2.3-2.20"}};
	mapped_j["modules"]["top"]["cells"]["$abc$2$anon_lut"].erase("attributes");

	area_analysis_report rep;
	rep.target = "ecp5";
	rep.device = "85k";
	rep.capacity = cap85;
	std::string err;
	assert(verilog_area_analyzer::analyze_mapped_netlist(mapped_j, "top", area_dir.string(), rep, err));
	assert(rep.totals.luts == 2);
	assert(rep.totals.ffs == 2);
	assert(rep.totals.brams == 1);   // Only DP16KD counts as BRAM, NOT TRELLIS_DPR16X4
	assert(rep.totals.lutrams == 1); // TRELLIS_DPR16X4 counted separately as LUTRAM
	assert(rep.totals.muxes == 1);
	assert(rep.totals.control_sets == 2); // Two distinct LSR nets (2 vs 4)

	// u_alu gets both its prefixed LUT and the anonymous $abc$ LUT via netnames fallback
	assert(!rep.instances.empty());
	assert(rep.instances[0].instance_name == "u_alu");
	assert(rep.instances[0].luts == 2);
	assert(rep.instances[0].ffs == 2);
	assert(rep.instances[0].control_sets == 2);

	// Line 2 got 0.5 + 1.0 = 1.5 weighted LUTs and loaded the RTL snippet
	assert(!rep.hotspots.empty());
	assert(rep.hotspots[0].line == 2);
	assert(rep.hotspots[0].weighted_luts > 1.4 && rep.hotspots[0].weighted_luts < 1.6);
	assert(rep.hotspots[0].snippet.find("assign y = a ^ b;") != std::string::npos);

	// 3. Pre-ABC smell detection ($pmux crossbar + missed RAM hints)
	nlohmann::json pre_abc_j = {
	    {"modules", {
	        {"lsq_8$top.u_lsq", {
	            {"cells", {
	                {"$procmux$99", {
	                    {"type", "$pmux"},
	                    {"parameters", {{"WIDTH", 32}, {"S_WIDTH", 16}}},
	                    {"attributes", {{"src", src_file.string() + ":2.3-2.20"}}}
	                }},
	                {"$procmux$100", {
	                    {"type", "$pmux"},
	                    {"parameters", {{"WIDTH", 32}, {"S_WIDTH", 16}}},
	                    {"attributes", {{"src", src_file.string() + ":2.3-2.20"}}}
	                }},
	                {"$mem$rf", {
	                    {"type", "$mem_v2"},
	                    {"parameters", {{"MEMID", "\\regfile"}, {"WIDTH", 32}, {"SIZE", 64},
	                                    {"RD_PORTS", 3}, {"WR_PORTS", 1}, {"RD_CLK_ENABLE", 0}}},
	                    {"attributes", {{"src", src_file.string() + ":3.3-3.20"}}}
	                }},
	                {"$sdff$big", {
	                    {"type", "$sdff"},
	                    {"parameters", {{"WIDTH", 512}}},
	                    {"attributes", {{"src", src_file.string() + ":3.3-3.20"}}}
	                }},
	            }}
	        }}
	    }}
	};
	verilog_area_analyzer::analyze_pre_abc_smells(pre_abc_j, "top", area_dir.string(), rep);
	assert(rep.ran_smell_pass);
	// Two $pmux cells at the same file:line should be aggregated into 1 entry with count == 2
	assert(rep.pmux_smells.size() == 1);
	assert(rep.pmux_smells[0].instance == "u_lsq");
	assert(rep.pmux_smells[0].count == 2);
	assert(rep.pmux_smells[0].width == 64 && rep.pmux_smells[0].choices == 16);
	assert(rep.ram_smells.size() == 2);
	assert(rep.ram_smells[0].total_bits == 2048);
	assert(rep.ram_smells[0].reason.find("async read") != std::string::npos);
	assert(rep.ram_smells[0].reason.find(">2 blocks dual-port BRAM") != std::string::npos);
	assert(rep.ram_smells[1].total_bits == 512);
	assert(rep.ram_smells[1].reason.find("sync reset") != std::string::npos);

	// 4. Snapshot delta tracking
	const fs::path snap_path = area_dir / "area_prev_top.json";
	verilog_area_analyzer::apply_and_update_previous_snapshot(snap_path.string(), rep);
	assert(!rep.has_previous);

	// Simulate shrinking u_alu by 1 LUT
	rep.totals.luts = 1;
	rep.instances[0].luts = 1;
	verilog_area_analyzer::apply_and_update_previous_snapshot(snap_path.string(), rep);
	assert(rep.has_previous);
	assert(rep.totals.delta_luts.has_value() && *rep.totals.delta_luts == -1);
	assert(rep.instances[0].delta_luts.has_value() && *rep.instances[0].delta_luts == -1);

	std::string summary = verilog_area_analyzer::format_summary_markdown(
	    rep, 15, 10, 5, "system://verilog/area.md", "system://verilog/design/top.area.md");
	assert(summary.find("ECP5-85F") != std::string::npos);
	assert(summary.find("LUTRAM") != std::string::npos);
	assert(summary.find("u_alu") != std::string::npos);
	assert(summary.find("-1") != std::string::npos);
	assert(summary.find("2× `$pmux`") != std::string::npos);
	assert(summary.find("Giant `$pmux` Crossbar") != std::string::npos);
	assert(summary.find("Missed RAM Inference") != std::string::npos);
	assert(summary.find("(and `system://verilog/design/top.area.md`)") != std::string::npos);

	// Regression: even with 12 noisy module-level control-set smells, reserved slots keep $pmux & Missed RAM visible
	area_analysis_report crowded = rep;
	for (int i = 0; i < 12; ++i) {
		verilog::instance_area_stats noisy;
		noisy.instance_name = std::format("u_noisy_{}", i);
		noisy.luts = 1000;
		noisy.ffs = 50;
		noisy.control_sets = 24;
		crowded.instances.push_back(noisy);
	}
	std::string crowded_md = verilog_area_analyzer::format_summary_markdown(crowded);
	assert(crowded_md.find("Giant `$pmux` Crossbar") != std::string::npos);
	assert(crowded_md.find("Missed RAM Inference") != std::string::npos);

	// Regression: when abc9 strips all src from mapped LUT4s, pre-ABC fallback populates ~LUTs (est.)
	// AND normalizes per-instance weights to actual mapped LUT4 totals (never wildly inflated).
	// Also: $mul cells in an instance with hard DSPs (MULT18X18D) contribute 0 est. LUTs.
	nlohmann::json pre_abc_dsp_j = pre_abc_j;
	pre_abc_dsp_j["modules"]["lsq_8$top.u_lsq"]["cells"]["$mul$dsp0"] = {
	    {"type", "$mul"},
	    {"parameters", {{"A_WIDTH", 18}, {"B_WIDTH", 18}}},
	    {"attributes", {{"src", src_file.string() + ":1.1-1.10"}}}
	};
	area_analysis_report stripped;
	stripped.module_name = "top";
	stripped.totals.luts = 500;
	stripped.totals.dsps = 1;
	verilog::instance_area_stats lsq_inst;
	lsq_inst.instance_name = "u_lsq";
	lsq_inst.luts = 500;
	lsq_inst.dsps = 1;
	stripped.instances.push_back(lsq_inst);
	verilog_area_analyzer::analyze_pre_abc_smells(pre_abc_dsp_j, "top", area_dir.string(), stripped);
	assert(stripped.hotspots_from_pre_abc);
	assert(!stripped.hotspots.empty());
	double norm_sum = 0.0;
	for (const auto &h : stripped.hotspots) {
		assert(h.line != 1); // $mul on line 1 mapped to hard DSP, must not appear as LUT hotspot
		norm_sum += h.weighted_luts;
	}
	assert(norm_sum > 499.0 && norm_sum < 501.0);

	// 5. Validator security & purity checks
	tools::verilog_area_info_validator area_val;
	assert(area_val.is_pure());
	agentlib::file_security_manager sec;
	sec.set_working_directory(area_dir.string());
	sec.add_allowed_root(area_dir, agentlib::access_type::read);
	agentlib::tool_context ctx;
	ctx.fs_security = sec;
	assert(!area_val.validate_args(nlohmann::json{{"module", "top; !id"}}, ctx, err));
	assert(!area_val.validate_args(nlohmann::json{{"target", "bad_fpga"}}, ctx, err));
	assert(!area_val.validate_args(nlohmann::json{{"module", "lsq_8"}, {"parameters", nlohmann::json{{"BAD;KEY", "8"}}}}, ctx, err));
	assert(!area_val.validate_args(nlohmann::json{{"module", "lsq_8"}, {"parameters", nlohmann::json{{"NUM_SLOTS", "8; !id"}}}}, ctx, err));
	assert(area_val.validate_args(nlohmann::json{{"module", "lsq_8"}, {"target", "ecp5"}, {"smells", true},
	                                             {"parameters", nlohmann::json{{"NUM_SLOTS", "8"}, {"RING_LINES", 8}}}}, ctx, err));

	// 6. Live nextpnr progress line parsing (HeAP, SA, Router2 congestion, Routing arcs, Fmax)
	using verilog::nextpnr_timing_analyzer;
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line(
	           "Info:     at iteration #15, type ALL: wirelen solved = 11915, spread = 19774, legal = 21765; time = 0.07s") ==
	       "HeAP iter 15 (wirelen 21765)");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line(
	           "Info:   at iteration #20: temp = 0.000000, timing cost = 508, wirelen = 17714") ==
	       "SA iter 20 (wirelen 17714)");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line(
	           "Info:   Iteration 42: 310/12400 failed nets, total wirelen = 98210") ==
	       "Router2 iter 42, 310 failed nets");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line(
	           "Info:   iteration 12: 45 overused wires") ==
	       "Router2 iter 12, 45 overused wires");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line("Info: Routing 14485 arcs.") == "Routing 14485 arcs");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line(
	           "Info: Max frequency for clock 'clk': 50.82 MHz (PASS at 50.00 MHz)") == "est. Fmax 50.82 MHz");
	assert(nextpnr_timing_analyzer::parse_nextpnr_progress_line("Info: random unrelated line").empty());

	// 7. Automatic router1/router2 selection (>= 50% -> router2) + alternate probe seed allocation
	{
		// Explicit --router in nextpnr_args is honored unconditionally (no auto-switch, no probe)
		auto p_exp = nextpnr_timing_analyzer::plan_router_strategy("ecp5", "'--router' 'router1'", 82.0, 5);
		assert(p_exp.explicit_override && !p_exp.run_probe && p_exp.primary_seeds == 5 && p_exp.primary_router.empty());

		// < 50% LUTs, asked < 4 -> primary=router1, adds +1 probe with router2
		auto p_low = nextpnr_timing_analyzer::plan_router_strategy("ice40", "", 35.0, 3);
		assert(!p_low.explicit_override && p_low.primary_router == "router1" && p_low.probe_router == "router2");
		assert(p_low.primary_seeds == 3 && p_low.run_probe);

		// >= 50% LUTs, asked == 1 (< 4) -> primary=router2, adds +1 probe with router1
		auto p_hi1 = nextpnr_timing_analyzer::plan_router_strategy("ecp5", "", 50.0, 1);
		assert(p_hi1.primary_router == "router2" && p_hi1.probe_router == "router1");
		assert(p_hi1.primary_seeds == 1 && p_hi1.run_probe);

		// >= 50% LUTs, asked == 4 (>= 4) -> absorbs probe into asked count (3 primary + 1 probe = 4)
		auto p_hi4 = nextpnr_timing_analyzer::plan_router_strategy("ecp5", "", 78.5, 4);
		assert(p_hi4.primary_router == "router2" && p_hi4.probe_router == "router1");
		assert(p_hi4.primary_seeds == 3 && p_hi4.run_probe);

		// >= 50% and <= 85% LUTs, asked == 8 (>= 4) -> 7 primary + 1 probe = 8
		auto p_hi8 = nextpnr_timing_analyzer::plan_router_strategy("ecp5", "", 85.0, 8);
		assert(p_hi8.primary_router == "router2" && p_hi8.primary_seeds == 7 && p_hi8.run_probe);

		// > 85% LUTs -> skip router1 probe completely, all seeds go to router2
		auto p_dense = nextpnr_timing_analyzer::plan_router_strategy("ecp5", "", 88.5, 4);
		assert(p_dense.primary_router == "router2" && !p_dense.run_probe && p_dense.primary_seeds == 4);

		// Generic target -> no router override/probe
		auto p_gen = nextpnr_timing_analyzer::plan_router_strategy("generic", "", 80.0, 4);
		assert(!p_gen.run_probe && p_gen.primary_router.empty() && p_gen.primary_seeds == 4);

		// Verify dynamic cancellation predicate aborts execute_command_sync promptly (< 2s on a 30s sleep)
		std::atomic<bool> cancel_flag{false};
		std::thread canceller([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			cancel_flag.store(true, std::memory_order_release);
		});
		auto t0 = std::chrono::steady_clock::now();
		std::string cancel_out = fs_utils::execute_command_sync(
		    "python3 -c 'import time; time.sleep(30)'", 60,
		    [&]() { return cancel_flag.load(std::memory_order_acquire); });
		canceller.join();
		double cancel_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		assert(cancel_sec < 3.0);
		assert(cancel_out.find("Command cancelled") != std::string::npos);
	}
}

void test_parallel_update_timing(const fs::path & /*tmp_dir*/)
{
	if (verilog::fpga_project_settings::detect_system_tools("", false).yosys_path.empty() &&
	    fs_utils::find_executable("yosys").empty()) {
		return;
	}

	// Place project under cwd rather than /tmp so systemd-run (PrivateTmp=true) can read the .sv files.
	const fs::path proj = fs::current_path() / std::format(".turbostar_ut_parallel_timing_{}", static_cast<long>(getpid()));
	std::error_code ec;
	fs::remove_all(proj, ec);
	fs::create_directories(proj / "src", ec);
	struct scoped_cleanup {
		fs::path p;
		~scoped_cleanup()
		{
			std::error_code rm_ec;
			fs::remove_all(p, rm_ec);
		}
	} cleanup{proj};

	// Two modules in the SAME .sv file (verifies sequential Phase 2 annotation has no write race)
	write_text_file(proj / "src" / "multi_mod.sv",
	                "module mod_a (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [3:0] a,\n"
	                "    output logic [3:0] y\n"
	                ");\n"
	                "    always_ff @(posedge clk) y <= a + 4'd1;\n"
	                "endmodule\n\n"
	                "module mod_b (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [3:0] b,\n"
	                "    output logic [3:0] z\n"
	                ");\n"
	                "    always_ff @(posedge clk) z <= b ^ 4'h5;\n"
	                "endmodule\n");

	write_text_file(proj / "src" / "mod_c.sv",
	                "module mod_c (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [3:0] x,\n"
	                "    output logic [3:0] q\n"
	                ");\n"
	                "    always_ff @(posedge clk) q <= ~x;\n"
	                "endmodule\n");

	write_text_file(proj / "src" / "mod_d.sv",
	                "module mod_d (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [3:0] d,\n"
	                "    output logic [3:0] p\n"
	                ");\n"
	                "    always_ff @(posedge clk) p <= d + 4'd3;\n"
	                "endmodule\n");

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(proj.string());
	ctx.fs_security.add_allowed_root(proj, agentlib::access_type::write);

	tools::verilog_update_timing_validator validator;
	nlohmann::json args = {
	    {"path", (proj / "src").string()},
	    {"target", "Generic LUT4"},
	    {"wait_sec", 60},
	};
	std::string err;
	assert(validator.validate_args(args, ctx, err));
	auto tool = validator.create_tool(args);
	assert(tool != nullptr);

	std::string out = tool->execute(ctx);
	assert(out.find("(4/4 modules)") != std::string::npos);
	assert(out.find("`mod_a`") != std::string::npos);
	assert(out.find("`mod_b`") != std::string::npos);
	assert(out.find("`mod_c`") != std::string::npos);
	assert(out.find("`mod_d`") != std::string::npos);

	auto read_all = [](const fs::path &p) {
		std::ifstream ifs(p);
		return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	};
	const std::string multi_src = read_all(proj / "src" / "multi_mod.sv");
	// Both mod_a and mod_b in multi_mod.sv must be annotated without clobbering each other.
	const size_t pos_b = multi_src.find("module mod_b");
	assert(pos_b != std::string::npos);
	assert(multi_src.substr(0, pos_b).find("// [timing:") != std::string::npos);
	assert(multi_src.substr(pos_b).find("// [timing:") != std::string::npos);
	assert(read_all(proj / "src" / "mod_c.sv").find("// [timing:") != std::string::npos);
	assert(read_all(proj / "src" / "mod_d.sv").find("// [timing:") != std::string::npos);
}

void test_synth_file_pragmas(const fs::path &tmp_dir)
{
	using verilog::fpga_project_settings;

	// 1. Basic tokens, aliases, case-insensitivity, trailing comments, and ignoring `// synthesis`
	{
		auto p = fpga_project_settings::parse_synth_pragmas_from_source(
		    "// synthesis translate_off\n"
		    "//   SYNTH: noflatten, no_abc9 // large core\n"
		    "module foo; endmodule\n");
		assert(p.no_flatten.has_value() && *p.no_flatten == true);
		assert(p.no_abc9.has_value() && *p.no_abc9 == true);
	}
	{
		auto p = fpga_project_settings::parse_synth_pragmas_from_source(
		    "// synth: flatten; abc9\n"
		    "module small_leaf; endmodule\n");
		assert(p.no_flatten.has_value() && *p.no_flatten == false);
		assert(p.no_abc9.has_value() && *p.no_abc9 == false);
	}
	{
		// `// synthesis ...` (Synopsys/IEEE pragma) must NOT be misinterpreted as `// synth:`
		auto p = fpga_project_settings::parse_synth_pragmas_from_source(
		    "// synthesis no_flatten\n"
		    "// normal comment: no_flatten\n"
		    "module bar; endmodule\n");
		assert(!p.no_flatten.has_value());
		assert(!p.no_abc9.has_value());
	}
	{
		// Key=value forms and later line overriding earlier line
		auto p = fpga_project_settings::parse_synth_pragmas_from_source(
		    "// synth: no_flatten=1 no_abc9=true\n"
		    "// synth: no_abc9=false\n");
		assert(p.no_flatten.has_value() && *p.no_flatten == true);
		assert(p.no_abc9.has_value() && *p.no_abc9 == false);
	}

	// 2. Module lookup by stem match and fallback scan
	const fs::path dir = tmp_dir / "synth_pragma_files";
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	const fs::path f1 = dir / "big_core.sv";
	const fs::path f2 = dir / "helpers.sv";
	write_text_file(f1, "// synth: no_flatten\nmodule big_core(input logic a); endmodule\n");
	write_text_file(f2, "// synth: flatten no_abc9\nmodule inner_helper(input logic a); endmodule\n");
	std::vector<std::string> files = {f1.string(), f2.string()};

	auto p_core = fpga_project_settings::parse_synth_pragmas_for_module("big_core", files);
	assert(p_core.no_flatten.has_value() && *p_core.no_flatten == true);
	assert(!p_core.no_abc9.has_value());

	auto p_helper = fpga_project_settings::parse_synth_pragmas_for_module("inner_helper", files);
	assert(p_helper.no_flatten.has_value() && *p_helper.no_flatten == false);
	assert(p_helper.no_abc9.has_value() && *p_helper.no_abc9 == true);

	auto p_missing = fpga_project_settings::parse_synth_pragmas_for_module("does_not_exist", files);
	assert(!p_missing.no_flatten.has_value() && !p_missing.no_abc9.has_value());
}

void test_area_info_git_ref(const fs::path &tmp_dir)
{
	// 1. Validator accepts valid git_ref & aliases, rejects shell injection
	{
		agentlib::tool_context ctx;
		ctx.fs_security.add_allowed_root(tmp_dir, agentlib::access_type::write);
		tools::verilog_area_info_validator val;
		std::string err;

		assert(val.validate_args(nlohmann::json{{"module", "core"}, {"git_ref", "HEAD"}}, ctx, err));
		assert(val.validate_args(nlohmann::json{{"module", "core"}, {"git_ref", "HEAD~1"}}, ctx, err));
		assert(val.validate_args(nlohmann::json{{"module", "core"}, {"ref", "main"}}, ctx, err));
		assert(val.validate_args(nlohmann::json{{"module", "core"}, {"base_ref", "abc1234"}}, ctx, err));
		assert(!val.validate_args(nlohmann::json{{"module", "core"}, {"git_ref", "HEAD; rm -rf /"}}, ctx, err));
		assert(!val.validate_args(nlohmann::json{{"module", "core"}, {"git_ref", "$(whoami)"}}, ctx, err));
	}

	// 2. Snapshot save/apply renders explicit Δ Baseline label
	{
		const fs::path snap = tmp_dir / "area_git_snap_test.json";
		verilog::area_analysis_report base;
		base.module_name = "top";
		base.totals.luts = 100;
		base.totals.ffs = 20;
		verilog::instance_area_stats u0;
		u0.instance_name = "u_alu";
		u0.luts = 60;
		u0.ffs = 12;
		base.instances.push_back(u0);
		verilog::verilog_area_analyzer::save_snapshot_file(snap.string(), base);

		verilog::area_analysis_report cur;
		cur.module_name = "top";
		cur.target = "ecp5";
		cur.totals.luts = 125;
		cur.totals.ffs = 24;
		verilog::instance_area_stats u0_cur;
		u0_cur.instance_name = "u_alu";
		u0_cur.luts = 85;
		u0_cur.ffs = 16;
		cur.instances.push_back(u0_cur);

		assert(verilog::verilog_area_analyzer::apply_snapshot_file(snap.string(), "HEAD (deadbee)", cur));
		assert(cur.has_previous);
		assert(cur.baseline_label == "HEAD (deadbee)");
		assert(cur.totals.delta_luts.has_value() && *cur.totals.delta_luts == 25);
		assert(cur.instances[0].delta_luts.has_value() && *cur.instances[0].delta_luts == 25);

		const std::string md = verilog::verilog_area_analyzer::format_summary_markdown(cur);
		assert(md.find("**Δ Baseline**: `HEAD (deadbee)`") != std::string::npos);
		assert(md.find("+25") != std::string::npos);
	}

	// 3. Live end-to-end git_ref="HEAD" diff on a tiny workspace-local git repo
	if (verilog::fpga_project_settings::detect_system_tools("", false).yosys_path.empty() &&
	    fs_utils::find_executable("yosys").empty()) {
		return;
	}
	if (fs_utils::find_executable("git").empty()) {
		return;
	}

	const fs::path repo = fs::current_path() / std::format(".turbostar_ut_area_git_{}", static_cast<long>(getpid()));
	std::error_code ec;
	fs::remove_all(repo, ec);
	fs::create_directories(repo / "src", ec);
	struct scoped_cleanup {
		fs::path p;
		~scoped_cleanup()
		{
			std::error_code rm_ec;
			fs::remove_all(p, rm_ec);
		}
	} cleanup{repo};

	write_text_file(repo / "src" / "adder_top.sv",
	                "module adder_top (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [7:0] a,\n"
	                "    input  logic [7:0] b,\n"
	                "    output logic [7:0] y\n"
	                ");\n"
	                "    always_ff @(posedge clk) y <= a ^ b;\n"
	                "endmodule\n");

	std::string git_init = fs_utils::execute_command_sync(
	    std::format("git -C {} init -q && git -C {} config user.email test@test && "
	                "git -C {} config user.name test && git -C {} add src/adder_top.sv && "
	                "git -C {} commit -q -m init",
	                fs_utils::escape_shell_arg(repo.string()), fs_utils::escape_shell_arg(repo.string()),
	                fs_utils::escape_shell_arg(repo.string()), fs_utils::escape_shell_arg(repo.string()),
	                fs_utils::escape_shell_arg(repo.string())),
	    15);
	assert(git_init.find("Process exited with code 0") != std::string::npos);

	// Modify working tree to use a significantly larger combinational cone than HEAD
	write_text_file(repo / "src" / "adder_top.sv",
	                "module adder_top (\n"
	                "    input  logic       clk,\n"
	                "    input  logic [7:0] a,\n"
	                "    input  logic [7:0] b,\n"
	                "    output logic [7:0] y\n"
	                ");\n"
	                "    logic [7:0] t;\n"
	                "    assign t = (a + b) ^ (a - b) ^ ((a & b) + 8'h5a);\n"
	                "    always_ff @(posedge clk) y <= t + (a | b);\n"
	                "endmodule\n");

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(repo.string());
	ctx.fs_security.add_allowed_root(repo, agentlib::access_type::write);

	tools::verilog_area_info_validator val;
	nlohmann::json args = {
	    {"module", "adder_top"},
	    {"target", "ecp5"},
	    {"git_ref", "HEAD"},
	    {"smells", false},
	    {"wait_sec", 60},
	};
	std::string err;
	assert(val.validate_args(args, ctx, err));
	auto tool = val.create_tool(args);
	assert(tool != nullptr);
	std::string out = tool->execute(ctx);
	assert(out.find("**Δ Baseline**: `HEAD (") != std::string::npos);
	assert(out.find("[Δ `+") != std::string::npos);
}

void test_asic_tool_and_pdk_detection(const fs::path &tmp_dir)
{
	const fs::path fake_ciel = tmp_dir / "fake_ciel";
	const fs::path real_gf = fake_ciel / "ciel" / "gf180mcu" / "versions" / "deadbeef" / "gf180mcuD";
	const fs::path fake_sky = fake_ciel / "sky130A";
	const fs::path decoy = fake_ciel / "not_a_pdk";
	std::error_code ec;
	fs::remove_all(fake_ciel, ec);
	fs::create_directories(real_gf / "libs.ref" / "gf180mcu_fd_sc_mcu7t5v0", ec);
	fs::create_directories(real_gf / "libs.ref" / "gf180mcu_fd_ip_sram", ec);
	fs::create_symlink(real_gf, fake_ciel / "gf180mcuD", ec);
	fs::create_directories(fake_sky / "libs.ref" / "sky130_fd_sc_hd", ec);
	fs::create_directories(decoy / "libs.ref" / "foo", ec);

	std::vector<std::string> roots = {fake_ciel.string()};
	auto pdks = verilog::fpga_project_settings::detect_installed_pdks(roots);

	const verilog::detected_asic_pdk *gf = nullptr;
	const verilog::detected_asic_pdk *sky = nullptr;
	for (const auto &p : pdks) {
		if (p.name == "gf180mcuD") gf = &p;
		if (p.name == "sky130A") sky = &p;
		assert(p.name != "not_a_pdk");
	}
	assert(gf != nullptr && gf->has_stdcells && gf->has_sram);
	assert(sky != nullptr && sky->has_stdcells && !sky->has_sram);

	// Verify format_summary renders OpenSTA and Installed ASIC PDKs cleanly
	verilog::fpga_target_config cfg;
	verilog::fpga_system_tools tools;
	tools.opensta_path = "/usr/local/bin/sta";
	tools.opensta_version = "3.2.0";
	tools.available_pdks = {*gf, *sky};
	const std::string md = verilog::fpga_project_settings::format_summary(cfg, tools, {});
	assert(md.find("**OpenSTA (`sta`)**: `/usr/local/bin/sta` (3.2.0)") != std::string::npos);
	assert(md.find("**Installed ASIC PDKs**:") != std::string::npos);
	assert(md.find("`gf180mcuD` (stdcells, SRAM)") != std::string::npos);
	assert(md.find("`sky130A` (stdcells)") != std::string::npos);

	// Test ASIC target validation, Liberty resolver, Liberty area parser, and ASIC area report
	assert(verilog::fpga_project_settings::is_asic_target("gf180mcu"));
	assert(verilog::fpga_project_settings::is_asic_target("sky130"));
	assert(verilog::fpga_project_settings::is_asic_target("ihp_sg13g2"));
	assert(verilog::fpga_project_settings::is_valid_target("gf180mcu"));

	const fs::path fake_lib = real_gf / "libs.ref" / "gf180mcu_fd_sc_mcu7t5v0" / "lib" /
	                          "gf180mcu_fd_sc_mcu7t5v0__tt_025C_5v00.lib";
	write_text_file(fake_lib,
	                "library (gf180) {\n"
	                "  cell (gf180mcu_fd_sc_mcu7t5v0__nand2_1) {\n"
	                "    area : 22.0;\n"
	                "  }\n"
	                "  cell (gf180mcu_fd_sc_mcu7t5v0__dffq_1) {\n"
	                "    area : 88.0;\n"
	                "    ff (IQ, IQN) { clocked_on : \"CLK\"; }\n"
	                "  }\n"
	                "}\n");
	const std::string resolved_lib = verilog::fpga_project_settings::resolve_asic_liberty_file("gf180mcu", "", roots);
	assert(resolved_lib == (fake_ciel / "gf180mcuD" / "libs.ref" / "gf180mcu_fd_sc_mcu7t5v0" / "lib" /
	                        "gf180mcu_fd_sc_mcu7t5v0__tt_025C_5v00.lib").string());

	const auto &lib_tbl = verilog::fpga_project_settings::load_liberty_area_table(resolved_lib);
	assert(lib_tbl.cells.contains("gf180mcu_fd_sc_mcu7t5v0__nand2_1"));
	assert(std::abs(lib_tbl.nand2_area_um2 - 22.0) < 1e-6);
	assert(lib_tbl.cells.at("gf180mcu_fd_sc_mcu7t5v0__dffq_1").is_ff);

	const std::string asic_ys = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
	    .target = "gf180mcu",
	    .top_module = "core",
	    .quoted_out_json = "\"out.json\"",
	    .quoted_liberty_file = "\"lib.lib\"",
	    .clock_period_ps = 10000.0,
	});
	assert(asic_ys.find("dfflibmap -liberty \"lib.lib\"") != std::string::npos);
	assert(asic_ys.find("abc -liberty \"lib.lib\" -D 10000") != std::string::npos);
	assert(asic_ys.find("buffer,-N,16;upsize") != std::string::npos);
	assert(asic_ys.find("setattr -unset ram_style t:$mem_v2") != std::string::npos);
	assert(asic_ys.find("memory_libmap -lib ") != std::string::npos);
	assert(asic_ys.find("setattr -unset ram_style t:$mem_v2") < asic_ys.find("memory_libmap -lib "));
	assert(verilog::netlist_graph_analyzer::is_sequential_cell_type("gf180mcu_fd_sc_mcu7t5v0__dffq_1"));
	assert(verilog::netlist_graph_analyzer::is_sequential_cell_type("sky130_fd_sc_hd__dfxtp_1"));
	assert(verilog::netlist_graph_analyzer::is_sequential_cell_type("sg13g2_dfrbp_1"));

	nlohmann::json asic_netlist = {
	    {"modules", {
	        {"core", {
	            {"cells", {
	                {"u_alu.c0", {{"type", "gf180mcu_fd_sc_mcu7t5v0__nand2_1"}}},
	                {"u_alu.c1", {{"type", "gf180mcu_fd_sc_mcu7t5v0__nand2_1"}}},
	                {"u_alu.ff0", {{"type", "gf180mcu_fd_sc_mcu7t5v0__dffq_1"}}},
	                {"u_mem.sram0", {{"type", "TURBOSTAR_ASIC_SRAM_512X8_1R1W"}}},
	                {"u_mem.sram1", {{"type", "TURBOSTAR_ASIC_SRAM_512X8_1R1W"}}},
	            }}
	        }}
	    }}
	};
	verilog::area_analysis_report ar;
	ar.target = "gf180mcu";
	std::string aerr;
	assert(verilog::verilog_area_analyzer::analyze_mapped_netlist(asic_netlist, "core", tmp_dir.string(), ar, aerr, resolved_lib));
	assert(ar.is_asic);
	assert(std::abs(ar.totals.area_um2 - 132.0) < 1e-6);
	assert(std::abs(ar.totals.comb_area_um2 - 44.0) < 1e-6);
	assert(std::abs(ar.totals.seq_area_um2 - 88.0) < 1e-6);
	assert(ar.totals.stdcells == 3 && ar.totals.ffs == 1);
	assert(ar.totals.brams == 2 && ar.totals.sram_area_um2 > 400000.0);
	const std::string asic_md = verilog::verilog_area_analyzer::format_summary_markdown(ar);
	assert(asic_md.find("## ASIC Area Analysis: `core` (gf180mcu") != std::string::npos);
	assert(asic_md.find("132.0 µm²") != std::string::npos);
	assert(asic_md.find("Est. SRAM Macros") != std::string::npos);
	assert(asic_md.find("Total Est. Silicon") != std::string::npos);
	assert(asic_md.find("SRAM (512×8)") != std::string::npos);
	assert(asic_md.find("StdCell /") != std::string::npos);
	assert(asic_md.find("wafer.space GF180 (19.7 mm²)") != std::string::npos);

	// Verify sync-reset $sdff cells in pre-ABC RTLIL populate RstFF% on ASIC even when mapped to plain dffq
	nlohmann::json pre_abc_sdff = {
	    {"modules", {
	        {"alu$core.u_alu", {
	            {"cells", {
	                {"r0", {{"type", "$sdff"}, {"parameters", {{"WIDTH", "00000000000000000000000000000001"}}}}}
	            }}
	        }}
	    }}
	};
	verilog::verilog_area_analyzer::analyze_pre_abc_smells(pre_abc_sdff, "core", tmp_dir.string(), ar);
	assert(ar.totals.resettable_ffs == 1);

	// Test OpenSTA report_checks parser & Markdown formatting
	const std::string sample_sta =
	    "Startpoint: _120_ (rising edge-triggered flip-flop clocked by clk)\n"
	    "Endpoint: _127_ (rising edge-triggered flip-flop clocked by clk)\n"
	    "Path Group: clk\n"
	    "Path Type: max\n"
	    "Fanout     Cap    Slew   Delay    Time   Description\n"
	    "-----------------------------------------------------------------------------\n"
	    "                  0.00    0.00    0.00   clock clk (rise edge)\n"
	    "                  0.00    0.00    0.00 ^ _120_/CLK (gf180mcu_fd_sc_mcu7t5v0__dffq_1)\n"
	    "     2    0.01    0.15    0.55    0.55 ^ _120_/Q (gf180mcu_fd_sc_mcu7t5v0__dffq_1)\n"
	    "     1    0.00    0.37    0.23    2.63 ^ _097_/ZN (gf180mcu_fd_sc_mcu7t5v0__oai21_1)\n"
	    "     1    0.00    0.24    0.19    2.82 v _098_/ZN (gf180mcu_fd_sc_mcu7t5v0__aoi21_1)\n"
	    "                  0.24    0.00    2.82 v _127_/D (gf180mcu_fd_sc_mcu7t5v0__dffq_1)\n"
	    "                                  2.82   data arrival time\n"
	    "                                  9.71   data required time\n"
	    "                                  6.89   slack (MET)\n";
	auto sta_paths = verilog::opensta_timing_analyzer::parse_sta_report_checks(sample_sta);
	assert(sta_paths.size() == 1);
	assert(std::abs(sta_paths[0].data_arrival_ns - 2.82) < 1e-6);
	assert(std::abs(sta_paths[0].slack_ns - 6.89) < 1e-6);
	assert(sta_paths[0].met);
	assert(sta_paths[0].hops.size() >= 3);

	verilog::opensta_timing_report srep;
	srep.module_name = "core";
	srep.target = "gf180mcu";
	srep.clock_port = "clk";
	srep.target_period_ns = 10.0;
	srep.target_freq_mhz = 100.0;
	srep.worst_arrival_ns = 2.82;
	srep.worst_slack_ns = 6.89;
	srep.estimated_fmax_mhz = 1000.0 / (10.0 - 6.89);
	srep.has_timing_paths = true;
	srep.paths = sta_paths;
	const std::string smd = verilog::opensta_timing_analyzer::format_markdown(srep, 3, 1);
	assert(smd.find("ASIC Pre-PnR Static Timing Analysis (OpenSTA)") != std::string::npos);
	assert(smd.find("321.54 MHz") != std::string::npos);
	assert(smd.find("oai21_1") != std::string::npos);

	// Verify VCD auto-clock detection rejects irregular data toggles on combinational TBs
	// while still detecting genuinely periodic non-*clk* clocks.
	{
		const fs::path comb_vcd = tmp_dir / "comb_noclock.vcd";
		const fs::path osc_vcd = tmp_dir / "osc_periodic.vcd";
		write_text_file(comb_vcd,
		                "$timescale 1ns $end\n"
		                "$scope module tb $end\n"
		                "$var wire 1 ! b_sign $end\n"
		                "$upscope $end\n"
		                "$enddefinitions $end\n"
		                "#0\n0!\n#3\n1!\n#7\n0!\n#19\n1!\n#22\n0!\n#50\n1!\n#51\n0!\n#99\n1!\n#105\n0!\n");
		verilog::vcd_parser p_comb;
		std::string verr;
		assert(p_comb.parse_all(comb_vcd.string(), verr));
		assert(!p_comb.detect_clock().has_value());

		write_text_file(osc_vcd,
		                "$timescale 1ns $end\n"
		                "$scope module tb $end\n"
		                "$var wire 1 ! osc $end\n"
		                "$upscope $end\n"
		                "$enddefinitions $end\n"
		                "#0\n0!\n#5\n1!\n#10\n0!\n#15\n1!\n#20\n0!\n#25\n1!\n#30\n0!\n#35\n1!\n#40\n0!\n");
		verilog::vcd_parser p_osc;
		assert(p_osc.parse_all(osc_vcd.string(), verr));
		auto osc_clk = p_osc.detect_clock();
		assert(osc_clk.has_value() && osc_clk->signal_name == "tb.osc" && osc_clk->period == 10);
	}

	// Verify Missed RAM Inference smell ignores unrelated scalar registers sharing a single
	// always_ff block, while still flagging real indexed FF arrays (e.g. regs_q[0..7]).
	{
		const fs::path fadd_sv = tmp_dir / "src" / "x87_fadd.sv";
		const fs::path stack_sv = tmp_dir / "src" / "x87_stack.sv";
		write_text_file(fadd_sv, "module x87_fadd;\n  always_ff @(posedge clk) begin\n  end\nendmodule\n");
		write_text_file(stack_sv, "module x87_stack;\n  logic [63:0] regs_q [0:7];\nendmodule\n");

		nlohmann::json fadd_cells = nlohmann::json::object();
		nlohmann::json fadd_nets = nlohmann::json::object();
		const std::vector<std::pair<std::string, size_t>> scalars = {
		    {"op_a_q", 80}, {"op_b_q", 80}, {"sum_q", 64}, {"res_q", 80},
		    {"exp_q", 16},  {"man_q", 64},  {"rnd_q", 12}, {"guard_q", 16},
		};
		int bit_id = 2;
		for (size_t i = 0; i < scalars.size(); ++i) {
			nlohmann::json bits = nlohmann::json::array();
			for (size_t b = 0; b < scalars[i].second; ++b) bits.push_back(bit_id++);
			fadd_nets[scalars[i].first] = {{"bits", bits}};
			fadd_cells[std::format("$procdff${}", i)] = {
			    {"type", "$sdff"},
			    {"parameters", {{"WIDTH", std::format("{:032b}", scalars[i].second)}}},
			    {"attributes", {{"src", std::format("{}:2.3", fadd_sv.string())}}},
			    {"connections", {{"Q", bits}}},
			};
		}

		nlohmann::json stack_cells = nlohmann::json::object();
		nlohmann::json stack_nets = nlohmann::json::object();
		for (size_t i = 0; i < 8; ++i) {
			nlohmann::json bits = nlohmann::json::array();
			for (size_t b = 0; b < 64; ++b) bits.push_back(bit_id++);
			stack_nets[std::format("regs_q[{}]", i)] = {{"bits", bits}};
			stack_cells[std::format("$procdff$s{}", i)] = {
			    {"type", "$sdff"},
			    {"parameters", {{"WIDTH", std::format("{:032b}", 64)}}},
			    {"attributes", {{"src", std::format("{}:2.3", stack_sv.string())}}},
			    {"connections", {{"Q", bits}}},
			};
		}

		nlohmann::json pre_abc = {
		    {"modules", {
		        {"x87_fadd$x87_core.u_fadd", {{"cells", fadd_cells}, {"netnames", fadd_nets}}},
		        {"x87_stack$x87_core.u_stack", {{"cells", stack_cells}, {"netnames", stack_nets}}},
		    }}
		};
		verilog::area_analysis_report ram_rep;
		ram_rep.module_name = "x87_core";
		verilog::verilog_area_analyzer::analyze_pre_abc_smells(pre_abc, "x87_core", tmp_dir.string(), ram_rep);

		// Must NOT flag u_fadd's heterogeneous scalar always_ff block, MUST flag u_stack.regs_q!
		bool saw_fadd = false;
		bool saw_stack_regs = false;
		for (const auto &rs : ram_rep.ram_smells) {
			if (rs.instance == "u_fadd") saw_fadd = true;
			if (rs.instance == "u_stack" && rs.depth == 8 && rs.width == 64 && rs.total_bits == 512) {
				saw_stack_regs = true;
			}
		}
		assert(!saw_fadd);
		assert(saw_stack_regs);
	}

	// Verify collect_sby_staged_files keeps symlink destination paths lexically relative (no `/../`)
	{
		const fs::path base = tmp_dir / "sby_staged_symlinks";
		std::error_code ec;
		fs::remove_all(base, ec);
		const fs::path hex_file = base / "repo" / "src" / "x87_cordic_atan.hex";
		const fs::path stage_dir = base / "cache" / "sby_formal" / "mod_x87_cordic";
		write_text_file(hex_file, "12345678\n");
		fs::create_directories(stage_dir / "src", ec);
		const fs::path sby_file = stage_dir / "x87_cordic.sby";
		write_text_file(sby_file, "[options]\nmode bmc\n");
		fs::create_symlink(hex_file, stage_dir / "src" / "x87_cordic_atan.hex", ec);
		assert(!ec);

		auto entries = tools::verilog_formal_tool::collect_sby_staged_files(stage_dir, sby_file);
		assert(entries.size() == 1);
		assert(entries[0].first == "src/x87_cordic_atan.hex");
		assert(entries[0].first.find("..") == std::string::npos);
		assert(entries[0].second == fs::weakly_canonical(hex_file).string());
	}

	// Verify automatic smt2 logic-loop target parsing & true vs. $mem_v2 false-loop diagnosis
	{
		auto [lmod, lcell] = tools::verilog_formal_tool::parse_smt2_logic_loop_target(
		    "SBY 16:31:47 [x87_core_bmc] smt2: ERROR: Found logic loop in module x87_core! See cell $41.\n");
		assert(lmod == "x87_core");
		assert(lcell == "$41");

		const std::string false_loop_diag =
		    "=== CELL_DUMP ===\n"
		    "  attribute \\src \"src/x87_stack.sv:88.12\"\n"
		    "  cell $add $41\n"
		    "    connect \\A \\u_stack.top_q\n"
		    "    connect \\B \\stk_wr_idx\n"
		    "    connect \\Y \\u_stack.wr_phys_idx\n"
		    "  end\n"
		    "=== MEM_V2_DUMP ===\n"
		    "  attribute \\src \"src/x87_stack.sv:24.5\"\n"
		    "  attribute \\hdlname \"u_stack tags_n_q\"\n"
		    "  cell $mem_v2 $mem$tags_n_q\n"
		    "    parameter \\MEMID \"\\u_stack.tags_n_q\"\n"
		    "    parameter \\RD_PORTS 13\n"
		    "    parameter \\WR_PORTS 16\n"
		    "    connect \\RD_ADDR \\u_stack.wr_phys_idx\n"
		    "  end\n"
		    "=== PREP_STAT ===\n"
		    "   420 cells\n"
		    "    12   $sdff\n"
		    "     2   $mem_v2\n"
		    "    40   $mux\n"
		    "     6   $check\n"
		    "=== TRUE_SCC ===\n"
		    "Found 0 SCCs in module x87_core.\n"
		    "=== ALL_SCC ===\n"
		    "Found an SCC: $41, $mem$tags_n_q\n";
		const std::string diag_md = tools::verilog_formal_tool::format_smt2_loop_diagnostics(
		    "x87_core", "$41", false_loop_diag, tmp_dir.string());
		assert(diag_md.find("type `$add`") != std::string::npos);
		assert(diag_md.find("src/x87_stack.sv:88.12") != std::string::npos);
		assert(diag_md.find("write_smt2` false loop") != std::string::npos);
		assert(diag_md.find("u_stack tags_n_q") != std::string::npos);
		assert(diag_md.find("RD_PORTS=13, WR_PORTS=16") != std::string::npos);
		assert(diag_md.find("$mem_v2`=2") != std::string::npos);

		const std::string true_loop_diag =
		    "=== CELL_DUMP ===\n"
		    "  cell $mux $99\n"
		    "  end\n"
		    "=== MEM_V2_DUMP ===\n"
		    "=== PREP_STAT ===\n"
		    "=== TRUE_SCC ===\n"
		    "Found an SCC: $99, $100\n"
		    "Found 1 SCCs in module bad_mod.\n"
		    "=== ALL_SCC ===\n";
		const std::string tdiag = tools::verilog_formal_tool::format_smt2_loop_diagnostics(
		    "bad_mod", "$99", true_loop_diag, tmp_dir.string());
		assert(tdiag.find("1 real SCC(s) found") != std::string::npos);
		assert(tdiag.find("Found an SCC: $99, $100") != std::string::npos);
	}

	// Verify multi-level max_depth per-instance breakdown (#6) and enclosing `case` line annotation on $pmux (#8)
	{
		nlohmann::json nested_netlist = {
		    {"modules", {
		        {"x87_core", {
		            {"cells", {
		                {"$flatten\\u_fadd.$flatten\\u_denorm.$abc$1", {{"type", "LUT4"}}},
		                {"$flatten\\u_fadd.$flatten\\u_denorm.$abc$2", {{"type", "LUT4"}}},
		                {"$flatten\\u_fadd.$flatten\\u_round.$abc$3", {{"type", "LUT4"}}},
		                {"$flatten\\u_fadd.$abc$4", {{"type", "LUT4"}}},
		            }}
		        }}
		    }}
		};
		verilog::area_analysis_report r_d1, r_d2;
		std::string merr;
		assert(verilog::verilog_area_analyzer::analyze_mapped_netlist(nested_netlist, "x87_core", tmp_dir.string(), r_d1, merr, "", 1));
		assert(r_d1.instances.size() == 1 && r_d1.instances[0].instance_name == "u_fadd" && r_d1.instances[0].luts == 4);

		assert(verilog::verilog_area_analyzer::analyze_mapped_netlist(nested_netlist, "x87_core", tmp_dir.string(), r_d2, merr, "", 2));
		bool saw_denorm = false, saw_round = false, saw_fadd_glue = false;
		for (const auto &inst : r_d2.instances) {
			if (inst.instance_name == "u_fadd.u_denorm" && inst.luts == 2) saw_denorm = true;
			if (inst.instance_name == "u_fadd.u_round" && inst.luts == 1) saw_round = true;
			if (inst.instance_name == "u_fadd" && inst.luts == 1) saw_fadd_glue = true;
		}
		assert(saw_denorm && saw_round && saw_fadd_glue);

		const fs::path case_sv = tmp_dir / "src" / "x87_core_case.sv";
		write_text_file(case_sv,
		                "module x87_core;\n"
		                "  always_comb begin\n"
		                "    unique case (cmd)\n"
		                "      CMD_FADD: res = a;\n"
		                "      CMD_FSQRT: begin\n"
		                "        res = b;\n"
		                "      end\n"
		                "    endcase\n"
		                "  end\n"
		                "endmodule\n");
		nlohmann::json pre_pmux = {
		    {"modules", {
		        {"x87_core", {
		            {"cells", {
		                {"$pmux$1", {
		                    {"type", "$pmux"},
		                    {"parameters", {{"WIDTH", std::format("{:032b}", 64)}, {"S_WIDTH", std::format("{:032b}", 8)}}},
		                    {"attributes", {{"src", std::format("{}:5.7", case_sv.string())}}}
		                }}
		            }}
		        }}
		    }}
		};
		verilog::verilog_area_analyzer::analyze_pre_abc_smells(pre_pmux, "x87_core", tmp_dir.string(), r_d1);
		assert(r_d1.pmux_smells.size() == 1);
		assert(r_d1.pmux_smells[0].enclosing_case_line == 3);
		const std::string pmd = verilog::verilog_area_analyzer::format_summary_markdown(r_d1);
		assert(pmd.find("*(via `case` at line 3)*") != std::string::npos);
	}

	// Verify audit_assume_guarantee_pairs handles multi-instance consumers (u_fprf / u_cfrf),
	// parent-module formal guarantees, and producer + parent-glue cross-module assumes.
	{
		const fs::path ag = tmp_dir / "ag_multi_inst";
		std::error_code ec;
		fs::remove_all(ag, ec);
		fs::create_directories(ag / "src", ec);
		fs::create_directories(ag / "formal", ec);

		const fs::path fprf_sv = ag / "src" / "fprf_16.sv";
		const fs::path ren_sv = ag / "src" / "rename_2w.sv";
		const fs::path rob_sv = ag / "src" / "rob_16.sv";
		const fs::path core_sv = ag / "src" / "core.sv";
		const fs::path fprf_p = ag / "formal" / "fprf_16_props.sv";
		const fs::path ren_p = ag / "formal" / "rename_2w_props.sv";
		const fs::path rob_p = ag / "formal" / "rob_16_props.sv";
		const fs::path core_p = ag / "formal" / "core_props.sv";

		write_text_file(fprf_sv,
		    "module fprf_16 (input logic clk, input logic rst, input logic alloc0_en, input logic [3:0] alloc0_fpreg, "
		    "input logic wb0_en, input logic [3:0] wb0_fpreg, input logic com0_free_en, input logic [3:0] com0_free_fpreg, "
		    "input logic wb1_en, input logic [3:0] wb1_fpreg);\nendmodule\n");
		write_text_file(ren_sv,
		    "module rename_2w (input logic clk, output logic fprf_alloc0_en, output logic [3:0] fprf_alloc0_fpreg, "
		    "output logic cfrf_alloc0_en, output logic [3:0] cfrf_alloc0_fpreg);\nendmodule\n");
		write_text_file(rob_sv,
		    "module rob_16 (input logic clk, output logic fcom0_free_en, output logic [3:0] fcom0_free_fpreg, "
		    "output logic cfcom0_free_en, output logic [3:0] cfcom0_free_fpreg, "
		    "output logic wb_fprf_en, output logic [3:0] wb_fprf_fpreg, "
		    "output logic wb_cfrf_en, output logic [3:0] wb_cfrf_fpreg);\nendmodule\n");
		write_text_file(core_sv,
		    "module core (input logic clk, input logic rst);\n"
		    "  logic w_fa_en, w_ca_en, w_ff_en, w_cf_en, w_fw_en, w_cw_en, cdb1_en;\n"
		    "  logic [3:0] w_fa_r, w_ca_r, w_ff_r, w_cf_r, w_fw_r, w_cw_r, cdb1_r;\n"
		    "  assign cdb1_en = 1'b0; assign cdb1_r = 4'd0;\n"
		    "  rename_2w u_ren (.clk(clk), .fprf_alloc0_en(w_fa_en), .fprf_alloc0_fpreg(w_fa_r), "
		    ".cfrf_alloc0_en(w_ca_en), .cfrf_alloc0_fpreg(w_ca_r));\n"
		    "  rob_16 u_rob (.clk(clk), .fcom0_free_en(w_ff_en), .fcom0_free_fpreg(w_ff_r), "
		    ".cfcom0_free_en(w_cf_en), .cfcom0_free_fpreg(w_cf_r), "
		    ".wb_fprf_en(w_fw_en), .wb_fprf_fpreg(w_fw_r), .wb_cfrf_en(w_cw_en), .wb_cfrf_fpreg(w_cw_r));\n"
		    "  fprf_16 u_fprf (.clk(clk), .rst(rst), .alloc0_en(w_fa_en), .alloc0_fpreg(w_fa_r), "
		    ".wb0_en(w_fw_en), .wb0_fpreg(w_fw_r), .com0_free_en(w_ff_en), .com0_free_fpreg(w_ff_r), "
		    ".wb1_en(cdb1_en), .wb1_fpreg(cdb1_r));\n"
		    "  fprf_16 u_cfrf (.clk(clk), .rst(rst), .alloc0_en(w_ca_en), .alloc0_fpreg(w_ca_r), "
		    ".wb0_en(w_cw_en), .wb0_fpreg(w_cw_r), .com0_free_en(w_cf_en), .com0_free_fpreg(w_cf_r), "
		    ".wb1_en(cdb1_en), .wb1_fpreg(cdb1_r));\n"
		    "endmodule\n");

		write_text_file(fprf_p,
		    "module fprf_16_props (input logic clk, input logic rst, input logic alloc0_en, input logic [3:0] alloc0_fpreg, "
		    "input logic wb0_en, input logic [3:0] wb0_fpreg, input logic com0_free_en, input logic [3:0] com0_free_fpreg, "
		    "input logic wb1_en, input logic [3:0] wb1_fpreg);\n"
		    "  always_comb if (!rst) begin\n"
		    "    assume (!alloc0_en || (alloc0_fpreg != 4'd0));\n"
		    "    assume (!wb0_en || (wb0_fpreg != 4'd0));\n"
		    "    assume (!(com0_free_en && wb1_en) || (com0_free_fpreg != wb1_fpreg));\n"
		    "  end\n"
		    "endmodule\n"
		    "bind fprf_16 fprf_16_props u_p (.*);\n");
		// Separate per-instance asserts in rename_2w_props
		write_text_file(ren_p,
		    "module rename_2w_props (input logic clk, input logic fprf_alloc0_en, input logic [3:0] fprf_alloc0_fpreg, "
		    "input logic cfrf_alloc0_en, input logic [3:0] cfrf_alloc0_fpreg);\n"
		    "  always_comb begin\n"
		    "    assert (!fprf_alloc0_en || (fprf_alloc0_fpreg != 4'd0));\n"
		    "    assert (!cfrf_alloc0_en || (cfrf_alloc0_fpreg != 4'd0));\n"
		    "  end\n"
		    "endmodule\n"
		    "bind rename_2w rename_2w_props u_rp (.*);\n");
		// rob_16_props intentionally does NOT assert wb0/free!=wb1 (those live in parent core_props)
		write_text_file(rob_p,
		    "module rob_16_props (input logic clk);\nendmodule\n"
		    "bind rob_16 rob_16_props u_robp (.*);\n");
		// Parent core_props asserts wb0 and free != wb1 on the connected parent wires
		write_text_file(core_p,
		    "module core_props (input logic clk, input logic w_fw_en, input logic [3:0] w_fw_r, "
		    "input logic w_cw_en, input logic [3:0] w_cw_r, input logic w_ff_en, input logic [3:0] w_ff_r, "
		    "input logic w_cf_en, input logic [3:0] w_cf_r, input logic cdb1_en, input logic [3:0] cdb1_r);\n"
		    "  always_comb begin\n"
		    "    assert (!w_fw_en || (w_fw_r != 4'd0));\n"
		    "    assert (!w_cw_en || (w_cw_r != 4'd0));\n"
		    "    assert (!(w_ff_en && cdb1_en) || (w_ff_r != cdb1_r));\n"
		    "    assert (!(w_cf_en && cdb1_en) || (w_cf_r != cdb1_r));\n"
		    "  end\n"
		    "endmodule\n"
		    "bind core core_props u_cp (.*);\n");

		std::vector<std::string> rtl = {fprf_sv.string(), ren_sv.string(), rob_sv.string(), core_sv.string()};
		std::vector<std::string> frm = {fprf_p.string(), ren_p.string(), rob_p.string(), core_p.string()};

		auto gaps = tools::verilog_formal_tool::audit_assume_guarantee_pairs("fprf_16", rtl, frm, ag.string());
		assert(gaps.empty());

		// Drop ONLY u_cfrf's alloc0 assert in rename_2w_props -> must flag 1 gap naming `u_cfrf`!
		write_text_file(ren_p,
		    "module rename_2w_props (input logic clk, input logic fprf_alloc0_en, input logic [3:0] fprf_alloc0_fpreg);\n"
		    "  always_comb assert (!fprf_alloc0_en || (fprf_alloc0_fpreg != 4'd0));\n"
		    "endmodule\n"
		    "bind rename_2w rename_2w_props u_rp (.*);\n");
		auto gaps_one = tools::verilog_formal_tool::audit_assume_guarantee_pairs("fprf_16", rtl, frm, ag.string());
		assert(gaps_one.size() == 1);
		assert(gaps_one[0].reason.find("u_cfrf") != std::string::npos);
		assert(gaps_one[0].reason.find("cfrf_alloc0_en") != std::string::npos);
		assert(gaps_one[0].reason.find("fprf_alloc0_en") == std::string::npos);
	}
}

void test_formal_param_pragma(const fs::path &tmp_dir)
{
	const fs::path f = tmp_dir / "inst_ring_buf_props.sv";
	write_text_file(f,
	                "// formal: depth=12 param RING_LINES=8,NUM_WB=2\n"
	                "// formal: params=WIDTH=32,BAD_VAL=$(rm -rf /)\n"
	                "module inst_ring_buf_props; endmodule\n");
	std::vector<std::string> files = {f.string()};
	auto pragma = tools::verilog_formal_tool::parse_formal_pragmas(files);
	assert(pragma.depth.has_value() && *pragma.depth == 12);
	assert(pragma.parameters.size() == 3);
	assert(pragma.parameters.at("RING_LINES") == "8");
	assert(pragma.parameters.at("NUM_WB") == "2");
	assert(pragma.parameters.at("WIDTH") == "32");
	assert(!pragma.parameters.contains("BAD_VAL"));
}

void test_yosys_slang_mode_detection(const fs::path & /*tmp_dir*/)
{
	// Use project tmp dir rather than /tmp because execute_command_sync's build sandbox isolates /tmp.
	const fs::path probe_dir = fs::path(fs_utils::get_project_tmp_dir()) / "test_yosys_slang_mode";
	std::error_code dir_ec;
	fs::remove_all(probe_dir, dir_ec);
	fs::create_directories(probe_dir, dir_ec);

	auto make_fake_yosys = [&](const std::string &name, const std::string &body) -> std::string {
		const fs::path p = probe_dir / name;
		write_text_file(p, "#!/bin/sh\n" + body + "\n");
		std::error_code ec;
		fs::permissions(p, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec, ec);
		return p.string();
	};

	// 1. Built-in read_slang (Yosys 0.72+): succeeds without -m slang, fails with -m slang
	const std::string y_builtin = make_fake_yosys(
	    "fake_yosys_builtin.sh",
	    "for a in \"$@\"; do [ \"$a\" = \"-m\" ] && exit 1; done; exit 0");
	assert(verilog::fpga_project_settings::yosys_detect_slang_mode(y_builtin) == verilog::yosys_slang_mode::builtin);
	assert(verilog::fpga_project_settings::yosys_supports_slang(y_builtin));
	assert(verilog::fpga_project_settings::yosys_slang_cli_flag(y_builtin).empty());
	assert(verilog::fpga_project_settings::yosys_slang_script_prefix(y_builtin).empty());

	// 2. Plugin read_slang (older oss-cad-suite): fails without -m slang, succeeds with -m slang
	const std::string y_plugin = make_fake_yosys(
	    "fake_yosys_plugin.sh",
	    "for a in \"$@\"; do [ \"$a\" = \"-m\" ] && exit 0; done; exit 1");
	assert(verilog::fpga_project_settings::yosys_detect_slang_mode(y_plugin) == verilog::yosys_slang_mode::plugin);
	assert(verilog::fpga_project_settings::yosys_supports_slang(y_plugin));
	assert(verilog::fpga_project_settings::yosys_slang_cli_flag(y_plugin) == " -m slang");
	assert(verilog::fpga_project_settings::yosys_slang_script_prefix(y_plugin) == "plugin -i slang\n");

	// 3. No slang support at all
	const std::string y_none = make_fake_yosys("fake_yosys_none.sh", "exit 1");
	assert(verilog::fpga_project_settings::yosys_detect_slang_mode(y_none) == verilog::yosys_slang_mode::none);
	assert(!verilog::fpga_project_settings::yosys_supports_slang(y_none));
	assert(verilog::fpga_project_settings::yosys_slang_cli_flag(y_none).empty());
	assert(verilog::fpga_project_settings::yosys_slang_script_prefix(y_none).empty());

	// 4. `prep -formal` probe (Yosys 0.72+ vs older Yosys)
	const std::string y_prep_formal = make_fake_yosys(
	    "fake_yosys_prep_formal.sh",
	    "printf '    -formal [multiclock] [memmap]\\n'");
	const std::string y_prep_old = make_fake_yosys(
	    "fake_yosys_prep_old.sh",
	    "printf '    -top <module>\\n'");
	assert(verilog::fpga_project_settings::yosys_prep_supports_formal(y_prep_formal));
	assert(!verilog::fpga_project_settings::yosys_prep_supports_formal(y_prep_old));
}

void test_xilinx_chipdb_and_default_xdc(const fs::path &tmp_dir)
{
	assert(verilog::fpga_project_settings::is_xc7_target("xc7"));
	assert(verilog::fpga_project_settings::is_xc7_target("artix7"));
	assert(verilog::fpga_project_settings::is_xc7_target("Artix-7"));
	assert(verilog::fpga_project_settings::is_xc7_target("xilinx"));
	assert(!verilog::fpga_project_settings::is_xc7_target("ecp5"));

	const fs::path proj = tmp_dir / "xc7_chipdb_proj";
	std::error_code ec;
	fs::create_directories(proj, ec);
	write_text_file(proj / "xc7a100t.bin", "fake-chipdb");
	write_text_file(proj / "xc7a35t.bin", "fake-chipdb");

	assert(verilog::fpga_project_settings::find_xilinx_chipdb("xc7a100t", proj.string()).ends_with("xc7a100t.bin"));
	assert(verilog::fpga_project_settings::find_xilinx_chipdb("100t", proj.string()).ends_with("xc7a100t.bin"));
	assert(verilog::fpga_project_settings::find_xilinx_chipdb("xc7a100tcsg324-1", proj.string()).ends_with("xc7a100t.bin"));
	assert(verilog::fpga_project_settings::find_xilinx_chipdb("a35t", proj.string()).ends_with("xc7a35t.bin"));

	const fs::path synth_json = proj / "top.json";
	const fs::path out_xdc = proj / "auto.xdc";
	write_text_file(synth_json,
	                R"({"modules":{"top":{"ports":{"clk":{"direction":"input","bits":[2]},"a":{"direction":"input","bits":[3,4]}}}}})");
	assert(verilog::fpga_project_settings::generate_default_xilinx_xdc(synth_json.string(), "top", out_xdc.string()));
	std::ifstream ifs(out_xdc);
	std::string xdc((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	assert(xdc.find("set_property IOSTANDARD LVCMOS33 [get_ports {clk}]") != std::string::npos);
	assert(xdc.find("set_property IOSTANDARD LVCMOS33 [get_ports {a[0]}]") != std::string::npos);
	assert(xdc.find("set_property IOSTANDARD LVCMOS33 [get_ports {a[1]}]") != std::string::npos);

	// nextpnr-himbaechel (xilinx uarch) device resolution, chipdb discovery, and autopins script
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("") == "xc7a100tcsg324-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("xc7a100t") == "xc7a100tcsg324-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("a100t") == "xc7a100tcsg324-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("100t") == "xc7a100tcsg324-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("xc7a50t") == "xc7a50tcsg324-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("xc7a200t") == "xc7a200tfbg484-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("xc7a100tfgg484-2") == "xc7a100tfgg484-2");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("xc7a100t", "fgg484") == "xc7a100tfgg484-1");
	assert(verilog::fpga_project_settings::resolve_himbaechel_xilinx_device("85k") == "xc7a100tcsg324-1");

	write_text_file(proj / "chipdb-xc7a100t.bin", "fake-himbaechel-chipdb");
	const auto himb_cdbs = verilog::fpga_project_settings::detect_himbaechel_xilinx_chipdbs(proj.string());
	bool found_proj_himb = false;
	for (const auto &p : himb_cdbs) {
		if (p.ends_with("chipdb-xc7a100t.bin")) found_proj_himb = true;
	}
	assert(found_proj_himb);

	const fs::path out_py = proj / "autopins.py";
	assert(verilog::fpga_project_settings::generate_himbaechel_autopins_script(out_py.string()));
	std::ifstream py_ifs(out_py);
	std::string py_src((std::istreambuf_iterator<char>(py_ifs)), std::istreambuf_iterator<char>());
	assert(py_src.find("IOB33.PAD") != std::string::npos);
	assert(py_src.find("setAttr('BEL'") != std::string::npos);
}

void test_vcd_signal_not_found_suggestions()
{
	const std::string vcd_text =
	    "$timescale 1ns $end\n"
	    "$scope module tb $end\n"
	    "$scope module u_core $end\n"
	    "$scope module u_iq_agu $end\n"
	    "$var wire 1 ! clk $end\n"
	    "$var wire 1 \" issue_valid $end\n"
	    "$var wire 1 # iss_ready $end\n"
	    "$var wire 8 $ iss_addr [7:0] $end\n"
	    "$upscope $end\n"
	    "$upscope $end\n"
	    "$upscope $end\n"
	    "$enddefinitions $end\n"
	    "#0\n0!\n0\"\n0#\nb0 $\n"
	    "#5\n1!\n1\"\n";

	verilog::vcd_parser parser;
	std::string err;
	assert(parser.parse_all_buffer(vcd_text, err, "sim.vcd"));

	auto sug = parser.suggest_similar_signals("u_core.u_iq_agu.iss_valid");
	assert(!sug.empty());
	assert(sug[0] == "tb.u_core.u_iq_agu.issue_valid");

	std::string sample_err;
	(void)parser.sample_wave("tb.u_core.u_iq_agu.clk", "posedge", {"u_core.u_iq_agu.iss_valid"},
	                         std::nullopt, std::nullopt, std::nullopt, std::nullopt, 10, sample_err);
	assert(sample_err.find("Did you mean:") != std::string::npos);
	assert(sample_err.find("tb.u_core.u_iq_agu.issue_valid") != std::string::npos);
	assert(sample_err.find("vcd_file_info(path=\"sim.vcd\", scope=\"tb.u_core.u_iq_agu\")") != std::string::npos);
}

void test_simulate_bare_tb_name_and_area_smells_only(const fs::path &tmp_dir)
{
	const fs::path proj = tmp_dir / "bare_tb_proj";
	std::error_code ec;
	fs::create_directories(proj / "tb" / "core", ec);
	write_text_file(proj / "tb" / "core" / "fenrus64_mailbox_tb.sv",
	                "module fenrus64_mailbox_tb; endmodule\n");
	write_text_file(proj / "tb" / "core" / "unregistered_tb.sv",
	                "module unregistered_tb; endmodule\n");
	write_text_file(proj / "turbostar.json",
	                R"({"testbenches":[{"testbench":"tb/core/fenrus64_mailbox_tb.sv","modules":["fenrus64_core"],"level":"quick"}]})");

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(proj.string());
	ctx.fs_security.add_allowed_root(proj, agentlib::access_type::read);

	tools::verilog_simulate_validator sim_val;
	std::string err;
	assert(sim_val.validate_args(nlohmann::json{{"testbench", "fenrus64_mailbox_tb"}}, ctx, err));
	assert(sim_val.validate_args(nlohmann::json{{"testbench", "unregistered_tb"}}, ctx, err));

	tools::verilog_area_info_validator area_val;
	assert(area_val.validate_args(nlohmann::json{{"module", "inst_decode_2w"}, {"smells_only", true}}, ctx, err));
	assert(area_val.validate_args(nlohmann::json{{"module", "inst_decode_2w"}, {"fast", true}}, ctx, err));

	// Verify smells_only markdown header does not print misleading "LUTs: 0 / ..."
	verilog::area_analysis_report rpt;
	rpt.module_name = "inst_decode_2w";
	rpt.target = "xc7";
	rpt.capacity = verilog::verilog_area_analyzer::lookup_device_capacity("xc7", "xc7a100t");
	rpt.smells_only = true;
	rpt.ran_smell_pass = true;
	const std::string md = verilog::verilog_area_analyzer::format_summary_markdown(rpt);
	assert(md.find("Pre-ABC Area Smells (Fast / Unmapped)") != std::string::npos);
	assert(md.find("intentionally skipped") != std::string::npos);
	assert(md.find("LUTs**: **0**") == std::string::npos);
}

void test_systemverilog_project_init(const fs::path &tmp_dir)
{
	// 1. Fresh directory with target=xc7 scaffolds AGENTS.md, turbostar.json, .gitignore, src/top.sv, tb/top_tb.sv
	//    and omits iCE40-only pins.pcf / 8segbits.txt
	const fs::path fresh = tmp_dir / "init_fresh_xc7";
	turbostar::project_template_manager::systemverilog_init_options opts;
	opts.target_directory = fresh;
	opts.project_name = "my_xc7_cpu";
	opts.target = "xc7";
	opts.init_git = false;

	turbostar::project_template_manager::systemverilog_init_result res;
	std::string err;
	assert(turbostar::project_template_manager::init_systemverilog_project(opts, res, err));
	assert(!res.auto_minimal);
	assert(fs::exists(fresh / "AGENTS.md"));
	assert(fs::exists(fresh / "turbostar.json"));
	assert(fs::exists(fresh / ".gitignore"));
	assert(fs::exists(fresh / "src" / "top.sv"));
	assert(fs::exists(fresh / "tb" / "top_tb.sv"));
	assert(!fs::exists(fresh / "pins.pcf"));
	assert(!fs::exists(fresh / "8segbits.txt"));

	verilog::fpga_target_config cfg;
	assert(verilog::fpga_project_settings::load_from_project(fresh.string(), cfg, err));
	assert(cfg.target == "xc7");
	assert(cfg.device == "xc7a100t");

	// 2. Re-running without force skips all existing files safely
	turbostar::project_template_manager::systemverilog_init_result res2;
	assert(turbostar::project_template_manager::init_systemverilog_project(opts, res2, err));
	assert(res2.created_files.empty());
	assert(res2.skipped_files.size() >= 3);

	// 3. Existing RTL repo triggers auto_minimal (writes AGENTS.md + turbostar.json, skips starter top.sv/top_tb.sv)
	const fs::path existing = tmp_dir / "init_existing_rtl";
	fs::create_directories(existing / "src");
	write_text_file(existing / "src" / "my_alu.sv", "module my_alu; endmodule\n");

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(existing.string());
	ctx.fs_security.add_allowed_root(existing, agentlib::access_type::write);

	tools::verilog_project_settings_validator ps_val;
	nlohmann::json init_args{{"init", true}, {"target", "ecp5"}, {"project_name", "my_alu_proj"}};
	assert(ps_val.validate_args(init_args, ctx, err));
	auto tool = ps_val.create_tool(init_args);
	std::string out = tool->execute(ctx);
	assert(out.find("SystemVerilog Project Initialized") != std::string::npos);
	assert(fs::exists(existing / "AGENTS.md"));
	assert(fs::exists(existing / "turbostar.json"));
	assert(!fs::exists(existing / "src" / "top.sv"));
	assert(!fs::exists(existing / "tb" / "top_tb.sv"));
}

void test_sim_build_cache_include_invalidation(const fs::path &tmp_dir)
{
	const fs::path proj = tmp_dir / "sim_inc_cache";
	fs::create_directories(proj / "tb" / "core");
	fs::create_directories(proj / "tb" / "common");
	write_text_file(proj / "tb" / "common" / "nested.svh", "localparam int X = 1;\n");
	write_text_file(proj / "tb" / "common" / "sim_ext_mem.sv",
	                "`include \"nested.svh\"\nmodule sim_ext_mem; endmodule\n");
	write_text_file(proj / "tb" / "core" / "linux_tb.sv",
	                "`include \"tb/common/sim_ext_mem.sv\"\nmodule linux_tb; endmodule\n");

	std::vector<std::string> srcs = {(proj / "tb" / "core" / "linux_tb.sv").string()};
	const std::string sig1 =
	    verilog::verilog_sim_build_cache::compute_build_signature(srcs, "linux_tb", false, false);

	// Modifying project-root-relative `included TB helper must invalidate build signature
	write_text_file(proj / "tb" / "common" / "sim_ext_mem.sv",
	                "`include \"nested.svh\"\nmodule sim_ext_mem; int y = 2; endmodule\n");
	const std::string sig2 =
	    verilog::verilog_sim_build_cache::compute_build_signature(srcs, "linux_tb", false, false);
	assert(sig1 != sig2);

	// Modifying a nested `included header must also invalidate build signature
	write_text_file(proj / "tb" / "common" / "nested.svh", "localparam int X = 42;\n");
	const std::string sig3 =
	    verilog::verilog_sim_build_cache::compute_build_signature(srcs, "linux_tb", false, false);
	assert(sig2 != sig3);
}

void test_xc7_board_xdc_extra_sources_and_unisim_libs(const fs::path &tmp_dir)
{
	const fs::path proj = tmp_dir / "xc7_board_proj";
	fs::create_directories(proj / "boards" / "au_plus");
	fs::create_directories(proj / "ip" / "ddr3");
	fs::create_directories(proj / "constraints");
	write_text_file(proj / "boards" / "au_plus" / "board_top.sv", "module board_top; endmodule\n");
	write_text_file(proj / "ip" / "ddr3" / "ddr3_top.v", "module ddr3_top; endmodule\n");
	write_text_file(proj / "constraints" / "au_plus.xdc", "set_property PACKAGE_PIN N14 [get_ports {clk}]\n");
	write_text_file(tmp_dir / "outside_secret.sv", "module secret; endmodule\n");

	// 1. expand_extra_sources expands files & dirs inside project root and blocks escapes
	const std::vector<std::string> extra_req = {"boards/au_plus/board_top.sv", "ip/ddr3", "../outside_secret.sv"};
	const auto expanded = verilog::fpga_project_settings::expand_extra_sources(proj.string(), extra_req);
	assert(expanded.size() == 2);
	bool has_board = false, has_ddr3 = false;
	for (const auto &p : expanded) {
		if (p.ends_with("board_top.sv")) has_board = true;
		if (p.ends_with("ddr3_top.v")) has_ddr3 = true;
		assert(p.find("outside_secret") == std::string::npos);
	}
	assert(has_board && has_ddr3);

	// 2. verilog_project_settings accepts xdc_file + extra_sources aliases and persists them
	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(proj.string());
	ctx.fs_security.add_allowed_root(proj, agentlib::access_type::write);

	tools::verilog_project_settings_validator ps_val;
	std::string err;
	nlohmann::json set_args{
	    {"target", "xc7"},
	    {"device", "xc7a100t"},
	    {"package", "ftg256"},
	    {"xdc_file", "constraints/au_plus.xdc"},
	    {"synth_sources", nlohmann::json::array({"boards/au_plus", "ip/ddr3"})},
	};
	assert(ps_val.validate_args(set_args, ctx, err));
	auto ps_tool = ps_val.create_tool(set_args);
	(void)ps_tool->execute(ctx);

	verilog::fpga_target_config loaded;
	assert(verilog::fpga_project_settings::load_from_project(proj.string(), loaded, err));
	assert(loaded.pcf_file == "constraints/au_plus.xdc");
	assert(loaded.extra_sources.size() == 2);
	assert(loaded.extra_sources[0] == "boards/au_plus");
	assert(loaded.extra_sources[1] == "ip/ddr3");

	// 3. XDC diagnostic hints detect Vivado-only directives cleanly
	const std::string hints = verilog::fpga_project_settings::format_xdc_unsupported_hints(
	    "Info: Loading XDC...\nWarning: Ignoring XDC directive set_false_path\nWarning: Unknown property IN_TERM\n");
	assert(hints.find("set_false_path") != std::string::npos);
	assert(hints.find("IN_TERM") != std::string::npos);

	// 4. Xilinx unisim library discovery finds cells_sim.v + cells_xtra.v next to yosys
	const fs::path fake_yosys_root = tmp_dir / "fake_yosys";
	fs::create_directories(fake_yosys_root / "bin");
	fs::create_directories(fake_yosys_root / "share" / "yosys" / "xilinx");
	write_text_file(fake_yosys_root / "bin" / "yosys", "#!/bin/sh\n");
	write_text_file(fake_yosys_root / "share" / "yosys" / "xilinx" / "cells_sim.v", "module BUFG; endmodule\n");
	write_text_file(fake_yosys_root / "share" / "yosys" / "xilinx" / "cells_xtra.v", "module PLLE2_BASE; endmodule\n");
	const auto xlibs = verilog::fpga_project_settings::find_yosys_xilinx_cell_libs(
	    (fake_yosys_root / "bin" / "yosys").string());
	assert(xlibs.size() == 2);
	const std::string_view xpre = verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd("xc7");
	assert(xpre.find("read_verilog -lib -specify +/xilinx/cells_sim.v;") != std::string_view::npos);
	assert(verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd("ecp5").empty());
	const std::string xflags = verilog::fpga_project_settings::yosys_xilinx_slang_flags(
	    "xc7", (fake_yosys_root / "bin" / "yosys").string());
	assert(xflags.find("-Wno-undefined-param-override") != std::string::npos);
	assert(xflags.find("--blackboxed-module PLLE2_BASE") != std::string::npos);
	assert(xflags.find("--blackboxed-module ISERDESE2") != std::string::npos);
	assert(verilog::fpga_project_settings::yosys_xilinx_slang_flags(
	           "ecp5", (fake_yosys_root / "bin" / "yosys").string())
	           .empty());

	// 5. verilog_compile_validator accepts emit_fasm and fasm alias
	tools::verilog_compile_validator c_val;
	assert(c_val.validate_args(nlohmann::json{{"emit_fasm", true}}, ctx, err));
	assert(c_val.validate_args(nlohmann::json{{"fasm", true}}, ctx, err));
}

void test_xc7_real_params_prjxray_and_bitstream_options(const fs::path &tmp_dir)
{
	const fs::path root = tmp_dir / "xc7_bitstream_test";
	std::error_code ec;
	fs::remove_all(root, ec);
	fs::create_directories(root / "boards" / "au", ec);
	fs::create_directories(root / "prjxray-db" / "artix7" / "xc7a100tftg256-1", ec);

	// 1. yosys_xilinx_real_param_setparam_cmd extracts float parameters from PLLE2_BASE / IDELAYE2
	//    while skipping comments and non-xc7 targets.
	const fs::path pll_sv = root / "boards" / "au" / "top.sv";
	write_text_file(pll_sv,
	                "// PLLE2_BASE #(.CLKOUT3_PHASE(180.0)) u_commented ();\n"
	                "module top(input logic clk);\n"
	                "  /* MMCME2_ADV #(.CLKOUT0_PHASE(45.0)) u_block_comment (); */\n"
	                "  PLLE2_BASE #(\n"
	                "    .CLKFBOUT_MULT(10),\n"
	                "    .CLKIN1_PERIOD(10.0),\n"
	                "    .CLKOUT3_DIVIDE(3),\n"
	                "    .CLKOUT3_PHASE(90.0),\n"
	                "    .CLKOUT3_DUTY_CYCLE(0.5)\n"
	                "  ) u_pll (.CLKIN1(clk));\n"
	                "  IDELAYE2 #(.REFCLK_FREQUENCY(200.0)) u_idly ();\n"
	                "endmodule\n");
	const std::vector<std::string> srcs = {pll_sv.string()};
	const std::string setparam_xc7 =
	    verilog::fpga_project_settings::yosys_xilinx_real_param_setparam_cmd("xc7", srcs);
	assert(setparam_xc7.find("setparam -set CLKOUT3_PHASE \"90.0\" */c:u_pll */c:*.u_pll %u */t:PLLE2_BASE %i;") != std::string::npos);
	assert(setparam_xc7.find("setparam -set CLKIN1_PERIOD \"10.0\" */c:u_pll */c:*.u_pll %u */t:PLLE2_BASE %i;") != std::string::npos);
	assert(setparam_xc7.find("setparam -set CLKOUT3_DUTY_CYCLE \"0.5\" */c:u_pll */c:*.u_pll %u */t:PLLE2_BASE %i;") != std::string::npos);
	assert(setparam_xc7.find("setparam -set REFCLK_FREQUENCY \"200.0\" */c:u_idly */c:*.u_idly %u */t:IDELAYE2 %i;") != std::string::npos);
	assert(setparam_xc7.find("u_commented") == std::string::npos);
	assert(setparam_xc7.find("u_block_comment") == std::string::npos);
	assert(verilog::fpga_project_settings::yosys_xilinx_real_param_setparam_cmd("ecp5", srcs).empty());

	// 2. resolve_prjxray_family_db resolves both root DB and direct family DB
	write_text_file(root / "prjxray-db" / "artix7" / "xc7a100tftg256-1" / "part.yaml", "idcode: 0x03631093\n");
	std::string fam_db, part_yaml;
	assert(verilog::fpga_project_settings::resolve_prjxray_family_db(
	    (root / "prjxray-db").string(), "xc7a100tftg256-1", fam_db, part_yaml));
	assert(fam_db.ends_with("/artix7"));
	assert(part_yaml.ends_with("/artix7/xc7a100tftg256-1/part.yaml"));
	assert(verilog::fpga_project_settings::resolve_prjxray_family_db(
	    (root / "prjxray-db" / "artix7").string(), "xc7a100tftg256-1", fam_db, part_yaml));
	assert(!verilog::fpga_project_settings::resolve_prjxray_family_db(
	    (root / "prjxray-db").string(), "xc7a200tfbg484-1", fam_db, part_yaml));

	// 3. post_fasm_script and prjxray_db roundtrip through verilog_project_settings
	const fs::path hook_sh = root / "boards" / "au" / "check_fasm.sh";
	write_text_file(hook_sh, "#!/usr/bin/env bash\nexit 0\n");

	agentlib::tool_context ctx;
	ctx.fs_security.set_working_directory(root.string());
	ctx.fs_security.add_allowed_root(root, agentlib::access_type::write);

	tools::verilog_project_settings_validator ps_val;
	std::string err;
	nlohmann::json set_args = {
	    {"action", "set"},
	    {"target", "xc7"},
	    {"device", "xc7a100t"},
	    {"package", "ftg256-1"},
	    {"post_fasm_script", "boards/au/check_fasm.sh"},
	    {"prjxray_db", (root / "prjxray-db").string()},
	};
	assert(ps_val.validate_args(set_args, ctx, err));
	auto ps_tool = ps_val.create_tool(set_args);
	(void)ps_tool->execute(ctx);

	verilog::fpga_target_config loaded;
	assert(verilog::fpga_project_settings::load_from_project(root.string(), loaded, err));
	assert(loaded.post_fasm_script == "boards/au/check_fasm.sh");
	assert(loaded.prjxray_db == (root / "prjxray-db").string());

	// 4. verilog_compile_validator accepts emit_bitstream, bitstream alias, seed, and seeds
	tools::verilog_compile_validator c_val;
	assert(c_val.validate_args(nlohmann::json{{"emit_bitstream", true}, {"seed", 3}, {"seeds", 4}}, ctx, err));
	assert(c_val.validate_args(nlohmann::json{{"bitstream", true}, {"num_seeds", 2}}, ctx, err));

	// 5. Regression: OOC Stage 0 must run `setparam` for XC7 `parameter real` overrides AFTER
	//    `hierarchy -check`, otherwise `hierarchy` rejects parameters stripped from `cells_xtra_slang.v`
	//    (e.g. REF_JITTER1, CLKOUT3_PHASE) before `synth_xilinx` loads the full `cells_xtra.v`.
	auto sys_tools = verilog::fpga_project_settings::detect_system_tools("", /*probe_versions=*/true);
	if (!sys_tools.yosys_path.empty() && sys_tools.yosys_has_slang) {
		// Use a workspace-visible directory (systemd sandbox uses private /tmp)
		const fs::path ooc_work = fs::current_path() / std::format(".turbostar_xc7_ooc_test_{}", static_cast<long>(getpid()));
		fs::remove_all(ooc_work, ec);
		fs::create_directories(ooc_work, ec);
		const fs::path ooc_sv = ooc_work / "ooc_pll_top.sv";
		write_text_file(ooc_sv,
		                "module sub_cnt_a(input logic clk, output logic [7:0] q);\n"
		                "  always_ff @(posedge clk) q <= q + 8'd1;\n"
		                "endmodule\n"
		                "module sub_cnt_b(input logic clk, output logic [7:0] q);\n"
		                "  always_ff @(posedge clk) q <= q + 8'd3;\n"
		                "endmodule\n"
		                "module ooc_pll_top(input logic clk, output logic [7:0] q);\n"
		                "  logic clk_i, fb, clk90, clk90_buf;\n"
		                "  logic [7:0] qa, qb;\n"
		                "  IBUF u_ib (.I(clk), .O(clk_i));\n"
		                "  PLLE2_BASE #(\n"
		                "    .BANDWIDTH(\"OPTIMIZED\"),\n"
		                "    .CLKFBOUT_MULT(10),\n"
		                "    .CLKIN1_PERIOD(10.0),\n"
		                "    .DIVCLK_DIVIDE(1),\n"
		                "    .CLKOUT3_DIVIDE(3),\n"
		                "    .CLKOUT3_PHASE(90.0),\n"
		                "    .CLKOUT3_DUTY_CYCLE(0.5),\n"
		                "    .REF_JITTER1(0.01)\n"
		                "  ) u_pll (\n"
		                "    .CLKIN1(clk_i), .CLKFBIN(fb), .CLKFBOUT(fb), .CLKOUT3(clk90),\n"
		                "    .RST(1'b0), .PWRDWN(1'b0)\n"
		                "  );\n"
		                "  BUFG u_bg (.I(clk90), .O(clk90_buf));\n"
		                "  sub_cnt_a u_a (.clk(clk90_buf), .q(qa));\n"
		                "  sub_cnt_b u_b (.clk(clk90_buf), .q(qb));\n"
		                "  assign q = qa ^ qb;\n"
		                "endmodule\n");
		const fs::path out_json = ooc_work / "ooc_pll_top.json";
		const std::vector<std::string> ooc_srcs = {ooc_sv.string()};
		verilog::yosys_ooc_result ooc_res;
		bool ok = verilog::yosys_ooc_synthesizer::synthesize(
		    verilog::yosys_ooc_options{
		        .yosys_bin = sys_tools.yosys_path,
		        .use_slang = true,
		        .yosys_inc_flags = "",
		        .source_files = ooc_srcs,
		        .target = "xc7",
		        .top_module = "ooc_pll_top",
		        .out_json_path = out_json.string(),
		        .safe_yosys_args = "",
		        .no_abc9 = false,
		        .run_check = false,
		        .timeout_sec = 60,
		        .min_ooc_cells = 1,
		        .cache_dir = (ooc_work / "ooc_cache").string(),
		        .is_cancelled = {},
		        .on_progress = {},
		    },
		    ooc_res);
		if (!ok) {
			std::cerr << "OOC error: " << ooc_res.error << "\n" << ooc_res.combined_log << "\n";
		}
		assert(ok);
		assert(ooc_res.used_ooc);
		assert(fs::is_regular_file(out_json));
		std::ifstream ifs(out_json);
		nlohmann::json j = nlohmann::json::parse(ifs);
		const auto &pll_params = j["modules"]["ooc_pll_top"]["cells"]["u_pll"]["parameters"];
		assert(pll_params.at("CLKOUT3_PHASE") == "90.0");
		assert(pll_params.at("REF_JITTER1") == "0.01");
		fs::remove_all(ooc_work, ec);
	}
}

} // namespace

int main()
{
	test_watchdog::setup_watchdog();

	const fs::path tmp_dir = fs::temp_directory_path() / "turbostar_test_verilog_security";
	std::error_code ec;
	fs::remove_all(tmp_dir, ec);
	fs::create_directories(tmp_dir, ec);

	test_readmem_sandbox_blocks_ancestor_and_symlink_escape(tmp_dir);
	test_fpga_settings_and_compile_reject_injection(tmp_dir);
	test_logic_depth_injection_and_netlist_src_sandbox(tmp_dir);
	test_pnr_timing_rejects_injection(tmp_dir);
	test_stale_rtl_warning_blocks_parent_escape(tmp_dir);
	test_vcd_tools_purity_and_sidecar_write_validation(tmp_dir);
	test_module_scanner_ignores_ancestor_dot_or_build_dirs(tmp_dir);
	test_project_map_family_and_compile_settings_purity();
	test_port_timing_change_tracking_and_ranking();
	test_compile_style_and_alt_linter_parsers();
	test_formal_git_equiv_validation();
	test_project_map_dag_no_exponential_blowup(tmp_dir);
	test_yosys_scc_parsing_and_attribution(tmp_dir);
	test_verilog_include_dirs_and_yosys_flags(tmp_dir);
	test_formal_parallel_workdir_and_task_locks(tmp_dir);
	test_artix7_xc7_target_support(tmp_dir);
	test_sv_package_ordering_hierarchy_and_slang(tmp_dir);
	test_vcd_search_condition_and_scope(tmp_dir);
	test_verilog_simulate_plusargs_validation(tmp_dir);
	test_yosys_ooc_synthesizer();
	test_verilog_area_info(tmp_dir);
	test_parallel_update_timing(tmp_dir);
	test_synth_file_pragmas(tmp_dir);
	test_area_info_git_ref(tmp_dir);
	test_asic_tool_and_pdk_detection(tmp_dir);
	test_formal_param_pragma(tmp_dir);
	test_yosys_slang_mode_detection(tmp_dir);
	test_xilinx_chipdb_and_default_xdc(tmp_dir);
	test_vcd_signal_not_found_suggestions();
	test_simulate_bare_tb_name_and_area_smells_only(tmp_dir);
	test_systemverilog_project_init(tmp_dir);
	test_sim_build_cache_include_invalidation(tmp_dir);
	test_xc7_board_xdc_extra_sources_and_unisim_libs(tmp_dir);
	test_xc7_real_params_prjxray_and_bitstream_options(tmp_dir);

	fs::remove_all(tmp_dir, ec);
	std::cout << "All test_verilog_security tests passed!\n";
	return 0;
}
