// Tested source file: src/plugins/verilog/verilog_module_scanner.cpp

#include "plugins/verilog/verilog_module_scanner.h"
#include "test_watchdog.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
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

} // namespace

int main()
{
	test_watchdog::setup_watchdog();

	const fs::path tmp_dir = fs::temp_directory_path() / "turbostar_test_verilog_security";
	std::error_code ec;
	fs::remove_all(tmp_dir, ec);
	fs::create_directories(tmp_dir, ec);

	test_readmem_sandbox_blocks_ancestor_and_symlink_escape(tmp_dir);

	fs::remove_all(tmp_dir, ec);
	std::cout << "All test_verilog_security tests passed!\n";
	return 0;
}
