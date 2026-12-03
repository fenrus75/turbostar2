// Tested source file: src/plugins/verilog/verilog_formal_tool.cpp, src/plugins/verilog/verilog_formal_validator.cpp
#include "agentlib/tool_context.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/verilog_formal_tool.h"
#include "plugins/verilog/verilog_formal_validator.h"
#include "plugins/verilog/verilog_project_settings_validator.h"
#include "test_watchdog.h"
#include "vfs/system_vfs_provider.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

static void test_validator()
{
	tools::verilog_formal_validator v;
	agentlib::tool_context ctx;
	std::string err;

	// Default empty args should be valid (mode=all, depth=20, solver=auto, timeout=120)
	assert(v.validate_args(nlohmann::json::object(), ctx, err));

	// Explicit valid args including prove+cover, parameter overrides, and verbose
	nlohmann::json good = {
		{"module", "alu8"},
		{"mode", "prove+cover"},
		{"depth", 15},
		{"solver", "bitwuzla"},
		{"timeout_sec", 60},
		{"parameters", {{"COUNTER_BITS", 4}, {"WIDTH", "8'd16"}}},
		{"verbose", true},
	};
	assert(v.validate_args(good, ctx, err));
	assert(v.validate_args(nlohmann::json{{"mode", "bmc+cover"}}, ctx, err));

	// Invalid parameter name / shell injection rejected
	assert(!v.validate_args(nlohmann::json{{"parameters", {{"BAD;NAME", "4"}}}}, ctx, err));
	assert(!v.validate_args(nlohmann::json{{"parameters", {{"COUNTER_BITS", "4; rm -rf /"}}}}, ctx, err));

	// Invalid mode
	nlohmann::json bad_mode = {{"mode", "bogus"}};
	assert(!v.validate_args(bad_mode, ctx, err));
	assert(err.find("mode") != std::string::npos);

	// Invalid solver
	nlohmann::json bad_solver = {{"solver", "unknown_solver"}};
	assert(!v.validate_args(bad_solver, ctx, err));
	assert(err.find("solver") != std::string::npos);

	// Out-of-range depth and timeout_sec are clamped cleanly; timeout_seconds and wait_sec/wait_for_time aliases accepted
	nlohmann::json clamped = {{"depth", 0}, {"timeout_sec", 99999}, {"wait_sec", 0}};
	assert(v.validate_args(clamped, ctx, err));
	assert(v.validate_args(nlohmann::json{{"timeout_seconds", 90}, {"wait_for_time", 45}}, ctx, err));

	// Mutation coverage modes ('mutate' and 'gaps') and parameters validate cleanly
	assert(v.validate_args(nlohmann::json{{"mode", "mutate"}, {"mutations", 25}, {"seed", 42}, {"skip_sim", true}}, ctx, err));
	assert(v.validate_args(nlohmann::json{{"mode", "gaps"}, {"module", "alu8"}, {"max_findings", 5}, {"mutations", 60}}, ctx, err));

	// Control characters in module name are rejected
	nlohmann::json bad_mod = {{"module", "alu8\x1b[31m"}};
	assert(!v.validate_args(bad_mod, ctx, err));
}

static void test_find_executable_tilde_expansion()
{
	const char *home = std::getenv("HOME");
	assert(home && *home);

	fs::path bin_dir = fs::path(home) / "custom_sby_test_bin";
	fs::create_directories(bin_dir);
	fs::path fake_exe = bin_dir / "fake_sby_probe";
	{
		std::ofstream out(fake_exe);
		out << "#!/bin/sh\nexit 0\n";
	}
	::chmod(fake_exe.c_str(), 0755);

	// Direct ~/ path expansion
	std::string direct = fs_utils::find_executable("~/custom_sby_test_bin/fake_sby_probe");
	assert(direct == fake_exe.string());

	// PATH entry with leading ~/
	const char *orig_path = std::getenv("PATH");
	std::string saved_path = orig_path ? orig_path : "";
	std::string new_path = "~/custom_sby_test_bin:" + saved_path;
	::setenv("PATH", new_path.c_str(), 1);

	std::string via_path = fs_utils::find_executable("fake_sby_probe");
	assert(via_path == fake_exe.string());

	::setenv("PATH", saved_path.c_str(), 1);
	fs::remove_all(bin_dir);
}

static void test_sby_path_settings_roundtrip()
{
	fs::path tmp_proj = fs::temp_directory_path() / ("test_formal_cfg_" + std::to_string(getpid()));
	fs::remove_all(tmp_proj);
	fs::create_directories(tmp_proj);

	verilog::fpga_target_config cfg;
	cfg.target = "ice40";
	cfg.device = "hx1k";
	cfg.package = "tq144";
	cfg.sby_path = "~/external/oss-cad-suite/bin/sby";

	std::string out_path;
	std::string err;
	assert(verilog::fpga_project_settings::save_to_project(tmp_proj.string(), cfg, out_path, err));

	verilog::fpga_target_config loaded;
	assert(verilog::fpga_project_settings::load_from_project(tmp_proj.string(), loaded, err));
	assert(loaded.sby_path == "~/external/oss-cad-suite/bin/sby");

	// Verify verilog_project_settings_validator accepts sby_path and rejects control chars
	tools::verilog_project_settings_validator vps;
	agentlib::tool_context ctx;
	assert(vps.validate_args(nlohmann::json{{"action", "set"}, {"sby_path", "~/external/oss-cad-suite/bin/sby"}}, ctx, err));
	assert(!vps.validate_args(nlohmann::json{{"action", "set"}, {"sby_path", "bad\x1bpath"}}, ctx, err));

	// Verify format_summary includes sby_path and System EDA Environment entries
	verilog::fpga_system_tools sys_tools;
	sys_tools.verilator_path = "/usr/bin/verilator";
	sys_tools.verilator_version = "Verilator 5.034";
	sys_tools.verilator_coverage_path = "/usr/bin/verilator_coverage";
	sys_tools.cxx_compiler_path = "/usr/bin/g++";
	sys_tools.make_path = "/usr/bin/make";
	sys_tools.yosys_path = "/opt/oss-cad-suite/bin/yosys";
	sys_tools.yosys_version = "Yosys 0.51";
	sys_tools.yosys_has_slang = true;
	sys_tools.sby_path = "/opt/oss-cad-suite/bin/sby";
	sys_tools.yosys_smtbmc_path = "/opt/oss-cad-suite/bin/yosys-smtbmc";
	sys_tools.eqy_path = "/opt/oss-cad-suite/bin/eqy";
	sys_tools.available_smt_solvers = {"bitwuzla", "z3"};
	std::string summary = verilog::fpga_project_settings::format_summary(loaded, sys_tools, {});
	assert(summary.find("sby_path") != std::string::npos);
	assert(summary.find("Verilator 5.034") != std::string::npos);
	assert(summary.find("verilator_coverage") != std::string::npos);
	assert(summary.find("C++ Build Tools") != std::string::npos);
	assert(summary.find("Yosys 0.51") != std::string::npos);
	assert(summary.find("`slang` (`read_slang`) plugin available") != std::string::npos);
	assert(summary.find("SymbiYosys (`sby`)") != std::string::npos);
	assert(summary.find("yosys-smtbmc") != std::string::npos);
	assert(summary.find("bitwuzla, z3") != std::string::npos);
	assert(summary.find("`eqy`") != std::string::npos);
	// Missing nextpnr targets triggers remediation hint
	assert(summary.find("Missing EDA tools:") != std::string::npos);

	// Verify remediation hint disappears when all core tools are present
	sys_tools.available_targets = {"ice40"};
	std::string complete_summary = verilog::fpga_project_settings::format_summary(loaded, sys_tools, {});
	assert(complete_summary.find("Missing EDA tools:") == std::string::npos);

	// Verify explicit empty string ("") clears optional settings (nextpnr_args, yosys_synth_args, sby_path)
	{
		verilog::fpga_target_config seed_cfg;
		seed_cfg.target = "ice40";
		seed_cfg.device = "hx8k";
		seed_cfg.top_module = "main";
		seed_cfg.freq_mhz = 50.0;
		seed_cfg.nextpnr_args = "--opt-timing";
		seed_cfg.yosys_synth_args = "-abc9";
		seed_cfg.sby_path = "~/external/oss-cad-suite/bin/sby";
		std::string saved_path;
		assert(verilog::fpga_project_settings::save_to_project(tmp_proj.string(), seed_cfg, saved_path, err));

		agentlib::tool_context clear_ctx;
		clear_ctx.fs_security.set_working_directory(tmp_proj.string());
		clear_ctx.fs_security.add_allowed_root(tmp_proj, agentlib::access_type::write);
		nlohmann::json clear_args = {
			{"action", "set"},
			{"nextpnr_args", ""},
			{"yosys_synth_args", ""},
			{"sby_path", ""},
		};
		assert(vps.validate_args(clear_args, clear_ctx, err));
		auto tool = vps.create_tool(clear_args);
		tool->execute(clear_ctx);

		verilog::fpga_target_config after_clear;
		assert(verilog::fpga_project_settings::load_from_project(tmp_proj.string(), after_clear, err));
		assert(after_clear.target == "ice40");
		assert(after_clear.nextpnr_args.empty());
		assert(after_clear.yosys_synth_args.empty());
		assert(after_clear.sby_path.empty());
		assert(after_clear.port_depth_goal == 20); // default

		// Verify port_depth_goal persistence and format_port_timing_tag bucketing
		nlohmann::json goal_args = {{"action", "set"}, {"port_depth_goal", 12}};
		assert(vps.validate_args(goal_args, clear_ctx, err));
		vps.create_tool(goal_args)->execute(clear_ctx);
		verilog::fpga_target_config after_goal;
		assert(verilog::fpga_project_settings::load_from_project(tmp_proj.string(), after_goal, err));
		assert(after_goal.port_depth_goal == 12);

		verilog::port_timing_info p_in_reg{};
		p_in_reg.name = "a";
		p_in_reg.direction = "input";
		p_in_reg.layers = 0;
		p_in_reg.endpoint = verilog::endpoint_kind::register_cell;
		p_in_reg.endpoint_desc = "Register";
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_reg, 20) == "0 -> Reg");
		p_in_reg.layers = 12;
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_reg, 20) == "comb -> Reg");
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_reg, 0) == "12 -> Reg");
		p_in_reg.layers = 23;
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_reg, 20) == "23 -> Reg!");

		verilog::port_timing_info p_in_out{};
		p_in_out.name = "b";
		p_in_out.direction = "input";
		p_in_out.layers = 15;
		p_in_out.endpoint = verilog::endpoint_kind::output_port;
		p_in_out.endpoint_desc = "Output";
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_out, 20) == "comb -> Out");
		p_in_out.layers = 21;
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_in_out, 20) == "21 -> Out (comb)!");

		verilog::port_timing_info p_out_reg{};
		p_out_reg.name = "y";
		p_out_reg.direction = "output";
		p_out_reg.layers = 7;
		p_out_reg.endpoint = verilog::endpoint_kind::register_cell;
		p_out_reg.endpoint_desc = "Register";
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_out_reg, 20) == "comb <- Reg");
		p_out_reg.layers = 25;
		assert(verilog::netlist_graph_analyzer::format_port_timing_tag(p_out_reg, 20) == "25 <- Reg!");
	}

	fs::remove_all(tmp_proj);
}

static void test_unchecked_output_ports_audit()
{
	fs::path tmp_proj = fs::temp_directory_path() / ("test_formal_out_audit_" + std::to_string(getpid()));
	fs::remove_all(tmp_proj);
	fs::create_directories(tmp_proj / "src");
	fs::create_directories(tmp_proj / "formal");

	fs::path rtl_file = tmp_proj / "src" / "demo_unit.sv";
	{
		std::ofstream ofs(rtl_file);
		ofs << "module demo_unit (\n"
		    << "    input  logic       clk,\n"
		    << "    input  logic       rst,\n"
		    << "    output logic       valid,\n"
		    << "    output logic [7:0] data,\n"
		    << "    output logic       err,\n"
		    << "    output logic       busy\n"
		    << ");\n"
		    << "    assign valid = 1'b0;\n"
		    << "    assign data  = 8'h00;\n"
		    << "    assign err   = 1'b0;\n"
		    << "    assign busy  = 1'b0;\n"
		    << "endmodule\n";
	}

	fs::path props_file = tmp_proj / "formal" / "demo_unit_props.sv";
	{
		std::ofstream ofs(props_file);
		ofs << "module demo_unit_props (\n"
		    << "    input logic       clk,\n"
		    << "    input logic       rst,\n"
		    << "    input logic       valid,\n"
		    << "    input logic [7:0] data_p,\n"
		    << "    input logic       err,\n"
		    << "    input logic       busy\n"
		    << ");\n"
		    << "    logic data_ok;\n"
		    << "    assign data_ok = (data_p == 8'h00);\n"
		    << "    always @(posedge clk) begin\n"
		    << "        if (rst) assert (!valid) else $error(\"err=%b\", err);\n"
		    << "        assert (data_ok);\n"
		    << "        cover (busy);\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind demo_unit demo_unit_props u_props (.*, .data_p(data));\n";
	}

	std::vector<std::string> rtl_files = {rtl_file.string()};
	std::vector<std::string> formal_files = {props_file.string()};

	// valid is asserted directly; data is asserted via helper `data_ok` + `.data_p(data)` bind remap.
	// err is only in `$error(...)` and busy is only in `cover(...)`, so both must be flagged!
	auto unchecked = tools::verilog_formal_tool::find_unchecked_output_ports("demo_unit", rtl_files, formal_files);
	assert(unchecked.size() == 2);
	assert(unchecked[0] == "err");
	assert(unchecked[1] == "busy");

	// Transitive control-cone check: output ports driving helper vars via `case (port)` or `if (port)`
	// inside always_comb, where the helper is asserted, must be recognized as checked.
	fs::path cone_rtl = tmp_proj / "src" / "fetch_cone.sv";
	{
		std::ofstream ofs(cone_rtl);
		ofs << "module fetch_cone (\n"
		    << "    input  logic       clk,\n"
		    << "    output logic [7:0] opcode,\n"
		    << "    output logic       opcode_ready,\n"
		    << "    output logic       prefix_seen,\n"
		    << "    output logic       unused_out\n"
		    << ");\n"
		    << "    assign opcode = 8'h90;\n"
		    << "    assign opcode_ready = 1'b1;\n"
		    << "    assign prefix_seen = 1'b0;\n"
		    << "    assign unused_out = 1'b0;\n"
		    << "endmodule\n";
	}
	fs::path cone_props = tmp_proj / "formal" / "fetch_cone_props.sv";
	{
		std::ofstream ofs(cone_props);
		ofs << "module fetch_cone_props (\n"
		    << "    input logic       clk,\n"
		    << "    input logic [7:0] opcode,\n"
		    << "    input logic       opcode_ready,\n"
		    << "    input logic       prefix_seen,\n"
		    << "    input logic       unused_out\n"
		    << ");\n"
		    << "    logic f_is_prefix;\n"
		    << "    logic f_seen;\n"
		    << "    always_comb begin\n"
		    << "        f_is_prefix = 1'b0;\n"
		    << "        case (opcode)\n"
		    << "            8'hF2, 8'hF3: f_is_prefix = 1'b1;\n"
		    << "            default: ;\n"
		    << "        endcase\n"
		    << "        f_seen = 1'b0;\n"
		    << "        if (prefix_seen) f_seen = 1'b1;\n"
		    << "    end\n"
		    << "    always @(posedge clk) begin\n"
		    << "        assert (opcode_ready == !f_is_prefix);\n"
		    << "        assert (!f_seen);\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind fetch_cone fetch_cone_props u_props (.*);\n";
	}
	std::vector<std::string> cone_rtls = {cone_rtl.string()};
	std::vector<std::string> cone_formals = {cone_props.string()};
	auto cone_unchecked = tools::verilog_formal_tool::find_unchecked_output_ports("fetch_cone", cone_rtls, cone_formals);
	assert(cone_unchecked.size() == 1);
	assert(cone_unchecked[0] == "unused_out");

	// Verify always_comb missing top-of-block default diagnostic
	fs::path comb_rtl = tmp_proj / "src" / "decode_comb.sv";
	{
		std::ofstream ofs(comb_rtl);
		ofs << "module decode_comb (\n"
		    << "    input  logic [2:0] sel,\n"
		    << "    output logic [3:0] good_op,\n"
		    << "    output logic [3:0] bad_op\n"
		    << ");\n"
		    << "    always_comb begin\n"
		    << "        good_op = 4'd0;\n"
		    << "        case (sel)\n"
		    << "            3'd0: begin good_op = 4'd1; bad_op = 4'd2; end\n"
		    << "            default: begin good_op = 4'd3; bad_op = 4'd4; end\n"
		    << "        endcase\n"
		    << "    end\n"
		    << "endmodule\n";
	}
	std::vector<std::string> comb_rtls = {comb_rtl.string()};
	auto comb_findings = tools::verilog_formal_tool::find_always_comb_missing_defaults("decode_comb", comb_rtls);
	assert(comb_findings.size() == 1);
	assert(comb_findings[0].find("bad_op") != std::string::npos);

	// `// formal: ignore_outputs=err` suppresses `err` while still flagging `busy`
	{
		std::ofstream ofs(props_file, std::ios::trunc);
		ofs << "// formal: ignore_outputs=err // verified in unit testbench\n"
		    << "module demo_unit_props (input logic clk, input logic rst, input logic valid, input logic [7:0] data_p, input logic err, input logic busy);\n"
		    << "    always @(posedge clk) begin\n"
		    << "        assert (!valid && data_p == 8'h00);\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind demo_unit demo_unit_props u_props (.*, .data_p(data));\n";
	}
	auto unchecked_waived = tools::verilog_formal_tool::find_unchecked_output_ports("demo_unit", rtl_files, formal_files);
	assert(unchecked_waived.size() == 1 && unchecked_waived[0] == "busy");

	// Now pin down err and busy too (with assume but no cover) -> 0 unchecked outputs, but assumes_without_covers is true
	{
		std::ofstream ofs(props_file, std::ios::trunc);
		ofs << "module demo_unit_props (\n"
		    << "    input logic       clk,\n"
		    << "    input logic       rst,\n"
		    << "    input logic       valid,\n"
		    << "    input logic [7:0] data_p,\n"
		    << "    input logic       err,\n"
		    << "    input logic       busy\n"
		    << ");\n"
		    << "    always @(posedge clk) begin\n"
		    << "        assume (!rst);\n"
		    << "        // cover (busy); -- commented out, must not count\n"
		    << "        assert (!valid && !err && !busy && data_p == 8'h00);\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind demo_unit demo_unit_props u_props (.*, .data_p(data));\n";
	}
	auto unchecked2 = tools::verilog_formal_tool::find_unchecked_output_ports("demo_unit", rtl_files, formal_files);
	assert(unchecked2.empty());
	assert(tools::verilog_formal_tool::has_assumes_without_covers(formal_files));

	// Adding a real cover() clears the assumes_without_covers flag
	{
		std::ofstream ofs(props_file, std::ios::trunc);
		ofs << "module demo_unit_props (input logic clk, input logic rst, input logic busy);\n"
		    << "    always @(posedge clk) begin\n"
		    << "        assume (!rst);\n"
		    << "        cover (busy);\n"
		    << "    end\n"
		    << "endmodule\n";
	}
	assert(!tools::verilog_formal_tool::has_assumes_without_covers(formal_files));

	fs::remove_all(tmp_proj);
}

static void test_formal_comment_pragmas_and_precedence()
{
	fs::path tmp_proj = fs::temp_directory_path() / ("test_formal_pragmas_" + std::to_string(getpid()));
	fs::remove_all(tmp_proj);
	fs::create_directories(tmp_proj / "formal");

	fs::path pfile = tmp_proj / "formal" / "div_mod_props.sv";
	{
		std::ofstream ofs(pfile);
		ofs << "// formal: depth=26 timeout=90 unknown_key=123 // initial estimate\n"
		    << "  // FORMAL: DEPTH=30 solver=BITWUZLA mode=prove+cover // 16-bit divider takes 24+ cycles\n"
		    << "module div_mod_props (input logic clk);\n"
		    << "endmodule\n";
	}

	std::vector<std::string> files = {pfile.string()};
	auto pragma = tools::verilog_formal_tool::parse_formal_pragmas(files);
	assert(pragma.depth.has_value() && *pragma.depth == 30);
	assert(pragma.timeout_sec.has_value() && *pragma.timeout_sec == 90);
	assert(pragma.solver.has_value() && *pragma.solver == "bitwuzla");
	assert(pragma.mode.has_value() && *pragma.mode == "prove+cover");

	// Precedence 1: omitted tool args -> pragma overrides defaults
	tools::verilog_formal_args omitted_args;
	int eff_depth = 0;
	bool from_pragma = false;
	int eff_timeout = 0;
	std::string eff_solver, eff_mode;
	tools::verilog_formal_tool::resolve_module_formal_config(
		omitted_args, pragma, eff_depth, from_pragma, eff_timeout, eff_solver, eff_mode
	);
	assert(eff_depth == 30 && from_pragma);
	assert(eff_timeout == 90);
	assert(eff_solver == "bitwuzla");
	assert(eff_mode == "prove+cover");

	// Precedence 2: explicit tool args (even if equal to default 20!) override pragma
	tools::verilog_formal_args explicit_args;
	explicit_args.depth = 20;
	explicit_args.depth_explicit = true;
	explicit_args.timeout_sec = 45;
	explicit_args.timeout_explicit = true;
	explicit_args.solver = "z3";
	explicit_args.solver_explicit = true;
	explicit_args.mode = "bmc";
	explicit_args.mode_explicit = true;
	tools::verilog_formal_tool::resolve_module_formal_config(
		explicit_args, pragma, eff_depth, from_pragma, eff_timeout, eff_solver, eff_mode
	);
	assert(eff_depth == 20 && !from_pragma);
	assert(eff_timeout == 45);
	assert(eff_solver == "z3");
	assert(eff_mode == "bmc");

	// Clamping test
	{
		std::ofstream ofs(pfile, std::ios::trunc);
		ofs << "// formal: depth=9999 timeout=1 solver=bogus mode=bogus\n";
	}
	auto clamped = tools::verilog_formal_tool::parse_formal_pragmas(files);
	assert(clamped.depth.has_value() && *clamped.depth == 500);
	assert(clamped.timeout_sec.has_value() && *clamped.timeout_sec == 5);
	assert(!clamped.solver.has_value());
	assert(!clamped.mode.has_value());

	// One-shot per-session depth pragma hint
	tools::verilog_formal_tool::reset_session_hints_for_test();
	assert(tools::verilog_formal_tool::maybe_format_depth_pragma_hint(20, "formal/div_mod_props.sv").empty());
	std::string hint1 = tools::verilog_formal_tool::maybe_format_depth_pragma_hint(25, "formal/div_mod_props.sv");
	assert(hint1.find("// formal: depth=25") != std::string::npos);
	assert(hint1.find("formal/div_mod_props.sv") != std::string::npos);
	// Second call in the same session is suppressed for token efficiency
	assert(tools::verilog_formal_tool::maybe_format_depth_pragma_hint(30, "formal/mul_mod_props.sv").empty());

	// Verify system://verilog/formal_template_props.sv and formal_comb_template_props.sv are served via VFS
	turbostar::system_vfs_provider vfs;
	auto tmpl_handle = vfs.read_file("system://verilog/formal_template_props.sv");
	assert(tmpl_handle.has_value() && *tmpl_handle != nullptr);
	std::string_view tmpl_content = (*tmpl_handle)->view();
	assert(tmpl_content.find("// formal: depth=30") != std::string_view::npos);
	assert(tmpl_content.find("out_data == $past(out_data)") != std::string_view::npos);
	assert(tmpl_content.find("f_past_valid") != std::string_view::npos);
	assert(tmpl_content.find("bind <module>") != std::string_view::npos);

	auto comb_handle = vfs.read_file("system://verilog/formal_comb_template_props.sv");
	assert(comb_handle.has_value() && *comb_handle != nullptr);
	std::string_view comb_content = (*comb_handle)->view();
	assert(comb_content.find("// formal: depth=1") != std::string_view::npos);
	assert(comb_content.find("always_comb") != std::string_view::npos);
	assert(comb_content.find("bind <module>") != std::string_view::npos);

	fs::remove_all(tmp_proj);
}

static void test_assume_guarantee_audit()
{
	fs::path tmp_proj = fs::temp_directory_path() / ("test_formal_ag_" + std::to_string(getpid()));
	fs::remove_all(tmp_proj);
	fs::create_directories(tmp_proj / "src");
	fs::create_directories(tmp_proj / "formal");

	fs::path prod_sv = tmp_proj / "src" / "prod_mod.sv";
	{
		std::ofstream ofs(prod_sv);
		ofs << "module prod_mod (input logic clk, input logic rst, output logic op_a, output logic op_b, output logic st_x, output logic st_y);\n"
		    << "    assign op_a = 1'b0; assign op_b = 1'b0; assign st_x = 1'b0; assign st_y = 1'b0;\n"
		    << "endmodule\n";
	}
	fs::path cons_sv = tmp_proj / "src" / "cons_mod.sv";
	{
		std::ofstream ofs(cons_sv);
		ofs << "module cons_mod (input logic clk, input logic rst, input logic a_in, input logic b_in, input logic x_in, input logic y_in, input logic ext_in);\n"
		    << "endmodule\n";
	}
	fs::path top_sv = tmp_proj / "src" / "top_mod.sv";
	{
		std::ofstream ofs(top_sv);
		ofs << "module top_mod (input logic clk, input logic rst, input logic ext_in);\n"
		    << "    logic w_a, w_b, w_x, w_y;\n"
		    << "    prod_mod u_prod (.clk(clk), .rst(rst), .op_a(w_a), .op_b(w_b), .st_x(w_x), .st_y(w_y));\n"
		    << "    cons_mod u_cons (.clk(clk), .rst(rst), .a_in(w_a), .b_in(w_b), .x_in(w_x), .y_in(w_y), .ext_in(ext_in));\n"
		    << "endmodule\n";
	}
	fs::path cons_props = tmp_proj / "formal" / "cons_mod_props.sv";
	{
		std::ofstream ofs(cons_props);
		ofs << "module cons_mod_props (input logic clk, input logic rst, input logic a_in, input logic b_in, input logic x_in, input logic y_in, input logic ext_in);\n"
		    << "    logic f_past_valid = 1'b0;\n"
		    << "    always_ff @(posedge clk) begin if (!f_past_valid) assume (rst); f_past_valid <= 1'b1; end\n"
		    << "    always_comb if (!rst) begin\n"
		    << "        assume (!(a_in && b_in));\n"
		    << "        assume (!(x_in && y_in));\n"
		    << "        assume (ext_in == 1'b0);\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind cons_mod cons_mod_props u_cons_props (.*);\n";
	}
	fs::path prod_props = tmp_proj / "formal" / "prod_mod_props.sv";
	{
		std::ofstream ofs(prod_props);
		ofs << "module prod_mod_props (input logic clk, input logic rst, input logic op_a, input logic op_b, input logic st_x, input logic st_y, input logic [1:0] st, input logic is_halt);\n"
		    << "    always_ff @(posedge clk) if (!rst) begin\n"
		    << "        // Non-mutex assert mentioning op_a and op_b must NOT satisfy a mutex assume!(a_in && b_in)!\n"
		    << "        assert (!is_halt || !(op_a || op_b));\n"
		    << "        // st_x and st_y are mutually exclusive by distinct state constants\n"
		    << "        assert (st_x == (st == 2'd1));\n"
		    << "        assert (st_y == (st == 2'd2));\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind prod_mod prod_mod_props u_prod_props (.*);\n";
	}

	std::vector<std::string> rtl_files = {prod_sv.string(), cons_sv.string(), top_sv.string()};
	std::vector<std::string> formal_files = {cons_props.string(), prod_props.string()};

	// Should flag ONLY `!(a_in && b_in)` (x_in/y_in matched via state_eq_outputs; ext_in is external; rst is reset)
	auto gaps = tools::verilog_formal_tool::audit_assume_guarantee_pairs("cons_mod", rtl_files, formal_files, tmp_proj.string());
	assert(gaps.size() == 1);
	assert(gaps[0].assume_expr == "!(a_in && b_in)");
	assert(gaps[0].reason.find("prod_mod") != std::string::npos);

	// Inline `// formal-ok: <reason>` on the assume line suppresses the gap
	{
		std::ofstream ofs(cons_props, std::ios::trunc);
		ofs << "module cons_mod_props (input logic clk, input logic rst, input logic a_in, input logic b_in, input logic x_in, input logic y_in, input logic ext_in);\n"
		    << "    always_comb if (!rst) begin\n"
		    << "        assume (!(a_in && b_in)); // formal-ok: guaranteed by software ABI\n"
		    << "        assume (!(x_in && y_in));\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind cons_mod cons_mod_props u_cons_props (.*);\n";
	}
	auto gaps_waived = tools::verilog_formal_tool::audit_assume_guarantee_pairs("cons_mod", rtl_files, formal_files, tmp_proj.string());
	assert(gaps_waived.empty());

	// Restore unwaived assume and verify matching $countones assert in prod_mod_props closes the gap -> 0 findings
	{
		std::ofstream ofs(cons_props, std::ios::trunc);
		ofs << "module cons_mod_props (input logic clk, input logic rst, input logic a_in, input logic b_in, input logic x_in, input logic y_in, input logic ext_in);\n"
		    << "    always_comb if (!rst) begin\n"
		    << "        assume (!(a_in && b_in));\n"
		    << "        assume (!(x_in && y_in));\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind cons_mod cons_mod_props u_cons_props (.*);\n";
	}
	{
		std::ofstream ofs(prod_props, std::ios::trunc);
		ofs << "module prod_mod_props (input logic clk, input logic rst, input logic op_a, input logic op_b, input logic st_x, input logic st_y, input logic [1:0] st);\n"
		    << "    always_ff @(posedge clk) if (!rst) begin\n"
		    << "        assert ($countones({op_a, op_b}) <= 1);\n"
		    << "        assert (st_x == (st == 2'd1));\n"
		    << "        assert (st_y == (st == 2'd2));\n"
		    << "    end\n"
		    << "endmodule\n"
		    << "bind prod_mod prod_mod_props u_prod_props (.*);\n";
	}
	auto gaps2 = tools::verilog_formal_tool::audit_assume_guarantee_pairs("cons_mod", rtl_files, formal_files, tmp_proj.string());
	assert(gaps2.empty());

	fs::remove_all(tmp_proj);
}

int main()
{
	test_watchdog::setup_watchdog(30);

	test_validator();
	test_find_executable_tilde_expansion();
	test_sby_path_settings_roundtrip();
	test_unchecked_output_ports_audit();
	test_formal_comment_pragmas_and_precedence();
	test_assume_guarantee_audit();

	// Verify // formal: mutations=N pragma parsing
	{
		fs::path mut_props = fs::temp_directory_path() / "test_mut_pragma_props.sv";
		{
			std::ofstream ofs(mut_props);
			ofs << "// formal: depth=26 mutations=15 solver=bitwuzla\nmodule m_props; endmodule\n";
		}
		std::vector<std::string> files = {mut_props.string()};
		auto p = tools::verilog_formal_tool::parse_formal_pragmas(files);
		assert(p.depth.has_value() && *p.depth == 26);
		assert(p.mutations.has_value() && *p.mutations == 15);
		assert(p.solver.has_value() && *p.solver == "bitwuzla");
		fs::remove(mut_props);
	}

	std::cout << "PASS: test_verilog_formal\n";
	return 0;
}
