// Tested source file: src/plugins/verilog/verilog_design_vfs.cpp
#include "plugins/verilog/verilog_design_vfs.h"
#include "fs_utils.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "unit/test_watchdog.h"
#include "vfs/system_vfs_provider.h"

namespace fs = std::filesystem;

static void test_uri_and_sidecar_roundtrip()
{
	verilog::verilog_design_vfs::register_vfs_subtree();
	turbostar::system_vfs_provider provider;

	assert(verilog::verilog_design_vfs::relative_design_stem("/proj", "/proj/src/sequencer_mod.sv") == "src/sequencer_mod");
	assert(verilog::verilog_design_vfs::sidecar_uri("/proj", "/proj/rtl/core/alu.sv", "formal.md") ==
	       "system://verilog/design/rtl/core/alu.formal.md");

	// Write two distinct modules' sidecars and verify neither clobbers the other
	std::string uri_a = verilog::verilog_design_vfs::write_sidecar(
	    "/proj", "/proj/src/alu_mod.sv", "formal.md", "# ALU Formal PASS\n");
	std::string uri_b = verilog::verilog_design_vfs::write_sidecar(
	    "/proj", "/proj/src/decode_mod.sv", "mutation.md", "# Decode Mutation 95%\n");

	assert(uri_a == "system://verilog/design/src/alu_mod.formal.md");
	assert(uri_b == "system://verilog/design/src/decode_mod.mutation.md");
	assert(provider.exists(uri_a));
	assert(provider.exists(uri_b));

	auto ha = provider.read_file(uri_a);
	auto hb = provider.read_file(uri_b);
	assert(ha.has_value() && ha->get()->view().find("# ALU Formal PASS\n") != std::string_view::npos);
	assert(ha->get()->view().find("Generated ") != std::string_view::npos);
	assert(ha->get()->view().find("STALE") == std::string_view::npos);
	assert(hb.has_value() && hb->get()->view().find("# Decode Mutation 95%\n") != std::string_view::npos);

	// Directory listing under system://verilog/ surfaces design/
	auto verilog_entries = provider.list_directory("system://verilog/");
	bool found_design_dir = false;
	for (const auto &e : verilog_entries) {
		if (e.uri == "system://verilog/design/" && e.type == 'D') {
			found_design_dir = true;
		}
	}
	assert(found_design_dir);

	// Directory listing under system://verilog/design/src/ surfaces both sidecars
	auto src_entries = provider.list_directory("system://verilog/design/src/");
	bool found_a = false, found_b = false;
	for (const auto &e : src_entries) {
		if (e.uri == uri_a) found_a = true;
		if (e.uri == uri_b) found_b = true;
	}
	assert(found_a && found_b);

	// Security: path traversal is rejected
	assert(!provider.exists("system://verilog/design/../../etc/passwd"));
	assert(!provider.read_file("system://verilog/design/../../etc/passwd").has_value());
}

static void test_extract_fsm_mermaid_synthetic_and_non_fsm()
{
	const std::string comb_sv =
	    "module adder(input logic [7:0] a, b, output logic [7:0] y);\n"
	    "  assign y = a + b;\n"
	    "endmodule\n";
	assert(!verilog::verilog_design_vfs::extract_fsm_mermaid(comb_sv, "src/adder.sv").has_value());

	const std::string fsm_sv =
	    "module mini_fsm(input logic clk, input logic rst, input logic start, input logic done);\n"
	    "  typedef enum logic [1:0] { ST_IDLE = 2'd0, ST_RUN = 2'd1, ST_DONE = 2'd2 } fsm_t;\n"
	    "  fsm_t state, next_state;\n"
	    "  always_comb begin\n"
	    "    next_state = state;\n"
	    "    unique case (state)\n"
	    "      ST_IDLE: if (start) next_state = ST_RUN;\n"
	    "      ST_RUN:  next_state = done ? ST_DONE : ST_RUN;\n"
	    "      ST_DONE: next_state = ST_IDLE;\n"
	    "      default: next_state = ST_IDLE;\n"
	    "    endcase\n"
	    "  end\n"
	    "  always_ff @(posedge clk) begin\n"
	    "    if (rst) state <= ST_IDLE;\n"
	    "    else state <= next_state;\n"
	    "  end\n"
	    "endmodule\n";

	auto m = verilog::verilog_design_vfs::extract_fsm_mermaid(fsm_sv, "src/mini_fsm.sv");
	assert(m.has_value());
	assert(m->find("stateDiagram-v2") != std::string::npos);
	assert(m->find("[*] --> ST_IDLE : rst") != std::string::npos);
	assert(m->find("ST_IDLE --> ST_RUN : start") != std::string::npos);
	assert(m->find("ST_RUN --> ST_DONE : done") != std::string::npos);
	assert(m->find("ST_RUN --> ST_RUN : !done") != std::string::npos);
	assert(m->find("ST_DONE --> ST_IDLE") != std::string::npos);
	assert(m->find("WARNING (partial extraction)") == std::string::npos);

	// Dynamic/unparsed RHS expression must explicitly flag partial extraction uncertainty
	const std::string dyn_fsm_sv =
	    "module dyn_fsm(input logic clk, input logic rst);\n"
	    "  typedef enum logic [1:0] { ST_A = 2'd0, ST_B = 2'd1 } st_t;\n"
	    "  st_t state, next_state;\n"
	    "  always_comb begin\n"
	    "    case (state)\n"
	    "      ST_A: next_state = ST_B;\n"
	    "      ST_B: next_state = compute_next(state);\n"
	    "    endcase\n"
	    "  end\n"
	    "endmodule\n";
	auto dm = verilog::verilog_design_vfs::extract_fsm_mermaid(dyn_fsm_sv, "src/dyn_fsm.sv");
	assert(dm.has_value());
	assert(dm->find("WARNING (partial extraction)") != std::string::npos);
	assert(dm->find("compute_next") != std::string::npos);

	// Nested case assigning state inside a state branch must flag partial extraction
	const std::string nested_case_sv =
	    "module nested_fsm(input logic clk, input logic [1:0] op);\n"
	    "  typedef enum logic [1:0] { ST_A = 2'd0, ST_B = 2'd1, ST_C = 2'd2 } st_t;\n"
	    "  st_t state, next_state;\n"
	    "  always_comb begin\n"
	    "    case (state)\n"
	    "      ST_A: begin\n"
	    "        case (op)\n"
	    "          2'd0: next_state = ST_B;\n"
	    "          default: next_state = ST_C;\n"
	    "        endcase\n"
	    "      end\n"
	    "      ST_B: next_state = ST_A;\n"
	    "      default: next_state = ST_A;\n"
	    "    endcase\n"
	    "  end\n"
	    "endmodule\n";
	auto nm = verilog::verilog_design_vfs::extract_fsm_mermaid(nested_case_sv, "src/nested_fsm.sv");
	assert(nm.has_value());
	assert(nm->find("WARNING (partial extraction)") != std::string::npos);
	assert(nm->find("nested case") != std::string::npos);

	// Unattributed post-endcase state override without a state == <STATE> guard must flag partial extraction
	const std::string post_override_sv =
	    "module post_fsm(input logic clk, input logic abort);\n"
	    "  typedef enum logic [1:0] { ST_A = 2'd0, ST_B = 2'd1 } st_t;\n"
	    "  st_t state, next_state;\n"
	    "  always_comb begin\n"
	    "    case (state)\n"
	    "      ST_A: next_state = ST_B;\n"
	    "      ST_B: next_state = ST_A;\n"
	    "    endcase\n"
	    "    if (abort) next_state = ST_A;\n"
	    "  end\n"
	    "endmodule\n";
	auto pm = verilog::verilog_design_vfs::extract_fsm_mermaid(post_override_sv, "src/post_fsm.sv");
	assert(pm.has_value());
	assert(pm->find("WARNING (partial extraction)") != std::string::npos);

	// Combinational enum helper variables (e.g. skip-chain after_exec/after_decode) must expand cleanly
	const std::string helper_chain_sv =
	    "module skip_fsm(input logic clk, input logic rst, input logic need_exec, input logic need_store, input logic exec_done);\n"
	    "  typedef enum logic [2:0] { ST_RESET = 3'd0, ST_DECODE = 3'd1, ST_EXEC = 3'd2, ST_STORE = 3'd3, ST_RETIRE = 3'd4 } st_t;\n"
	    "  st_t state, next_state, after_exec, after_decode;\n"
	    "  always_comb begin\n"
	    "    if (need_store) after_exec = ST_STORE;\n"
	    "    else            after_exec = ST_RETIRE;\n"
	    "    if (need_exec)  after_decode = ST_EXEC;\n"
	    "    else            after_decode = after_exec;\n"
	    "    next_state = ST_DECODE;\n"
	    "    unique case (state)\n"
	    "      ST_RESET:  next_state = ST_DECODE;\n"
	    "      ST_DECODE: next_state = after_decode;\n"
	    "      ST_EXEC:   next_state = exec_done ? after_exec : ST_EXEC;\n"
	    "      ST_STORE:  next_state = ST_RETIRE;\n"
	    "      ST_RETIRE: next_state = ST_DECODE;\n"
	    "      default:   next_state = ST_RESET;\n"
	    "    endcase\n"
	    "  end\n"
	    "  always_ff @(posedge clk) begin\n"
	    "    if (rst) state <= ST_RESET;\n"
	    "    else state <= next_state;\n"
	    "  end\n"
	    "endmodule\n";
	auto hm = verilog::verilog_design_vfs::extract_fsm_mermaid(helper_chain_sv, "src/skip_fsm.sv");
	assert(hm.has_value());
	assert(hm->find("ST_DECODE --> ST_EXEC : need_exec") != std::string::npos);
	assert(hm->find("ST_DECODE --> ST_STORE : need_store") != std::string::npos);
	assert(hm->find("ST_DECODE --> ST_RETIRE : else") != std::string::npos);
	assert(hm->find("ST_DECODE --> ST_DECODE") == std::string::npos);
	assert(hm->find("ST_EXEC --> ST_STORE : exec_done && need_store") != std::string::npos);
	assert(hm->find("ST_EXEC --> ST_RETIRE : exec_done / else") != std::string::npos);
	assert(hm->find("ST_EXEC --> ST_EXEC : !exec_done") != std::string::npos);
	assert(hm->find("WARNING (partial extraction)") == std::string::npos);
}

static void test_extract_fsm_mermaid_real_sequencer()
{
	fs::path seq_path = "examples/vibe8086/src/sequencer_mod.sv";
	std::error_code ec;
	if (!fs::is_regular_file(seq_path, ec)) {
		return;
	}
	std::ifstream ifs(seq_path);
	std::ostringstream ss;
	ss << ifs.rdbuf();

	auto m = verilog::verilog_design_vfs::extract_fsm_mermaid(ss.str(), "src/sequencer_mod.sv");
	assert(m.has_value());
	assert(m->find("[*] --> ST_RESET : rst") != std::string::npos);
	assert(m->find("ST_RESET --> ST_FETCH") != std::string::npos);
	assert(m->find("ST_FETCH --> ST_DECODE : inst_ready") != std::string::npos);
	assert(m->find("ST_DECODE --> ST_HALT : is_halt") != std::string::npos);
	assert(m->find("ST_LOAD16_2 --> ST_LOAD32_3 : need_load32") != std::string::npos);
	assert(m->find("ST_LOAD16_2 --> ST_LOAD_CAP : !need_load32") != std::string::npos);
	assert(m->find("ST_RETIRE --> ST_EXEC : xchg_more") != std::string::npos);
	assert(m->find("WARNING (partial extraction)") == std::string::npos);

	// Also verify div_mod.sv: nested parenthesized ternary + post-endcase next_state override
	fs::path div_path = "examples/vibe8086/src/div_mod.sv";
	if (fs::is_regular_file(div_path, ec)) {
		std::ifstream difs(div_path);
		std::ostringstream dss;
		dss << difs.rdbuf();
		auto dm = verilog::verilog_design_vfs::extract_fsm_mermaid(dss.str(), "src/div_mod.sv");
		assert(dm.has_value());
		assert(dm->find("ST_RUN --> ST_CHK_SGN") != std::string::npos);
		assert(dm->find("ST_RUN --> ST_DONE") != std::string::npos);
		assert(dm->find("ST_RUN --> ST_PACK") != std::string::npos);
		assert(dm->find("ST_CHECK --> ST_RUN") != std::string::npos);
		assert(dm->find("ST_CHECK --> ST_DONE") != std::string::npos);
		assert(dm->find("WARNING (partial extraction)") == std::string::npos);
	}
}

static void test_stale_sidecar_warning_and_age()
{
	verilog::verilog_design_vfs::register_vfs_subtree();
	turbostar::system_vfs_provider provider;

	// Create a temporary project directory with a real RTL file and chdir into it for the test
	fs::path orig_cwd = fs::current_path();
	fs::path tmp_proj = fs::temp_directory_path() / "turbostar_design_vfs_stale_test";
	std::error_code ec;
	fs::remove_all(tmp_proj, ec);
	fs::create_directories(tmp_proj / "src", ec);
	fs::path rtl_file = tmp_proj / "src" / "demo_mod.sv";
	{
		std::ofstream ofs(rtl_file);
		ofs << "module demo_mod(input logic clk, input logic rst, output logic y);\n"
		    << "  typedef enum logic [1:0] { ST_IDLE = 2'd0, ST_RUN = 2'd1 } st_t;\n"
		    << "  st_t state, next_state;\n"
		    << "  always_comb begin\n"
		    << "    case (state)\n"
		    << "      ST_IDLE: next_state = ST_RUN;\n"
		    << "      default: next_state = ST_IDLE;\n"
		    << "    endcase\n"
		    << "  end\n"
		    << "  always_ff @(posedge clk) if (rst) state <= ST_IDLE; else state <= next_state;\n"
		    << "  assign y = (state == ST_RUN);\n"
		    << "endmodule\n";
	}

	fs::current_path(tmp_proj);
	std::string uri = verilog::verilog_design_vfs::write_sidecar(
	    tmp_proj.string(), rtl_file.string(), "formal.md", "## Demo Formal\n");
	fs::path disk_p = verilog::verilog_design_vfs::sidecar_disk_path(
	    tmp_proj.string(), rtl_file.string(), "formal.md");

	// Fresh: RTL mtime <= sidecar mtime (sidecar is 5s after src/demo_mod.sv)
	auto sidecar_t = fs::last_write_time(disk_p);
	fs::last_write_time(rtl_file, sidecar_t - std::chrono::seconds(5));
	auto fresh_h = provider.read_file(uri);
	assert(fresh_h.has_value());
	assert(fresh_h->get()->view().find("5s after `src/demo_mod.sv`") != std::string_view::npos);
	assert(fresh_h->get()->view().find("STALE") == std::string_view::npos);

	// Stale: touch RTL file 7s newer than sidecar (sidecar is 7s before src/demo_mod.sv)
	fs::last_write_time(rtl_file, sidecar_t + std::chrono::seconds(7));
	auto stale_h = provider.read_file(uri);
	assert(stale_h.has_value());
	assert(stale_h->get()->view().find("STALE REPORT") != std::string_view::npos);
	assert(stale_h->get()->view().find("7s before `src/demo_mod.sv`") != std::string_view::npos);

	auto listing = provider.list_directory("system://verilog/design/src/");
	bool found_stale_tag = false;
	bool found_mermaid_template = false;
	for (const auto &e : listing) {
		if (e.uri == uri && e.details.find("[STALE — generated 7s before src/demo_mod.sv]") != std::string::npos) {
			found_stale_tag = true;
		}
		if (e.uri == "system://verilog/design/src/demo_mod.mermaid.template") {
			found_mermaid_template = true;
		}
	}
	assert(found_stale_tag);
	assert(found_mermaid_template);

	// Verify .mermaid.template is readable as a starter template and bare .mermaid is no longer served in VFS
	auto tmpl_h = provider.read_file("system://verilog/design/src/demo_mod.mermaid.template");
	assert(tmpl_h.has_value());
	assert(tmpl_h->get()->view().find("FSM TEMPLATE") != std::string_view::npos);
	assert(tmpl_h->get()->view().find("stateDiagram-v2") != std::string_view::npos);
	assert(!provider.exists("system://verilog/design/src/demo_mod.mermaid"));

	fs::current_path(orig_cwd);
	fs::remove_all(tmp_proj, ec);
}

static void test_system_verilog_agents_md()
{
	turbostar::system_vfs_provider provider;
	auto handle = provider.read_file("system://verilog/AGENTS.md");
	assert(handle.has_value());
	std::string_view content = handle->get()->view();
	assert(content.find("Development Guidelines") != std::string_view::npos);
	assert(content.find("@@PROJECT_NAME@@") == std::string_view::npos);
	assert(content.find("verilog_compile") != std::string_view::npos);

	auto bram = provider.read_file("system://verilog/bram_template.sv");
	assert(bram.has_value());
	assert(bram->get()->view().find("module inferred_bram") != std::string_view::npos);

	auto fseq = provider.read_file("system://verilog/formal_template_props.sv");
	assert(fseq.has_value());
	assert(fseq->get()->view().find("f_past_valid") != std::string_view::npos);

	auto fcomb = provider.read_file("system://verilog/formal_comb_template_props.sv");
	assert(fcomb.has_value());
	assert(fcomb->get()->view().find("formal: depth=1") != std::string_view::npos);
}

static void test_design_vfs_honors_override_project_dir()
{
	verilog::verilog_design_vfs::register_vfs_subtree();

	fs::path tmp_proj = fs::temp_directory_path() / "turbostar_test_design_vfs_override_proj";
	std::error_code ec;
	fs::remove_all(tmp_proj, ec);
	fs::create_directories(tmp_proj / "src", ec);

	const fs::path sv_path = tmp_proj / "src" / "override_fsm.sv";
	{
		std::ofstream ofs(sv_path, std::ios::binary | std::ios::trunc);
		ofs << "module override_fsm(input logic clk, input logic rst, input logic go, output logic busy);\n"
		    << "  typedef enum logic [0:0] { S_IDLE = 1'b0, S_RUN = 1'b1 } state_t;\n"
		    << "  state_t state, next_state;\n"
		    << "  always_ff @(posedge clk) state <= rst ? S_IDLE : next_state;\n"
		    << "  always_comb begin\n"
		    << "    next_state = state;\n"
		    << "    case (state)\n"
		    << "      S_IDLE: if (go) next_state = S_RUN;\n"
		    << "      S_RUN: next_state = S_IDLE;\n"
		    << "    endcase\n"
		    << "  end\n"
		    << "  assign busy = (state == S_RUN);\n"
		    << "endmodule\n";
	}

	std::string prev_override = fs_utils::get_project_dir();
	fs_utils::set_override_project_dir(tmp_proj.string());

	turbostar::system_vfs_provider provider;
	auto handle = provider.read_file("system://verilog/design/src/override_fsm.mermaid.template");
	fs_utils::set_override_project_dir(prev_override);
	fs::remove_all(tmp_proj, ec);

	assert(handle.has_value());
	assert(handle->get()->view().find("S_IDLE") != std::string_view::npos);
}

int main()
{
	test_watchdog::setup_watchdog();

	test_uri_and_sidecar_roundtrip();
	test_extract_fsm_mermaid_synthetic_and_non_fsm();
	test_extract_fsm_mermaid_real_sequencer();
	test_stale_sidecar_warning_and_age();
	test_system_verilog_agents_md();
	test_design_vfs_honors_override_project_dir();

	std::cout << "test_verilog_design_vfs passed!" << std::endl;
	return 0;
}
