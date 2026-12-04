// Tested source file: src/plugins/verilog/verilog_module_scanner.cpp, src/plugins/verilog/fpga_project_settings.cpp, src/plugins/verilog/verilog_project_settings_validator.cpp, src/plugins/verilog/verilog_compile_validator.cpp, src/plugins/verilog/verilog_compile_tool.cpp

#include "agentlib/file_security_manager.h"
#include "agentlib/tool_context.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_compile_validator.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_project_settings_validator.h"
#include "test_watchdog.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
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
	const fs::path evil_symlink = project_root / "data" / "evil_link.hex";
	const fs::path rom_sv = project_root / "src" / "rom.sv";
	const fs::path work_dir = project_root / "work";

	write_text_file(outside_secret, "DEADBEEF\n");
	write_text_file(sibling_secret, "CAFEBABE\n");
	write_text_file(good_init, "01234567\n");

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
		"  initial begin\n"
		"    $readmemh(\"data/init.hex\", m0);\n"
		"    $readmemh(\"secret_outside.hex\", m1);\n"
		"    $readmemh(\"sibling_repo/secret.hex\", m2);\n"
		"    $readmemh(\"data/evil_link.hex\", m3);\n"
		"  end\n"
		"endmodule\n");

	std::vector<std::string> sources{rom_sv.string()};
	auto staged = verilog::verilog_module_scanner::stage_readmem_files(sources, work_dir, project_root);

	// Legitimate in-project file must be staged
	assert(fs::exists(work_dir / "data" / "init.hex"));

	// Files outside project_root MUST NOT be staged via ancestor walk or symlink escape
	assert(!fs::exists(work_dir / "secret_outside.hex"));
	assert(!fs::exists(work_dir / "sibling_repo" / "secret.hex"));
	assert(!fs::exists(work_dir / "data" / "evil_link.hex"));
	assert(staged.size() == 1 && staged[0] == "data/init.hex");
}

void test_fpga_settings_and_compile_reject_injection(const fs::path &sandbox_base)
{
	const fs::path proj_dir = sandbox_base / "fpga_proj";
	std::error_code ec;
	fs::create_directories(proj_dir, ec);

	agentlib::file_security_manager sec;
	sec.set_working_directory(proj_dir.string());
	sec.add_allowed_root(proj_dir, agentlib::access_type::write);

	agentlib::tool_context ctx{.fs_security = sec};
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

	fs::remove_all(tmp_dir, ec);
	std::cout << "All test_verilog_security tests passed!\n";
	return 0;
}
