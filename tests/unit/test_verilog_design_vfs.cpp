// Tested source file: src/plugins/verilog/verilog_design_vfs.cpp
#include "plugins/verilog/verilog_design_vfs.h"

#include <cassert>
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
	assert(ha.has_value() && (*ha)->view() == "# ALU Formal PASS\n");
	assert(hb.has_value() && (*hb)->view() == "# Decode Mutation 95%\n");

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
}

int main()
{
	test_watchdog::setup_watchdog();

	test_uri_and_sidecar_roundtrip();
	test_extract_fsm_mermaid_synthetic_and_non_fsm();
	test_extract_fsm_mermaid_real_sequencer();

	std::cout << "test_verilog_design_vfs passed!" << std::endl;
	return 0;
}
