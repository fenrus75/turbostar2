#include "mcp/mcp_client_setup.h"
#include "fs_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace agentlib
{

namespace fs = std::filesystem;

namespace
{

fs::path get_safe_home_dir()
{
	const char *untrusted_home = std::getenv("HOME");
	if (untrusted_home != nullptr && untrusted_home[0] != '\0') {
		return fs::path(untrusted_home);
	}
	return fs::current_path();
}

std::string to_lower_copy(std::string_view sv)
{
	std::string out(sv);
	std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

std::string trim_copy(std::string_view sv)
{
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
		sv.remove_suffix(1);
	}
	return std::string(sv);
}

bool check_already_configured(const fs::path &config_path, std::string_view root_key, std::string_view server_name)
{
	std::error_code ec;
	if (!fs::exists(config_path, ec) || !fs::is_regular_file(config_path, ec)) {
		return false;
	}
	std::ifstream ifs(config_path);
	if (!ifs.is_open()) {
		return false;
	}
	try {
		nlohmann::json root = nlohmann::json::parse(ifs);
		if (!root.is_object()) {
			return false;
		}
		std::string rk(root_key);
		std::string sn(server_name);
		return root.contains(rk) && root[rk].is_object() && root[rk].contains(sn);
	} catch (...) {
		return false;
	}
}

bool atomic_write_json(const fs::path &target_path, const nlohmann::json &doc, std::string &out_error)
{
	std::error_code ec;
	if (target_path.has_parent_path()) {
		fs::create_directories(target_path.parent_path(), ec);
		if (ec) {
			out_error = std::format("Failed to create directory '{}': {}", target_path.parent_path().string(), ec.message());
			return false;
		}
	}

	// Preserve a one-time .bak backup before first modification of an existing file
	if (fs::exists(target_path, ec) && fs::is_regular_file(target_path, ec)) {
		fs::path bak_path = target_path;
		bak_path += ".bak";
		if (!fs::exists(bak_path, ec)) {
			fs::copy_file(target_path, bak_path, fs::copy_options::none, ec);
			ec.clear();
		}
	}

	fs::path tmp_path = target_path;
	tmp_path += std::format(".tmp.{}", static_cast<long>(::getpid()));

	{
		std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open()) {
			out_error = std::format("Failed to open temporary file '{}' for writing", tmp_path.string());
			return false;
		}
		std::string serialized = doc.dump(2) + "\n";
		ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
		ofs.flush();
		if (!ofs.good()) {
			out_error = std::format("Failed writing temporary file '{}'", tmp_path.string());
			ofs.close();
			fs::remove(tmp_path, ec);
			return false;
		}
	}

	// Restrict config file permissions to user read/write
	::chmod(tmp_path.c_str(), 0600);

	fs::rename(tmp_path, target_path, ec);
	if (ec) {
		out_error = std::format("Failed to move '{}' to '{}': {}", tmp_path.string(), target_path.string(), ec.message());
		fs::remove(tmp_path, ec);
		return false;
	}
	return true;
}

} // namespace

std::string mcp_client_setup::resolve_self_command(std::string_view untrusted_argv0)
{
	std::error_code ec;
	if (!untrusted_argv0.empty()) {
		fs::path p(untrusted_argv0);
		if (p.is_absolute() && fs::exists(p, ec)) {
			return p.lexically_normal().string();
		}
		if (p.has_parent_path()) {
			fs::path abs = fs::absolute(p, ec);
			if (!ec && fs::exists(abs, ec)) {
				return abs.lexically_normal().string();
			}
		} else {
			std::string found = fs_utils::find_executable(untrusted_argv0);
			if (!found.empty()) {
				return found;
			}
		}
	}

	// Fallback to /proc/self/exe on Linux
	char buf[4096];
	ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (len > 0) {
		buf[len] = '\0';
		return std::string(buf, static_cast<size_t>(len));
	}
	return std::string(untrusted_argv0);
}

std::vector<mcp_client_target> mcp_client_setup::discover_clients(
	const mcp_server_spec &spec,
	mcp_setup_scope scope,
	const fs::path &project_root
)
{
	const fs::path home = get_safe_home_dir();
	const fs::path proj = project_root.empty() ? fs::current_path() : project_root;
	std::error_code ec;

	auto dir_or_file_exists = [&](const fs::path &p) -> bool {
		return fs::exists(p, ec);
	};

	std::vector<mcp_client_target> targets;

	// 1. Claude Code
	{
		mcp_client_target t;
		t.id = "claude-code";
		t.display_name = "Claude Code";
		t.root_key = "mcpServers";
		t.supports_project_scope = true;
		t.config_path = (scope == mcp_setup_scope::project) ? (proj / ".mcp.json") : (home / ".claude.json");
		t.detected = dir_or_file_exists(home / ".claude.json") ||
		             dir_or_file_exists(home / ".claude") ||
		             !fs_utils::find_executable("claude").empty();
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	// 2. Claude Desktop
	{
		mcp_client_target t;
		t.id = "claude-desktop";
		t.display_name = "Claude Desktop";
		t.root_key = "mcpServers";
		t.supports_project_scope = false;
		t.config_path = home / ".config" / "Claude" / "claude_desktop_config.json";
		t.detected = dir_or_file_exists(home / ".config" / "Claude");
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	// 3. Gemini CLI
	{
		mcp_client_target t;
		t.id = "gemini-cli";
		t.display_name = "Gemini CLI";
		t.root_key = "mcpServers";
		t.supports_project_scope = true;
		t.config_path = (scope == mcp_setup_scope::project)
			? (proj / ".gemini" / "settings.json")
			: (home / ".gemini" / "settings.json");
		t.detected = dir_or_file_exists(home / ".gemini" / "settings.json") ||
		             !fs_utils::find_executable("gemini").empty();
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	// 4. Antigravity
	{
		mcp_client_target t;
		t.id = "antigravity";
		t.display_name = "Antigravity";
		t.root_key = "mcpServers";
		t.supports_project_scope = false;
		fs::path agy_primary = home / ".gemini" / "antigravity" / "mcp_config.json";
		fs::path agy_legacy = home / ".gemini" / "config" / "mcp_config.json";
		if (dir_or_file_exists(agy_primary) || dir_or_file_exists(home / ".gemini" / "antigravity")) {
			t.config_path = agy_primary;
			t.detected = true;
		} else if (dir_or_file_exists(agy_legacy) || dir_or_file_exists(home / ".gemini" / "config")) {
			t.config_path = agy_legacy;
			t.detected = true;
		} else {
			t.config_path = agy_primary;
			t.detected = !fs_utils::find_executable("agy").empty();
		}
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	// 5. Cursor
	{
		mcp_client_target t;
		t.id = "cursor";
		t.display_name = "Cursor";
		t.root_key = "mcpServers";
		t.supports_project_scope = true;
		t.config_path = (scope == mcp_setup_scope::project)
			? (proj / ".cursor" / "mcp.json")
			: (home / ".cursor" / "mcp.json");
		t.detected = dir_or_file_exists(home / ".cursor") ||
		             !fs_utils::find_executable("cursor").empty();
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	// 6. VS Code / GitHub Copilot
	{
		mcp_client_target t;
		t.id = "vscode";
		t.display_name = "VS Code";
		t.root_key = "servers";
		t.include_stdio_type = true;
		t.supports_project_scope = true;
		t.config_path = (scope == mcp_setup_scope::project)
			? (proj / ".vscode" / "mcp.json")
			: (home / ".config" / "Code" / "User" / "mcp.json");
		t.detected = dir_or_file_exists(home / ".config" / "Code") ||
		             !fs_utils::find_executable("code").empty();
		t.already_configured = check_already_configured(t.config_path, t.root_key, spec.server_name);
		targets.push_back(std::move(t));
	}

	return targets;
}

mcp_setup_result mcp_client_setup::apply_target(
	const mcp_client_target &target,
	const mcp_server_spec &spec,
	bool uninstall,
	bool dry_run
)
{
	mcp_setup_result res;
	res.client_id = target.id;
	res.display_name = target.display_name;
	res.config_path = target.config_path;

	std::error_code ec;
	nlohmann::json root = nlohmann::json::object();

	const bool file_exists = fs::exists(target.config_path, ec);
	if (file_exists) {
		if (!fs::is_regular_file(target.config_path, ec)) {
			res.ok = false;
			res.message = std::format("Refusing to modify non-regular file '{}'", target.config_path.string());
			return res;
		}
		std::ifstream ifs(target.config_path);
		if (!ifs.is_open()) {
			res.ok = false;
			res.message = std::format("Failed to open '{}'", target.config_path.string());
			return res;
		}
		std::stringstream buf;
		buf << ifs.rdbuf();
		std::string content = buf.str();
		if (!trim_copy(content).empty()) {
			try {
				root = nlohmann::json::parse(content);
			} catch (const std::exception &e) {
				res.ok = false;
				res.message = std::format("Existing JSON in '{}' is invalid ({}); refusing to overwrite",
				                          target.config_path.string(), e.what());
				return res;
			}
			if (!root.is_object()) {
				res.ok = false;
				res.message = std::format("Existing JSON in '{}' is not an object; refusing to overwrite",
				                          target.config_path.string());
				return res;
			}
		}
	}

	if (uninstall) {
		if (!file_exists || !root.contains(target.root_key) || !root[target.root_key].is_object() ||
		    !root[target.root_key].contains(spec.server_name)) {
			res.ok = true;
			res.changed = false;
			res.message = std::format("Not configured in '{}'", target.config_path.string());
			return res;
		}
		root[target.root_key].erase(spec.server_name);
		res.changed = true;
		if (dry_run) {
			res.ok = true;
			res.message = std::format("[dry-run] Would remove '{}' from '{}'", spec.server_name, target.config_path.string());
			return res;
		}
		std::string write_err;
		if (!atomic_write_json(target.config_path, root, write_err)) {
			res.ok = false;
			res.message = write_err;
			return res;
		}
		res.ok = true;
		res.message = std::format("Removed '{}' from '{}'", spec.server_name, target.config_path.string());
		return res;
	}

	// Build desired server entry
	nlohmann::json entry = nlohmann::json::object();
	if (target.include_stdio_type) {
		entry["type"] = "stdio";
	}
	entry["command"] = spec.command;
	entry["args"] = spec.args;

	if (!root.contains(target.root_key)) {
		root[target.root_key] = nlohmann::json::object();
	} else if (!root[target.root_key].is_object()) {
		res.ok = false;
		res.message = std::format("Key '{}' in '{}' is not a JSON object; refusing to overwrite",
		                          target.root_key, target.config_path.string());
		return res;
	}

	const bool same = root[target.root_key].contains(spec.server_name) &&
	                  root[target.root_key][spec.server_name] == entry;
	if (same) {
		res.ok = true;
		res.changed = false;
		res.message = std::format("Already up to date in '{}'", target.config_path.string());
		return res;
	}

	root[target.root_key][spec.server_name] = entry;
	res.changed = true;

	if (dry_run) {
		res.ok = true;
		res.message = std::format("[dry-run] Would write '{}' to '{}':\n{}",
		                          spec.server_name, target.config_path.string(), entry.dump(2));
		return res;
	}

	std::string write_err;
	if (!atomic_write_json(target.config_path, root, write_err)) {
		res.ok = false;
		res.message = write_err;
		return res;
	}

	res.ok = true;
	res.message = std::format("Configured '{}' in '{}'", spec.server_name, target.config_path.string());
	return res;
}

int mcp_client_setup::run_cli(
	const mcp_server_spec &spec,
	const mcp_setup_options &opts,
	std::istream &in,
	std::ostream &out,
	std::ostream &err,
	bool is_tty
)
{
	auto all_targets = discover_clients(spec, opts.scope, opts.project_root);

	// Filter out clients that don't support project scope when --scope project is selected
	std::vector<mcp_client_target> eligible;
	for (const auto &t : all_targets) {
		if (opts.scope == mcp_setup_scope::project && !t.supports_project_scope) {
			continue;
		}
		eligible.push_back(t);
	}

	std::vector<size_t> selected_indices;

	if (!opts.clients.empty()) {
		for (const auto &raw_client : opts.clients) {
			std::string cid = to_lower_copy(trim_copy(raw_client));
			if (cid == "all") {
				for (size_t i = 0; i < eligible.size(); ++i) {
					if (eligible[i].detected || opts.scope == mcp_setup_scope::project || opts.uninstall) {
						if (std::ranges::find(selected_indices, i) == selected_indices.end()) {
							selected_indices.push_back(i);
						}
					}
				}
				continue;
			}
			bool matched = false;
			for (size_t i = 0; i < eligible.size(); ++i) {
				if (eligible[i].id == cid) {
					if (std::ranges::find(selected_indices, i) == selected_indices.end()) {
						selected_indices.push_back(i);
					}
					matched = true;
					break;
				}
			}
			if (!matched) {
				std::string valid_list;
				for (size_t i = 0; i < eligible.size(); ++i) {
					if (i > 0) valid_list += ", ";
					valid_list += eligible[i].id;
				}
				err << std::format("Error: unknown or unsupported client '{}'. Valid values for this scope: {}, all\n",
				                   raw_client, valid_list);
				return 1;
			}
		}
		if (selected_indices.empty()) {
			out << "No matching installed MCP clients detected.\n";
			return 0;
		}
	} else {
		if (!is_tty) {
			err << "Error: non-interactive stdin requires --client <id|all> (e.g. --client claude-code).\n";
			return 1;
		}

		out << std::format("{} MCP Setup ({} scope)\n",
		                   spec.display_name.empty() ? spec.server_name : spec.display_name,
		                   opts.scope == mcp_setup_scope::project ? "project" : "user");
		out << std::format("  Server key : {}\n", spec.server_name);
		out << std::format("  Command    : {}\n", spec.command);
		if (!spec.args.empty()) {
			std::string args_str;
			for (size_t i = 0; i < spec.args.size(); ++i) {
				if (i > 0) args_str += " ";
				args_str += spec.args[i];
			}
			out << std::format("  Args       : {}\n", args_str);
		}
		out << "\nMCP Clients:\n";
		for (size_t i = 0; i < eligible.size(); ++i) {
			const auto &t = eligible[i];
			std::string status = t.already_configured
				? "[already configured]"
				: (t.detected ? "[detected]" : "[not detected]");
			out << std::format("  [{}] {:<15} {:<48} {}\n",
			                   i + 1, t.display_name, t.config_path.string(), status);
		}
		out << std::format("\nSelect clients to {} (e.g. 1,3 / all / q): ",
		                   opts.uninstall ? "remove from" : "configure");
		out.flush();

		std::string line;
		if (!std::getline(in, line)) {
			return 0;
		}
		std::string choice = to_lower_copy(trim_copy(line));
		if (choice.empty() || choice == "q" || choice == "quit") {
			out << "Cancelled.\n";
			return 0;
		}
		if (choice == "all") {
			for (size_t i = 0; i < eligible.size(); ++i) {
				if (eligible[i].detected || opts.uninstall) {
					selected_indices.push_back(i);
				}
			}
			if (selected_indices.empty()) {
				for (size_t i = 0; i < eligible.size(); ++i) {
					selected_indices.push_back(i);
				}
			}
		} else {
			std::stringstream ss(choice);
			std::string tok;
			while (std::getline(ss, tok, ',')) {
				std::string cleaned = trim_copy(tok);
				if (cleaned.empty()) continue;
				try {
					size_t idx = std::stoul(cleaned);
					if (idx >= 1 && idx <= eligible.size()) {
						size_t z = idx - 1;
						if (std::ranges::find(selected_indices, z) == selected_indices.end()) {
							selected_indices.push_back(z);
						}
					} else {
						err << std::format("Warning: ignoring out-of-range selection '{}'\n", cleaned);
					}
				} catch (...) {
					err << std::format("Warning: ignoring invalid selection '{}'\n", cleaned);
				}
			}
		}
		if (selected_indices.empty()) {
			out << "No clients selected.\n";
			return 0;
		}
	}

	int exit_code = 0;
	for (size_t idx : selected_indices) {
		auto res = apply_target(eligible[idx], spec, opts.uninstall, opts.dry_run);
		if (res.ok) {
			out << std::format("  [OK]   {}: {}\n", res.display_name, res.message);
		} else {
			err << std::format("  [FAIL] {}: {}\n", res.display_name, res.message);
			exit_code = 1;
		}
	}
	return exit_code;
}

} // namespace agentlib
