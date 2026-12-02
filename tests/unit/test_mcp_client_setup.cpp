// Tested source file: src/mcp/mcp_client_setup.cpp

#include "mcp/mcp_client_setup.h"
#include "test_watchdog.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace
{

nlohmann::json read_json_file(const fs::path &p)
{
	std::ifstream ifs(p);
	assert(ifs.is_open());
	return nlohmann::json::parse(ifs);
}

void write_raw_file(const fs::path &p, std::string_view content)
{
	std::error_code ec;
	fs::create_directories(p.parent_path(), ec);
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	assert(ofs.is_open());
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	assert(ofs.good());
}

void test_install_merge_idempotent_and_uninstall()
{
	test_watchdog::scoped_test_home home_guard("mcp_setup_user");
	const fs::path home(std::getenv("HOME"));

	// Pre-populate Claude Code config with an unrelated server and top-level setting
	const fs::path claude_cfg = home / ".claude.json";
	write_raw_file(claude_cfg, R"({
  "theme": "dark",
  "mcpServers": {
    "other-server": {
      "command": "/usr/bin/other",
      "args": ["--flag"]
    }
  }
}
)");

	agentlib::mcp_server_spec spec;
	spec.server_name = "turbostar-verilog";
	spec.display_name = "turbostar-verilog";
	spec.command = "/opt/bin/turbostar-verilog";
	spec.args = {"mcp"};

	// 1. Dry-run should not modify file
	{
		agentlib::mcp_setup_options opts;
		opts.clients = {"claude-code"};
		opts.dry_run = true;
		std::istringstream in;
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
		assert(rc == 0);
		assert(out.str().find("[dry-run]") != std::string::npos);
		auto j = read_json_file(claude_cfg);
		assert(!j["mcpServers"].contains("turbostar-verilog"));
	}

	// 2. Real install should merge cleanly and preserve other-server + theme + create .bak
	{
		agentlib::mcp_setup_options opts;
		opts.clients = {"claude-code"};
		std::istringstream in;
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
		assert(rc == 0);
		auto j = read_json_file(claude_cfg);
		assert(j["theme"] == "dark");
		assert(j["mcpServers"].contains("other-server"));
		assert(j["mcpServers"].contains("turbostar-verilog"));
		assert(j["mcpServers"]["turbostar-verilog"]["command"] == "/opt/bin/turbostar-verilog");
		assert(j["mcpServers"]["turbostar-verilog"]["args"] == nlohmann::json::array({"mcp"}));
		assert(fs::exists(claude_cfg.string() + ".bak"));
	}

	// 3. Re-running should be idempotent ("Already up to date")
	{
		agentlib::mcp_setup_options opts;
		opts.clients = {"claude-code"};
		std::istringstream in;
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
		assert(rc == 0);
		assert(out.str().find("Already up to date") != std::string::npos);
	}

	// 4. Uninstall should remove only turbostar-verilog and preserve other-server
	{
		agentlib::mcp_setup_options opts;
		opts.clients = {"claude-code"};
		opts.uninstall = true;
		std::istringstream in;
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
		assert(rc == 0);
		auto j = read_json_file(claude_cfg);
		assert(j["theme"] == "dark");
		assert(j["mcpServers"].contains("other-server"));
		assert(!j["mcpServers"].contains("turbostar-verilog"));
	}
}

void test_vscode_schema_and_project_scope()
{
	test_watchdog::scoped_test_home home_guard("mcp_setup_proj");
	const fs::path proj_dir = fs::path(std::getenv("HOME")) / "my_rtl_repo";
	std::error_code ec;
	fs::create_directories(proj_dir, ec);

	agentlib::mcp_server_spec spec;
	spec.server_name = "turbostar";
	spec.display_name = "turbomcp";
	spec.command = "/usr/local/bin/turbomcp";
	spec.args = {};

	agentlib::mcp_setup_options opts;
	opts.clients = {"vscode", "cursor"};
	opts.scope = agentlib::mcp_setup_scope::project;
	opts.project_root = proj_dir;

	std::istringstream in;
	std::ostringstream out, err;
	int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
	assert(rc == 0);

	// VS Code uses "servers" root key + "type": "stdio"
	auto vscode_j = read_json_file(proj_dir / ".vscode" / "mcp.json");
	assert(vscode_j.contains("servers"));
	assert(vscode_j["servers"]["turbostar"]["type"] == "stdio");
	assert(vscode_j["servers"]["turbostar"]["command"] == "/usr/local/bin/turbomcp");

	// Cursor uses "mcpServers" root key without "type"
	auto cursor_j = read_json_file(proj_dir / ".cursor" / "mcp.json");
	assert(cursor_j.contains("mcpServers"));
	assert(!cursor_j["mcpServers"]["turbostar"].contains("type"));
	assert(cursor_j["mcpServers"]["turbostar"]["command"] == "/usr/local/bin/turbomcp");
}

void test_refuses_malformed_json_and_interactive_selection()
{
	test_watchdog::scoped_test_home home_guard("mcp_setup_badjson");
	const fs::path home(std::getenv("HOME"));

	const fs::path gemini_cfg = home / ".gemini" / "settings.json";
	write_raw_file(gemini_cfg, "{ broken json !!!");

	agentlib::mcp_server_spec spec;
	spec.server_name = "turbostar-verilog";
	spec.display_name = "turbostar-verilog";
	spec.command = "/usr/local/bin/turbostar-verilog";
	spec.args = {"mcp"};

	// Malformed JSON must fail cleanly without overwriting
	{
		agentlib::mcp_setup_options opts;
		opts.clients = {"gemini-cli"};
		std::istringstream in;
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, false);
		assert(rc != 0);
		assert(err.str().find("refusing to overwrite") != std::string::npos);
	}

	// Interactive TTY selection picking option 1 (Claude Code)
	{
		agentlib::mcp_setup_options opts;
		std::istringstream in("1\n");
		std::ostringstream out, err;
		int rc = agentlib::mcp_client_setup::run_cli(spec, opts, in, out, err, true);
		assert(rc == 0);
		auto j = read_json_file(home / ".claude.json");
		assert(j["mcpServers"]["turbostar-verilog"]["command"] == "/usr/local/bin/turbostar-verilog");
	}
}

} // namespace

int main()
{
	test_watchdog::setup_watchdog();

	test_install_merge_idempotent_and_uninstall();
	test_vscode_schema_and_project_scope();
	test_refuses_malformed_json_and_interactive_selection();

	std::cout << "All test_mcp_client_setup tests passed!\n";
	return 0;
}
