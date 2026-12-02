#pragma once

#include <filesystem>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

namespace agentlib
{

enum class mcp_setup_scope {
	user,
	project,
};

struct mcp_server_spec {
	std::string server_name;            // Key under mcpServers/servers, e.g. "turbostar-verilog" or "turbostar"
	std::string command;                // Absolute path to executable
	std::vector<std::string> args;      // Fixed arguments, e.g. {"mcp"} or {"--mcp"}
	std::string display_name;           // Human-readable label for interactive wizard
};

struct mcp_client_target {
	std::string id;                     // CLI identifier, e.g. "claude-code", "gemini-cli", "cursor", "vscode"
	std::string display_name;           // Display name, e.g. "Claude Code"
	std::filesystem::path config_path;  // Target JSON file path for the selected scope
	std::string root_key;               // "mcpServers" (most clients) or "servers" (VS Code)
	bool include_stdio_type{false};     // VS Code requires "type": "stdio"
	bool supports_project_scope{false}; // Whether --scope project is supported for this client
	bool detected{false};               // True if client config dir/file or CLI binary appears installed
	bool already_configured{false};     // True if server_name is already present in config_path
};

struct mcp_setup_options {
	std::vector<std::string> clients;   // Empty -> interactive wizard (when TTY) or error
	mcp_setup_scope scope{mcp_setup_scope::user};
	std::filesystem::path project_root; // Used when scope == project
	bool dry_run{false};
	bool uninstall{false};
};

struct mcp_setup_result {
	std::string client_id;
	std::string display_name;
	std::filesystem::path config_path;
	bool ok{false};
	bool changed{false};
	std::string message;
};

/**
 * @brief Shared MCP client registration helper for `turbostar-verilog setup` and `turbomcp setup`.
 *
 * Detects installed MCP host clients (Claude Code, Claude Desktop, Gemini CLI, Antigravity,
 * Cursor, VS Code), merges or removes a single server entry into each client's JSON config
 * atomically without disturbing other entries, and supports both interactive TTY selection
 * and non-interactive scriptable flags.
 */
class mcp_client_setup
{
      public:
	// Resolve the invoking executable's absolute path without dereferencing a symlink basename
	// (so `turbomcp` symlinked to `turbostar` keeps its `turbomcp` path when resolvable).
	static std::string resolve_self_command(std::string_view untrusted_argv0);

	// Discover all supported MCP clients and inspect detection / configuration status for `spec`.
	static std::vector<mcp_client_target> discover_clients(
		const mcp_server_spec &spec,
		mcp_setup_scope scope,
		const std::filesystem::path &project_root
	);

	// Apply install or uninstall for a single client target (pure JSON merge + atomic write).
	static mcp_setup_result apply_target(
		const mcp_client_target &target,
		const mcp_server_spec &spec,
		bool uninstall,
		bool dry_run
	);

	// Run the full interactive or flag-driven setup workflow, writing status to `out`/`err`.
	// Returns 0 on success, non-zero on error or invalid client selection.
	static int run_cli(
		const mcp_server_spec &spec,
		const mcp_setup_options &opts,
		std::istream &in,
		std::ostream &out,
		std::ostream &err,
		bool is_tty
	);
};

} // namespace agentlib
