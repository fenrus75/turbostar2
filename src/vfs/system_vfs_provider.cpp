/*
 * Companion extension files split out of system_vfs_provider.cpp:
 * - src/vfs/system_vfs_agent_extensions.cpp: Dynamic system:// generators and subtrees that depend
 *   on full agent/LLM/A2A/MCP-client/YAML subsystems (agents.md, mcp.md, skills.md, subagents.md,
 *   and system://subagents/<id>/...). Self-registers via system_vfs_provider::register_extension_registrar()
 *   so standalone static binaries (e.g. turbostar-verilog) do not pull in LLM/A2A/YAML dependencies.
 */
#include "vfs/system_vfs_provider.h"
#include "agentlib/background_task_manager.h"
#include "agentlib/tool_registry.h"
#include "build_error_manager.h"
#include "git_manager.h"
#include "project_manager.h"
#include "project_template_manager.h"
#include "system_docs_embedded.h"
#include "fs_utils.h"
#include "mapped_file.h"
#include "config_manager.h"
#include "utf8.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>

#include <set>
#include <nlohmann/json.hpp>
#include <sstream>

namespace fs = std::filesystem;

namespace turbostar {

static bool contains_case_insensitive(const std::string &haystack, const std::string &needle)
{
	if (needle.empty()) return true;
	auto it = std::search(
		haystack.begin(), haystack.end(),
		needle.begin(), needle.end(),
		[](char ch1, char ch2) { return utf8::to_lower(ch1) == utf8::to_lower(ch2); }
	);
	return it != haystack.end();
}

static std::string get_family_reason_helper(const std::string &fam)
{
	std::string reason = agentlib::tool_registry::get_instance().get_tool_family_reason(fam);
	if (reason.empty()) {
		std::string cached = config_manager::get_instance().get_mcp_server_when_to_activate(fam, false);
		if (cached.empty()) {
			cached = config_manager::get_instance().get_mcp_server_when_to_activate(fam, true);
		}
		if (!cached.empty()) {
			reason = cached;
		} else if (fam == "base") {
			reason = "Always active core system tools.";
		} else {
			reason = std::format("Activate when needing tools from the {} family.", fam);
		}
	}
	return reason;
}

static std::vector<std::string> extract_tool_families(const std::string &family_str)
{
	std::vector<std::string> result;
	std::stringstream ss(family_str);
	std::string item;
	while (std::getline(ss, item, ',')) {
		std::stringstream ss2(item);
		std::string item2;
		while (std::getline(ss2, item2, '|')) {
			while (!item2.empty() && (item2.front() == ' ' || item2.front() == '\t')) item2.erase(item2.begin());
			while (!item2.empty() && (item2.back() == ' ' || item2.back() == '\t')) item2.pop_back();
			if (!item2.empty()) result.push_back(item2);
		}
	}
	return result;
}

static std::string generate_tool_families_index(const std::string &query)
{
	std::stringstream ss;
	ss << "# Tool Families Overview\n\n";
	ss << "> [!TIP]\n";
	ss << "> - Tools in TurboStar are organized into tool families. `base` tools are always active.\n";
	ss << "> - If a tool belongs to an inactive family, you must call `activate_tool_family(family_name=\"<family>\")` before executing it.\n";
	ss << "> - To inspect member tools and activation guidance for a specific family, read `system://tool-families/<family>.md`.\n\n";

	ss << "| Tool Family | Default Status | Activation Reason | Family Documentation |\n";
	ss << "| ----------- | -------------- | ----------------- | -------------------- |\n";

	auto families = agentlib::tool_registry::get_instance().get_all_registered_families();
	std::sort(families.begin(), families.end());

	for (const auto &fam : families) {
		if (fam.starts_with(':')) continue;

		std::string reason = get_family_reason_helper(fam);
		if (!query.empty()) {
			if (!contains_case_insensitive(fam, query) && !contains_case_insensitive(reason, query)) {
				continue;
			}
		}

		std::string status_str = (fam == "base") ? "**Active**" : "*Inactive*";
		std::string link = std::format("[system://tool-families/{}.md](system://tool-families/{}.md)", fam, fam);
		ss << std::format("| `{}` | {} | {} | {} |\n", fam, status_str, reason, link);
	}

	return ss.str();
}

static std::string generate_tool_family_detail(const std::string &fam_name)
{
	std::string clean_name = fam_name;
	if (clean_name.ends_with(".md")) {
		clean_name = clean_name.substr(0, clean_name.length() - 3);
	}

	std::stringstream ss;
	ss << std::format("# Tool Family: `{}`\n\n", clean_name);

	std::string reason = get_family_reason_helper(clean_name);
	ss << std::format("- **Activation Reason**: {}\n", reason);
	if (clean_name != "base") {
		ss << std::format("- **Activation Status**: *Inactive* (Run `activate_tool_family(family_name=\"{}\")` to enable)\n", clean_name);
		ss << std::format("- **Activation Command**: `activate_tool_family(family_name=\"{}\")`\n", clean_name);
	} else {
		ss << "- **Activation Status**: **Active** (Always available core system tools)\n";
	}

	std::string guidance = agentlib::tool_registry::get_instance().get_tool_family_guidance(clean_name);
	if (!guidance.empty()) {
		ss << "\n## Guidance & Overview\n" << guidance << "\n";
	}

	auto all_validators = agentlib::tool_registry::get_instance().get_all_registered_validators();
	std::set<std::string> shared_families;
	int tool_count = 0;

	std::stringstream tools_ss;
	tools_ss << "\n## Member Tools in `" << clean_name << "` Family\n\n";
	tools_ss << "| Tool Name | Description | Detailed Schema Link |\n";
	tools_ss << "| --------- | ----------- | -------------------- |\n";

	for (const auto &val : all_validators) {
		if (!val) continue;
		std::string fam_str = val->get_family();
		auto val_fams = extract_tool_families(fam_str);

		bool belongs = false;
		for (const auto &f : val_fams) {
			if (f == clean_name) {
				belongs = true;
			} else {
				shared_families.insert(f);
			}
		}

		if (belongs) {
			tool_count++;
			std::string tname = val->get_name();
			std::string tdesc = val->get_description();
			while (!tdesc.empty() && (tdesc.front() == '\n' || tdesc.front() == '\r')) {
				tdesc.erase(tdesc.begin());
			}
			size_t first_nl = tdesc.find('\n');
			if (first_nl != std::string::npos) {
				tdesc = tdesc.substr(0, first_nl);
			}
			std::replace(tdesc.begin(), tdesc.end(), '|', ',');

			std::string link = std::format("[system://tools_detailed.md?search={}](system://tools_detailed.md?search={})", tname, tname);
			tools_ss << std::format("| `{}` | {} | {} |\n", tname, tdesc, link);
		}
	}

	if (!shared_families.empty() && tool_count > 0) {
		ss << "- **Related / Shared Families**: ";
		bool first = true;
		for (const auto &sf : shared_families) {
			if (!first) ss << ", ";
			ss << std::format("[{}](system://tool-families/{}.md)", sf, sf);
			first = false;
		}
		ss << "\n";
	}

	if (tool_count == 0) {
		tools_ss << "*No static tools explicitly declared under family '" << clean_name << "'.*\n";
	}

	ss << tools_ss.str();

	return ss.str();
}

static std::mutex &extension_registrars_mutex()
{
	static std::mutex mtx;
	return mtx;
}

static std::vector<system_vfs_provider::extension_registrar_fn> &extension_registrars()
{
	static std::vector<system_vfs_provider::extension_registrar_fn> registrars;
	return registrars;
}

static std::set<system_vfs_provider *> &active_providers()
{
	static std::set<system_vfs_provider *> instances;
	return instances;
}

static std::string generate_toolcalls_summary(const std::string &query)
{
	auto stats = agentlib::tool_registry::get_instance().get_timing_stats();
	std::stringstream ss;
	ss << "# Tool Call Execution Timing Summary\n\n";

	struct row {
		std::string name;
		agentlib::tool_registry::tool_timing_stats data;
		uint64_t total_us{0};
	};
	std::vector<row> rows;
	uint64_t grand_calls = 0;
	uint64_t grand_prep_us = 0;
	uint64_t grand_exec_us = 0;

	for (const auto &[name, st] : stats) {
		if (!query.empty() && !contains_case_insensitive(name, query)) {
			continue;
		}
		uint64_t tot = st.total_prepare_us + st.total_execute_us;
		rows.push_back({name, st, tot});
		grand_calls += st.calls;
		grand_prep_us += st.total_prepare_us;
		grand_exec_us += st.total_execute_us;
	}

	std::sort(rows.begin(), rows.end(), [](const row &a, const row &b) { return a.total_us > b.total_us; });

	if (rows.empty()) {
		ss << "_(No matching tool calls recorded in this session yet.)_\n\n";
	} else {
		ss << "| Tool | Calls | Errors | Last Total (us) | Prep Total (us) | Exec Total (us) | Total (us) | Avg (us) | Max (us) |\n";
		ss << "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |\n";
		for (const auto &r : rows) {
			uint64_t avg_us = r.data.calls > 0 ? (r.total_us / r.data.calls) : 0;
			uint64_t last_tot_us = r.data.last_prepare_us + r.data.last_execute_us;
			ss << std::format("| `{}` | {} | {} | {} | {} | {} | {} | {} | {} |\n",
					  r.name, r.data.calls, r.data.errors, last_tot_us,
					  r.data.total_prepare_us, r.data.total_execute_us,
					  r.total_us, avg_us, r.data.max_total_us);
		}
		uint64_t grand_tot_us = grand_prep_us + grand_exec_us;
		uint64_t grand_avg_us = grand_calls > 0 ? (grand_tot_us / grand_calls) : 0;
		ss << std::format("| **TOTAL** | **{}** | - | - | **{}** | **{}** | **{}** | **{}** | - |\n\n",
				  grand_calls, grand_prep_us, grand_exec_us, grand_tot_us, grand_avg_us);
	}

	auto mf = mapped_file::get_cache_stats();
	ss << "## `mapped_file` Cache Telemetry\n\n";
	ss << std::format("- **Current Entries**: {} / {}\n", mf.current_entries, mapped_file::k_max_cache_entries);
	ss << std::format("- **Current Bytes Mapped**: {} bytes\n", mf.current_bytes);
	ss << std::format("- **Cache Hits**: {}\n", mf.hits);
	ss << std::format("- **Cache Misses**: {}\n", mf.misses);
	ss << std::format("- **Evictions**: {} (capacity: {}, stale: {})\n",
			  mf.capacity_evictions + mf.stale_evictions, mf.capacity_evictions, mf.stale_evictions);
	ss << std::format("- **Prefetches**: enqueued={}, completed={}, prefetch_hits={}, unused_evictions={}\n",
			  mf.prefetch_enqueued, mf.prefetch_completed, mf.prefetch_hits, mf.unused_prefetch_evictions);

	return ss.str();
}

static std::string generate_toolcall_last_timing(const std::string &tool_name)
{
	auto stats = agentlib::tool_registry::get_instance().get_timing_stats();
	auto it = stats.find(tool_name);
	std::stringstream ss;
	ss << std::format("# Tool Timing: `{}`\n\n", tool_name);

	if (it == stats.end() || it->second.calls == 0) {
		ss << std::format("_(Tool `{}` has not been invoked in this session yet.)_\n", tool_name);
		return ss.str();
	}

	const auto &st = it->second;
	uint64_t last_total_us = st.last_prepare_us + st.last_execute_us;
	uint64_t total_us = st.total_prepare_us + st.total_execute_us;
	uint64_t avg_us = st.calls > 0 ? (total_us / st.calls) : 0;

	ss << "## Last Invocation\n";
	ss << std::format("- **Prepare Duration**: {} us ({:.3f} ms)\n", st.last_prepare_us, st.last_prepare_us / 1000.0);
	ss << std::format("- **Execute Duration**: {} us ({:.3f} ms)\n", st.last_execute_us, st.last_execute_us / 1000.0);
	ss << std::format("- **Total Duration**: {} us ({:.3f} ms)\n", last_total_us, last_total_us / 1000.0);
	ss << std::format("- **Status**: {}\n", st.last_failed ? "Failed" : "Success");
	ss << std::format("- **`mapped_file` Cache Delta (this call)**: hits=+{}, misses=+{}, evictions=+{}, prefetches=+{}\n",
			  st.last_cache_hits_delta, st.last_cache_misses_delta,
			  st.last_cache_evictions_delta, st.last_cache_prefetches_delta);
	ss << "\n### Last Arguments\n```json\n" << st.last_args_json << "\n```\n\n";

	ss << "## Session Aggregate\n";
	ss << std::format("- **Total Calls**: {} (errors: {})\n", st.calls, st.errors);
	ss << std::format("- **Total Prepare Time**: {} us ({:.3f} ms)\n", st.total_prepare_us, st.total_prepare_us / 1000.0);
	ss << std::format("- **Total Execute Time**: {} us ({:.3f} ms)\n", st.total_execute_us, st.total_execute_us / 1000.0);
	ss << std::format("- **Total Time**: {} us ({:.3f} ms)\n", total_us, total_us / 1000.0);
	ss << std::format("- **Average Total Time**: {} us ({:.3f} ms)\n", avg_us, avg_us / 1000.0);
	ss << std::format("- **Max Total Time**: {} us ({:.3f} ms)\n", st.max_total_us, st.max_total_us / 1000.0);

	return ss.str();
}

system_vfs_provider::system_vfs_provider()
{
	// 2. Dynamic Generator: system://tools.md (Summary Table)
	register_generator("tools.md", [](const std::string &query) -> std::string {
		auto tools_json = agentlib::tool_registry::get_instance().get_tools_json();
		std::string search = query;
		if (search.starts_with("search=")) {
			search = search.substr(7);
		}
		std::string search_lower = utf8::to_lower(search);

		std::ostringstream oss;
		oss << "# Registered System Tools\n\n";
		oss << "> [!TIP]\n";
		oss << "> - For complete parameter schemas (types, descriptions, required fields), read [`system://tools_detailed.md`](system://tools_detailed.md).\n";
		oss << "> - To filter tools by name or keyword, append `?search=<pattern>` (e.g., `fs_read_lines(\"system://tools.md?search=git\")` or `fs_read_lines(\"system://tools_detailed.md?search=git\")`).\n\n";
		oss << "| Tool Name | Description |\n";
		oss << "| :--- | :--- |\n";

		for (const auto &tool_node : tools_json) {
			if (tool_node.contains("function")) {
				auto func = tool_node["function"];
				std::string name = func.value("name", "unknown");
				std::string desc = func.value("description", "");

				if (!search_lower.empty()) {
					std::string name_lower = utf8::to_lower(name);
					if (name_lower.find(search_lower) == std::string::npos) {
						continue;
					}
				}

				for (char &c : desc) {
					if (c == '\n' || c == '\r') c = ' ';
					else if (c == '|') c = '/';
				}

				oss << "| `" << name << "` | " << desc << " |\n";
			}
		}
		return oss.str();
	});

	// 3. Dynamic Generator: system://tools_detailed.md (Full Parameter Schema Inspection)
	register_generator("tools_detailed.md", [](const std::string &query) -> std::string {
		auto tools_json = agentlib::tool_registry::get_instance().get_tools_json();
		std::string search = query;
		if (search.starts_with("search=")) {
			search = search.substr(7);
		}
		std::string search_lower = utf8::to_lower(search);

		std::ostringstream oss;
		oss << "# Detailed System Tool Schemas\n\n";
		oss << "> [!TIP]\n";
		oss << "> - To filter tool schemas by name or keyword, append `?search=<pattern>` (e.g., `fs_read_lines(\"system://tools_detailed.md?search=git\")`).\n\n";

		for (const auto &tool_node : tools_json) {
			if (tool_node.contains("function")) {
				auto func = tool_node["function"];
				std::string name = func.value("name", "unknown");
				std::string desc = func.value("description", "");

				if (!search_lower.empty()) {
					std::string name_lower = utf8::to_lower(name);
					if (name_lower.find(search_lower) == std::string::npos) {
						continue;
					}
				}

				for (char &c : desc) {
					if (c == '\n' || c == '\r') c = ' ';
				}

				oss << "### `" << name << "`\n";
				oss << "* **Description:** " << desc << "\n";
				if (func.contains("parameters") && func["parameters"].contains("properties") && func["parameters"]["properties"].is_object()) {
					oss << "* **Arguments:**\n";
					auto props = func["parameters"]["properties"];
					nlohmann::json req_array = nlohmann::json::array();
					if (func["parameters"].contains("required") && func["parameters"]["required"].is_array()) {
						req_array = func["parameters"]["required"];
					}
					for (auto it = props.begin(); it != props.end(); ++it) {
						std::string param_name = it.key();
						const auto &param_info = it.value();
						std::string p_type = "unknown";
						if (param_info.contains("type")) {
							if (param_info["type"].is_string()) {
								p_type = param_info["type"].get<std::string>();
							} else if (param_info["type"].is_array()) {
								p_type.clear();
								for (const auto &t_elem : param_info["type"]) {
									if (t_elem.is_string()) {
										if (!p_type.empty()) {
											p_type += "|";
										}
										p_type += t_elem.get<std::string>();
									}
								}
								if (p_type.empty()) {
									p_type = "unknown";
								}
							}
						}
						std::string p_desc = param_info.value("description", "");
						bool is_required = false;
						for (const auto &req_item : req_array) {
							if (req_item == param_name) {
								is_required = true;
								break;
							}
						}
						std::string req_str = is_required ? "required" : "optional";
						oss << "    * `" << param_name << "` *(" << p_type << ", " << req_str << ")*: " << p_desc << "\n";
					}
				} else {
					oss << "* **Arguments:** None\n";
				}

				auto examples = agentlib::tool_registry::get_instance().get_tool_examples(name);
				if (!examples.empty()) {
					oss << "* **Usage Examples:**\n";
					for (const auto &ex : examples) {
						oss << "    * **" << ex.title << "**";
						if (!ex.explanation.empty()) {
							oss << " — " << ex.explanation;
						}
						oss << ":\n";
						oss << "      ```json\n";
						oss << "      " << ex.input_args.dump(2) << "\n";
						oss << "      ```\n";
					}
				}
				oss << "\n";
			}
		}
		return oss.str();
	});

	// 6. Dynamic Generator: system://project/diagnostics.md
	register_generator("project/diagnostics.md", [](const std::string &query) -> std::string {
		struct file_stats {
			int compiler_errors = 0;
			int compiler_warnings = 0;
			int lsp_errors = 0;
			int lsp_warnings = 0;
		};
		std::map<std::string, file_stats> workspace_stats;
		std::set<std::string> unique_paths;

		const auto &build_errors = build_error_manager::get_instance().get_errors();
		for (const auto &err : build_errors) {
			if (!err.filepath.empty()) {
				unique_paths.insert(err.filepath);
			}
		}

		for (const auto &raw_path : unique_paths) {
			file_stats stats;
			bool has_issues = false;

			for (const auto &err : build_errors) {
				if (err.filepath == raw_path) {
					if (err.is_warning)
						stats.compiler_warnings++;
					else
						stats.compiler_errors++;
					has_issues = true;
				}
			}

			if (has_issues) {
				if (!query.empty() && !contains_case_insensitive(raw_path, query)) {
					continue;
				}
				workspace_stats[raw_path] = stats;
			}
		}

		if (workspace_stats.empty()) {
			return "No compilation errors or warnings found.";
		}

		std::stringstream ss;
		ss << "# Workspace Compilation Diagnostics\n\n";
		ss << "| File | Compiler Errors | Compiler Warnings | LSP Errors | LSP Warnings |\n";
		ss << "| ---- | --------------- | ----------------- | ---------- | ------------ |\n";

		int total_ce = 0, total_cw = 0, total_le = 0, total_lw = 0;
		for (const auto &[file, stats] : workspace_stats) {
			ss << "| `" << file << "` | " << stats.compiler_errors << " | " << stats.compiler_warnings
			   << " | " << stats.lsp_errors << " | " << stats.lsp_warnings << " |\n";
			total_ce += stats.compiler_errors;
			total_cw += stats.compiler_warnings;
			total_le += stats.lsp_errors;
			total_lw += stats.lsp_warnings;
		}

		ss << "| **Total** | **" << total_ce << "** | **" << total_cw << "** | **" << total_le
		   << "** | **" << total_lw << "** |\n";

		return ss.str();
	});

	// 7. Dynamic Generator: system://project/info.md
	register_generator("project/info.md", [](const std::string &) -> std::string {
		std::string proj_root = project_manager::get_instance().get_project_root();
		std::stringstream ss;
		ss << "# Project Workspace Overview\n\n";
		ss << "- **Project Root**: `" << (proj_root.empty() ? "(none)" : proj_root) << "`\n";
		
		std::string remote_url = git_manager::get_instance().get_remote_origin_url();
		ss << "- **Upstream Repository**: " << (remote_url.empty() ? "`none`" : "`" + remote_url + "`") << "\n";

		std::string branch = git_manager::get_instance().get_current_branch();
		ss << "- **Git Branch**: " << (branch.empty() ? "`none`" : "`" + branch + "`") << "\n";

		std::string build_system = "Unknown / Custom";
		if (fs::exists(fs::path(proj_root) / "meson.build")) {
			build_system = "Meson";
		} else if (fs::exists(fs::path(proj_root) / "CMakeLists.txt")) {
			build_system = "CMake";
		} else if (fs::exists(fs::path(proj_root) / "Makefile")) {
			build_system = "Make";
		}
		ss << "- **Build System**: " << build_system << "\n";
		ss << "- **GEMINI.md Presence**: " << (fs::exists(fs::path(proj_root) / "GEMINI.md") ? "Yes" : "No") << "\n";
		ss << "- **AGENTS.md Presence**: " << (fs::exists(fs::path(proj_root) / "AGENTS.md") ? "Yes" : "No") << "\n";
		return ss.str();
	});

	// 8. Dynamic Generator: system://project/testlist.md
	// Lists the project's available test names so the agent can discover exact test names to run via
	// fs_run_tests (instead of calling `meson test --list` / `ctest --show-only` via the shell).
	// Reuses project_manager::get_available_tests(), which lazily refreshes from the configured build
	// system. Supports an optional ?search=<pattern> filter (case-insensitive substring), matching the
	// convention used by tools.md / tools_detailed.md.
	register_generator("project/testlist.md", [](const std::string &query) -> std::string {
		std::vector<std::string> tests = project_manager::get_instance().get_available_tests();

		std::string filter = query;
		if (filter.starts_with("search=")) {
			filter = filter.substr(7);
		}

		std::stringstream ss;
		ss << "# Available Tests\n\n";

		if (tests.empty()) {
			ss << "No tests found, or the build system does not support test listing.\n";
			return ss.str();
		}

		std::vector<std::string> filtered;
		if (!filter.empty()) {
			for (const auto &t : tests) {
				if (contains_case_insensitive(t, filter)) {
					filtered.push_back(t);
				}
			}
		} else {
			filtered = tests;
		}

		if (filtered.empty()) {
			ss << "No tests matching the pattern `" << filter << "` were found.\n";
			return ss.str();
		}

		ss << "| Test Name |\n";
		ss << "| :--- |\n";
		for (const auto &t : filtered) {
			ss << "| " << t << " |\n";
		}

		return ss.str();
	});

	// Register file purpose descriptions ("when to read this file")
	register_description("languages/cpp23.md", "Read when writing or refactoring C++23 code.");
	register_description("languages/cpp23_short.md", "Abbreviated summary of C++23 development guidelines.");
	register_description("languages/default.md", "Read for general development guidelines (security and code commenting).");
	register_description("languages/default_short.md", "Abbreviated summary of general security and code commenting guidelines.");
	register_description("languages/c17.md", "Read when writing or refactoring C17 code.");
	register_description("languages/python311.md", "Read when writing or refactoring Python code.");
	register_description("languages/rust2021.md", "Read when writing or refactoring Rust 2021 code.");
	register_description("languages/typescript.md", "Read when writing or refactoring TypeScript/JavaScript code.");
	register_description("languages/verilog.md", "Read when writing or refactoring Verilog code.");
	register_description("languages/systemverilog.md", "Read when writing or refactoring SystemVerilog code.");

	register_description("workflows/code_review.md", "Read before conducting multi-file code reviews, performing file slicing, or managing review item checklists.");
	register_description("workflows/crash_analysis.md", "Read when investigating crash reports, core dumps, log tracebacks, or test failures via What-How-Where protocol.");

	register_description("agents.md", "Read to discover available subagent profiles and their specialization roles before invoking subagents.");
	register_description("tools.md", "Read to discover available system tools and concise usage descriptions (supports ?search=<query>).");
	register_description("tools_detailed.md", "Read for full parameter types, descriptions, and schemas for system tools (supports ?search=<query>).");
	register_description("tool-families.md", "Read to discover available tool families, activation criteria, and member tools.");
	register_description("mcp.md", "Read to check active Model Context Protocol (MCP) server connections, transport types, and status.");
	register_description("skills.md", "Read to discover available specialized agent skills and their instruction URIs (supports ?search=<query>).");
	register_description("project/diagnostics.md", "Read to check summary of active compiler errors, warnings, and LSP diagnostics (supports ?search=<query>).");
	register_description("project/info.md", "Read to check project workspace root, build system type, and instruction file presence.");
	register_description("project/testlist.md", "Read to discover available test names to run via fs_run_tests (supports ?search=<query>).");
	register_description("project/build_output.log", "Read for full raw build log output from the last compilation.");
	register_description("verilog", "Directory containing Verilog simulation and RTL coverage reports.");
	register_description("verilog/coverage.md", "Read for detailed per-module uncovered RTL line ranges, source snippets, and untoggled ports from the last verilog_simulate(coverage=true) run (supports ?search=<module>).");
	register_description("verilog/toggles.md", "Read for detailed per-module and per-signal RTL switching-activity / toggle-rate reports (power action proxy with RTL snippets and cached synth.json fanout weights).");
	register_description("verilog/gate_toggles.md", "Read for detailed post-synthesis gate-level LUT4/DFF switching-activity reports (power judgment score with hot RTL lines and snippets).");
	register_description("verilog/area.md", "Read for detailed post-synthesis FPGA area breakdowns (per-instance LUT/FF/BRAM/DSP with device % and Δ, per-line RTL hotspots, and $pmux/missed-RAM area smells) from verilog_area_info.");
	register_description("verilog/synthesis.log", "Read for the full raw Verilator lint, Yosys synthesis, and nextpnr place-and-route output log from the last verilog_compile run.");

	// 9. Dynamic Generator: system://project/build_output.log
	register_generator("project/build_output.log", [](const std::string &) -> std::string {
		std::string raw = build_error_manager::get_instance().get_last_raw_build_output();
		if (raw.empty()) {
			return "(No compilation output recorded yet.)\n";
		}
		return raw;
	});

	// Dynamic Generator: system://verilog/synthesis.log
	register_generator("verilog/synthesis.log", [](const std::string &) -> std::string {
		std::filesystem::path syn_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "synthesis.log";
		std::ifstream in(syn_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog synthesis log recorded yet. Run verilog_compile.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/coverage.md
	register_generator("verilog/coverage.md", [](const std::string &) -> std::string {
		std::filesystem::path cov_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_coverage.md";
		std::ifstream in(cov_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog coverage report recorded yet. Run verilog_simulate with coverage=true.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/toggles.md
	register_generator("verilog/toggles.md", [](const std::string &) -> std::string {
		std::filesystem::path tog_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_toggles.md";
		std::ifstream in(tog_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog RTL toggle-activity report recorded yet. Run verilog_simulate with coverage=true, or set toggle_info='always' in turbostar.json.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/gate_toggles.md
	register_generator("verilog/gate_toggles.md", [](const std::string &) -> std::string {
		std::filesystem::path gtog_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_gate_toggles.md";
		std::ifstream in(gtog_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog gate-level toggle report recorded yet. Run verilog_simulate with gate_toggles=true.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/area.md
	register_generator("verilog/area.md", [](const std::string &) -> std::string {
		std::filesystem::path area_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_area.md";
		std::ifstream in(area_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog area report recorded yet. Run verilog_area_info.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/formal.md
	register_generator("verilog/formal.md", [](const std::string &) -> std::string {
		std::filesystem::path frm_path = std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_formal.md";
		std::ifstream in(frm_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog formal verification report recorded yet. Run verilog_formal.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Dynamic Generator: system://verilog/formal_mutation.md
	register_generator("verilog/formal_mutation.md", [](const std::string &) -> std::string {
		std::filesystem::path mut_path =
		    std::filesystem::path(fs_utils::get_project_tmp_dir()) / "verilog_formal_mutation.md";
		std::ifstream in(mut_path, std::ios::binary);
		if (!in.is_open()) {
			return "(No Verilog formal mutation coverage report recorded yet. Run verilog_formal with mode='mutate' or mode='gaps'.)\n";
		}
		std::ostringstream ss;
		ss << in.rdbuf();
		return ss.str();
	});

	// Embedded Playbook: system://verilog/AGENTS.md (single source of truth from templates/systemverilog/AGENTS.md)
	register_description("verilog/AGENTS.md",
	                     "SystemVerilog RTL design, synthesis, verification, and mutation-coverage playbook (AGENTS.md).");
	register_generator("verilog/AGENTS.md", [](const std::string &) -> std::string {
		std::string proj_name;
		std::string proj_root = project_manager::get_instance().get_project_root();
		if (!proj_root.empty()) {
			proj_name = fs::path(proj_root).filename().string();
		}
		return project_template_manager::render_systemverilog_agents_md(proj_name);
	});

	// Static Reference: system://verilog/pragmas.md
	register_description("verilog/pragmas.md",
	                     "Reference for all TurboStar SystemVerilog inline comment pragmas (// synth:, // formal:, // formal-ok:, // [timing:]).");
	register_generator("verilog/pragmas.md", [](const std::string &) -> std::string {
		return R"MD(# TurboStar SystemVerilog Comment Pragmas Reference

TurboStar recognizes lightweight `//` comment pragmas inside `.sv`/`.v` and `formal/*_props.sv` files so per-module synthesis and verification settings live right next to the RTL.

---

## 1. Per-File Synthesis Pragmas (`// synth: ...`)

Place at the top of any RTL `.sv`/`.v` file. Honored across `verilog_compile`, `verilog_pnr_timing`, `verilog_logic_depth`, `verilog_update_timing`, `verilog_area_info`, and `turbostar-verilog` CLI.

**Precedence:** `explicit tool arg > // synth: file pragma > turbostar.json > default`

| Pragma | Aliases | Effect |
| :--- | :--- | :--- |
| `// synth: no_flatten` | `noflatten`, `no-flatten`, `no_flatten=true`, `flatten=false` | Keeps module hierarchy during Yosys LUT mapping and enables parallel cached Out-of-Context (OOC) synthesis, flattening only after mapping. Use on large hierarchical cores/subsystems where flat `abc9` is slow. |
| `// synth: flatten` | `flatten=true`, `no_flatten=false` | Forces flat synthesis for this file even when `turbostar.json` sets `no_flatten: true` (or in `verilog_area_info`, which defaults to `no_flatten=true`). Use on small modules with tiny helper submodules. |
| `// synth: no_abc9` | `noabc9`, `no-abc9`, `no_abc9=true`, `abc9=false` | Replaces Yosys `abc9` with classic `abc -lut {4,6}` (faster; avoids `abc9` stalls on dense/complex cones). |
| `// synth: abc9` | `abc9=true`, `no_abc9=false` | Forces `abc9` LUT mapping even when `turbostar.json` sets `no_abc9: true`. |

Multiple tokens can be combined on one line (whitespace, comma, or semicolon separated) with an optional trailing `//` comment:
```systemverilog
// synth: no_flatten, no_abc9 // large out-of-order core
```
*Note: TurboStar intentionally uses `// synth:` rather than `// synthesis ...` so Verilator, Yosys `read_verilog`, and `read_slang` do not emit unknown Synopsys/IEEE synthesis pragma warnings.*

---

## 2. Per-Module Formal Pragmas (`// formal: ...`)

Place at the top of `formal/<module>_props.sv`. Honored by `verilog_formal` (both single-module and whole-project runs).

**Precedence:** `explicit tool arg > // formal: pragma > tool default`

| Pragma | Effect |
| :--- | :--- |
| `// formal: depth=N` | Sets the BMC / k-induction step depth for this property module (e.g., `depth=40`). |
| `// formal: timeout=T` | Extends the SymbiYosys timeout in seconds (up to `3600`) for slow proofs/BMC runs. |
| `// formal: solver=S` | Selects the SMT solver (`bitwuzla`, `yices`, or `z3`). |
| `// formal: mode=M` | Overrides the default formal mode (`prove`, `bmc`, `cover`, or `all`). |
| `// formal: mutations=N` | Overrides the mutation-testing mutant budget for `mode="mutate"` / `mode="gaps"`. |
| `// formal: param KEY=VAL` | Sets default elaboration parameter override(s) for formal & mutation runs (e.g., `// formal: param RING_LINES=8,NUM_WB=2`; explicit `Parameters={...}` tool args take precedence). |
| `// formal: ignore_outputs=p1,p2 // <reason>` | Waives intentionally unverified output ports from formal output-coverage checks. |
| `assume(...); // formal-ok: <reason>` | Inline waiver on an `assume` line documenting an intentional input constraint (silences over-constraining warnings). |

---

## 3. Managed Port Timing Annotations (`// [timing: ...]`)

Automatically written and refreshed in-place on module port lines by `verilog_update_timing` (e.g., `// [timing: 0 -> Reg]`, `// [timing: 14 <- Reg]`, `// [timing: clock]`, `// [timing: const]`, `// [timing: FLOATING]`). Do not edit manually; re-run `verilog_update_timing` after RTL changes.
)MD";
	});

	// Static Template: system://verilog/bram_template.sv
	register_description("verilog/bram_template.sv",
	                     "Proven synchronous-read simple dual-port Block RAM (BRAM) starter template for Yosys/FPGA (iCE40/ECP5).");
	register_generator("verilog/bram_template.sv", [](const std::string &) -> std::string {
		return R"SV(// src/ram.sv — Proven synchronous-read simple dual-port Block RAM (BRAM) template for Yosys/FPGA.
// Rules for guaranteed BRAM inference (iCE40 SB_RAM40_4K, ECP5 DP16KD, etc.):
//   1. Do NOT reset the `mem` array inside `always_ff` (resetting `mem` forces flip-flop synthesis).
//   2. Register reads synchronously on `posedge clk` (asynchronous `assign rdata = mem[raddr];` breaks BRAM inference).
//   3. Keep read/write ports within target BRAM capabilities (1R1W or true dual-port on a shared clock).
//   4. For high Fmax, capture `rdata` in a downstream FF before feeding wide ALU/carry chains (`BRAM -> FF -> ALU`).

`default_nettype none

module inferred_bram #(
    parameter int    WIDTH     = 8,
    parameter int    ADDR_BITS = 14, // 2^14 = 16384 entries (e.g. 16 KB = 32 x SB_RAM40_4K on iCE40 HX8K)
    parameter string INIT_FILE = ""  // Optional hex file (e.g. "ram/ram_init.hex")
) (
    input  logic                 clk,
    input  logic                 we,
    input  logic [WIDTH-1:0]     wdata,
    input  logic [ADDR_BITS-1:0] waddr,
    input  logic [ADDR_BITS-1:0] raddr,
    output logic [WIDTH-1:0]     rdata
);
    localparam int DEPTH = 1 << ADDR_BITS;
    logic [WIDTH-1:0] mem [0:DEPTH-1];

    initial begin
        if (INIT_FILE != "") begin
            $readmemh(INIT_FILE, mem);
        end
    end

    always_ff @(posedge clk) begin
        if (we) begin
            mem[waddr] <= wdata;
        end
        rdata <= mem[raddr]; // Synchronous read required for BRAM inference
    end
endmodule

`default_nettype wire
)SV";
	});

	// Static Template: system://verilog/formal_template_props.sv
	register_description("verilog/formal_template_props.sv",
	                     "Annotated SystemVerilog formal property starter template (*_props.sv) for verilog_formal / SymbiYosys + Verilator.");
	register_generator("verilog/formal_template_props.sv", [](const std::string &) -> std::string {
		return R"SV(// formal/<module>_props.sv
// Optional per-module pragma (put `// formal: depth=30 timeout=120 solver=bitwuzla` on its own line
// only for multi-cycle modules that need non-default depth/timeout; explicit verilog_formal args override it).
// Starter template for SymbiYosys (read_slang) + Verilator (--assert) formal property modules.
// Copy to formal/<module>_props.sv and replace <module> and TODO sections.

module <module>_props #(
    parameter int WIDTH = 8
) (
    input logic             clk,
    input logic             rst,      // TODO: match DUT reset polarity (rst or rst_n)

    // TODO: DUT inputs (constrain legal environment with `assume` — never `assume` DUT outputs)
    input logic             in_valid,
    input logic [WIDTH-1:0] in_data,
    input logic             out_ready,

    // TODO: DUT outputs (pin down every output with `assert`, exercise with `cover`)
    input logic             in_ready,
    input logic             out_valid,
    input logic [WIDTH-1:0] out_data,

    // TODO: Internal DUT signals / FSM state (cast typedef enums to logic [N:0] in `bind` for read_slang)
    input logic [1:0]       state
);

    localparam logic [1:0] ST_IDLE = 2'd0;
    localparam logic [1:0] ST_RUN  = 2'd1;
    localparam logic [1:0] ST_DONE = 2'd2;

    // -------------------------------------------------------------------------
    // 1. Start-up & Cycle-0 Reset Assumption
    // -------------------------------------------------------------------------
    logic f_past_valid = 1'b0;

    always_ff @(posedge clk) begin
        if (!f_past_valid) assume (rst);
        f_past_valid <= 1'b1;
    end

    // -------------------------------------------------------------------------
    // 2. Input Environment Assumptions (DUT inputs only)
    //    Pair every non-trivial `assume` with a matching `assert` in the
    //    upstream producer's formal/<producer>_props.sv!
    // -------------------------------------------------------------------------
    // Example combinational mutual exclusion on one-hot inputs:
    // always_comb if (!rst) assume ($countones({op_a, op_b, op_c}) <= 1);

    always_ff @(posedge clk) begin
        if (f_past_valid && !rst && !$past(rst)) begin
            // Upstream valid/data must remain stable while backpressured
            // (prefer `sig == $past(sig)` over `$stable(sig)` for Verilator --assert portability)
            if ($past(in_valid && !in_ready)) begin
                assume (in_valid)
                    else $error("Input valid dropped before in_ready");
                assume (in_data == $past(in_data))
                    else $error("Input data changed while stalled");
            end
        end
    end

    // -------------------------------------------------------------------------
    // 3. Lightweight Auxiliary ("Ghost") State & Internal Busy Watchdog
    //    Prefer small shadow registers/counters over deep $past(sig, N) chains.
    //    Note: Watch internal busy duration (not downstream !out_ready, which
    //    an unconstrained environment can hold low forever).
    // -------------------------------------------------------------------------
    localparam int MAX_BUSY = 16;
    logic [$clog2(MAX_BUSY+1)-1:0] f_busy_cnt = '0;
    logic                          f_seen_start = 1'b0;

    always_ff @(posedge clk) begin
        if (rst) begin
            f_busy_cnt   <= '0;
            f_seen_start <= 1'b0;
        end else begin
            if (state == ST_RUN) begin
                f_busy_cnt <= f_busy_cnt + 1'b1;
            end else begin
                f_busy_cnt <= '0;
            end
            if (in_valid && in_ready) begin
                f_seen_start <= 1'b1;
            end
        end
    end

    // -------------------------------------------------------------------------
    // 4. Safety Invariants (`assert`)
    //    Use separate `if` blocks or implication (`!cond || check`) rather than
    //    nesting `assert` inside `else if` chains for Verilator --assert safety.
    //    Use 2-state equality (`==`, `!=`), not `===`/`!==`.
    // -------------------------------------------------------------------------
    always_ff @(posedge clk) begin
        // 4a. Post-reset checks: pin down every output's reset state
        if (f_past_valid && $past(rst)) begin
            assert (!out_valid && in_ready && state == ST_IDLE)
                else $error("Bad post-reset state: out_valid=%b in_ready=%b state=%0d",
                            out_valid, in_ready, state);
        end

        // 4b. Normal cycle-to-cycle checks (never sample $past across reset)
        if (f_past_valid && !rst && !$past(rst)) begin
            // Illegal FSM encoding exclusion
            assert (state <= ST_DONE)
                else $error("Illegal FSM state: %0d", state);

            // Output handshake stability while downstream backpressures
            assert (!$past(out_valid && !out_ready) || (out_valid && out_data == $past(out_data)))
                else $error("Output changed while stalled (was %0h, now %0h)",
                            $past(out_data), out_data);

            // Bounded internal busy watchdog (link to DUT counter for `prove` k-induction):
            // e.g., assert (state != ST_RUN || (f_busy_cnt + dut_rem_cnt) < MAX_BUSY);
            assert (f_busy_cnt < MAX_BUSY)
                else $error("DUT stuck in ST_RUN for >= %0d cycles", MAX_BUSY);

            // TODO: Pin down remaining outputs (e.g., in_ready, out_data when out_valid)
            // and add k-induction helper asserts constraining internal pointers/counters.
        end
    end

    // -------------------------------------------------------------------------
    // 5. Reachability / Vacuity Checks (`cover`)
    //    Every module with `assume` must have `cover` checks so verilog_formal
    //    catches accidental over-constraint / vacuous proofs.
    // -------------------------------------------------------------------------
    always_ff @(posedge clk) begin
        if (f_past_valid && !rst && !$past(rst)) begin
            // Cover all valid FSM states
            cover (state == ST_IDLE);
            cover (state == ST_RUN);
            cover (state == ST_DONE);

            // Cover key transactions & backpressure corner cases
            cover (in_valid && in_ready);
            cover (out_valid && out_ready);
            cover (out_valid && !out_ready);
            cover (f_seen_start && out_valid && out_ready);
        end
    end

endmodule

// Bind to DUT (use explicit width casts for typedef enum signals for read_slang)
bind <module> <module>_props #(
    .WIDTH(WIDTH)
) u_<module>_props (
    .*,
    .state(2'(state))
);
)SV";
	});

	// Static Template: system://verilog/formal_comb_template_props.sv
	register_description("verilog/formal_comb_template_props.sv",
	                     "Annotated SystemVerilog formal property starter template (*_props.sv) for purely combinational modules.");
	register_generator("verilog/formal_comb_template_props.sv", [](const std::string &) -> std::string {
		return R"SV(// formal/<module>_props.sv
// formal: depth=1 // purely combinational module — fully verified in 1 step
// Starter template for purely combinational SystemVerilog modules (no clk/rst/state).
// Copy to formal/<module>_props.sv and replace <module> and TODO sections.

module <module>_props #(
    parameter int WIDTH = 8
) (
    // TODO: DUT inputs (constrain legal combinations with `assume` — never `assume` DUT outputs)
    input logic             sel_a,
    input logic             sel_b,
    input logic [WIDTH-1:0] in_a,
    input logic [WIDTH-1:0] in_b,

    // TODO: DUT outputs (pin down every output with `assert`, exercise with `cover`)
    input logic             out_valid,
    input logic             out_err,
    input logic [WIDTH-1:0] out_data
);

    always_comb begin
        // ---------------------------------------------------------------------
        // 1. Input Environment Assumptions (DUT inputs only)
        //    Pair every `assume` with a matching `assert` in the upstream
        //    producer's formal/<producer>_props.sv!
        // ---------------------------------------------------------------------
        assume ($countones({sel_a, sel_b}) <= 1);

        // ---------------------------------------------------------------------
        // 2. Safety Invariants (`assert`)
        //    Use implication (`!cond || check`) or precomputed `exp_*` signals
        //    rather than nesting `assert` inside `else if` chains for
        //    Verilator --assert portability. Use 2-state equality (`==`, `!=`).
        // ---------------------------------------------------------------------
        // Mutual exclusion & valid/error consistency
        assert (!(out_valid && out_err))
            else $error("out_valid and out_err both high (sel_a=%b sel_b=%b)", sel_a, sel_b);

        // Pin down every output for every input case (including idle/default!)
        assert (out_valid == (sel_a || sel_b))
            else $error("out_valid mismatch: got %b for sel_a=%b sel_b=%b", out_valid, sel_a, sel_b);

        assert (!sel_a || (out_data == in_a))
            else $error("sel_a data mismatch: got %0h expected %0h", out_data, in_a);

        assert (!sel_b || (out_data == in_b))
            else $error("sel_b data mismatch: got %0h expected %0h", out_data, in_b);

        assert (out_valid || (out_data == '0))
            else $error("Non-zero out_data (%0h) when idle", out_data);

        // ---------------------------------------------------------------------
        // 3. Reachability / Vacuity Checks (`cover`)
        //    Cover every output mode and corner case to ensure `assume`s never
        //    over-constrain the design.
        // ---------------------------------------------------------------------
        cover (!out_valid);
        cover (sel_a && out_valid);
        cover (sel_b && out_valid);
        cover (out_err);
    end

endmodule

bind <module> <module>_props #(
    .WIDTH(WIDTH)
) u_<module>_props (.*);
)SV";
	});
	register_description("subagents.md", "Read to check summary index of all active and recent subagents.");
	register_description("subagents", "Directory containing active subagent dashboards, final results, and execution transcripts.");
	// Register directory purpose descriptions
	register_description("languages", "Directory containing language-specific development guidelines and standards.");
	register_description("workflows", "Directory containing subagent and system workflow guidelines.");
	register_description("tool-families", "Directory containing tool family activation guides and member tool specifications.");
	register_description("project", "Directory containing project-level build status, diagnostics, and workspace information.");
	register_description("toolcalls.md", "Read to inspect live tool call timing summary and mapped_file cache statistics.");
	register_description("toolcalls", "Directory containing live per-tool timing and mapped_file cache telemetry (e.g. system://toolcalls/<tool>/last_timing).");
	register_description("tasks", "Directory containing live background task status (system://tasks/index.md) and task outputs (system://tasks/<task_id>.md).");
	register_description("tasks/index.md", "Live table of all queued, running, and recently completed background tasks.");

	register_generator("tasks/index.md", [](const std::string & /*query*/) {
		return agentlib::background_task_manager::get_instance().format_index_markdown();
	});

	register_generator("toolcalls.md", [](const std::string &query) {
		return generate_toolcalls_summary(query);
	});
	register_generator("tool-families.md", [](const std::string &query) {
		return generate_tool_families_index(query);
	});
	register_generator("tool-families/base.md", [](const std::string & /*query*/) {
		return generate_tool_family_detail("base");
	});

	// Invoke optional extension registrars (e.g. system_vfs_agent_extensions.cpp, verilog_design_vfs)
	std::vector<extension_registrar_fn> registrars_copy;
	{
		std::lock_guard<std::mutex> lock(extension_registrars_mutex());
		active_providers().insert(this);
		registrars_copy = extension_registrars();
	}
	for (const auto &fn : registrars_copy) {
		if (fn) {
			fn(*this);
		}
	}
}

system_vfs_provider::~system_vfs_provider()
{
	std::lock_guard<std::mutex> lock(extension_registrars_mutex());
	active_providers().erase(this);
}

std::string system_vfs_provider::resolve_path(const std::string &uri, std::string *out_query) const
{
	std::string path = uri;

	// Strip scheme
	if (path.starts_with("system://")) {
		path = path.substr(9);
	} else if (path.starts_with("system:")) {
		path = path.substr(7);
	}

	// Strip leading slashes
	while (path.starts_with("/")) {
		path = path.substr(1);
	}

	// Extract query string if present (e.g. system://tools.md?search=git)
	size_t qpos = path.find('?');
	if (qpos != std::string::npos) {
		if (out_query) {
			*out_query = path.substr(qpos + 1);
		}
		path = path.substr(0, qpos);
	} else if (out_query) {
		out_query->clear();
	}

	// Fallback alias resolution for root accesses
	if (path == "cpp23.md" || path == "cpp.md") {
		return "languages/cpp23.md";
	}
	if (path == "c17.md" || path == "c.md") {
		return "languages/c17.md";
	}
	if (path == "python311.md" || path == "python.md" || path == "py.md") {
		return "languages/python311.md";
	}
	if (path == "rust2021.md" || path == "rust.md" || path == "rs.md") {
		return "languages/rust2021.md";
	}
	if (path == "typescript.md" || path == "ts.md" || path == "js.md") {
		return "languages/typescript.md";
	}
	if (path == "verilog.md" || path == "v.md") {
		return "languages/verilog.md";
	}
	if (path == "systemverilog.md" || path == "sv.md") {
		return "languages/systemverilog.md";
	}
	if (path == "code_review.md") {
		return "workflows/code_review.md";
	}
	if (path == "crash_analysis.md") {
		return "workflows/crash_analysis.md";
	}
	if (path == "tools_detailed.md" || path == "tools/details.md" || path == "tools_detail.md") {
		return "tools_detailed.md";
	}
	if (path == "skills" || path == "skill_list.md" || path == "skills.md") {
		return "skills.md";
	}
	if (path == "diagnostics" || path == "diagnostics.md" || path == "compile_summary.md" || path == "compile-summary.md" || path == "build/summary.md" || path == "project/summary.md" || path == "project/diagnostics" || path == "project/diagnostics.md") {
		return "project/diagnostics.md";
	}
	if (path == "project/info" || path == "project/info.md" || path == "project/overview" || path == "project/overview.md" || path == "project_info.md") {
		return "project/info.md";
	}
	if (path == "project/testlist" || path == "project/testlist.md" || path == "project/tests.md" || path == "project_tests.md" || path == "project/test-names.md") {
		return "project/testlist.md";
	}
	if (path == "project/build_output.log" || path == "project/build.log" || path == "project/build_output" || path == "build_output.log") {
		return "project/build_output.log";
	}
	if (path == "subagents" || path == "subagents.md" || path == "subagents/index.md" || path == "subagents_list.md") {
		return "subagents.md";
	}
	if (path.starts_with("subagents/")) {
		std::string sub = path.substr(10);
		if (sub.empty()) {
			return "subagents/";
		}
		size_t slash = sub.find('/');
		if (slash == std::string::npos) {
			if (sub.ends_with(".md")) {
				return "subagents/" + sub;
			} else {
				return "subagents/" + sub + ".md";
			}
		} else {
			std::string id_part = sub.substr(0, slash);
			std::string file_part = sub.substr(slash + 1);
			if (id_part.ends_with(".md")) {
				id_part = id_part.substr(0, id_part.length() - 3);
			}
			if (file_part == "final_result" || file_part == "final_result.md" || file_part == "result" || file_part == "result.md") {
				return "subagents/" + id_part + "/final_result.md";
			}
			if (file_part == "transcript" || file_part == "transcript.md" || file_part == "history" || file_part == "history.md" || file_part == "log.md") {
				return "subagents/" + id_part + "/transcript.md";
			}
			if (file_part == "summary" || file_part == "summary.md" || file_part == "info" || file_part == "info.md") {
				return "subagents/" + id_part + ".md";
			}
			return "subagents/" + id_part + "/" + file_part;
		}
	}
	if (path == "tool-families" || path == "tool-families.md" || path == "tool_families" || path == "tool_families.md") {
		return "tool-families.md";
	}
	if (path.starts_with("tool-families/") || path.starts_with("tool_families/")) {
		std::string sub = path.substr(path.find('/') + 1);
		if (sub.empty()) {
			return "tool-families/";
		}
		if (!sub.ends_with(".md")) {
			sub += ".md";
		}
		return "tool-families/" + sub;
	}
	if (path == "toolcalls" || path == "toolcalls.md" || path == "toolcalls/summary" || path == "toolcalls/summary.md") {
		return "toolcalls.md";
	}
	if (path.starts_with("toolcalls/")) {
		std::string sub = path.substr(10);
		if (sub.empty()) {
			return "toolcalls/";
		}
		size_t slash = sub.find('/');
		if (slash != std::string::npos) {
			std::string tool_part = sub.substr(0, slash);
			std::string file_part = sub.substr(slash + 1);
			if (file_part.empty()) {
				return "toolcalls/" + tool_part + "/";
			}
			if (file_part == "last_timing" || file_part == "last_timing.md") {
				return "toolcalls/" + tool_part + "/last_timing";
			}
		}
		return "toolcalls/" + sub;
	}
	if (path == "tasks" || path == "tasks.md" || path == "tasks/index" || path == "tasks/index.md") {
		return "tasks/index.md";
	}
	if (path.starts_with("tasks/")) {
		std::string sub = path.substr(6);
		if (sub.empty()) {
			return "tasks/";
		}
		if (!sub.ends_with(".md")) {
			sub += ".md";
		}
		return "tasks/" + sub;
	}

	return path;
}

void system_vfs_provider::register_generator(const std::string &path, vfs_generator_fn generator)
{
	std::lock_guard<std::mutex> lock(generators_mutex_);
	std::string resolved = resolve_path(path);
	generators_[resolved] = std::move(generator);
}

void system_vfs_provider::register_description(const std::string &path, std::string description)
{
	std::lock_guard<std::mutex> lock(generators_mutex_);
	std::string resolved = resolve_path(path);
	descriptions_[resolved] = std::move(description);
}

void system_vfs_provider::register_subtree_handler(const std::string &prefix, dynamic_subtree_handler handler)
{
	std::lock_guard<std::mutex> lock(generators_mutex_);
	subtree_handlers_[prefix] = std::move(handler);
}

void system_vfs_provider::register_extension_registrar(extension_registrar_fn registrar)
{
	std::vector<system_vfs_provider *> live_copy;
	{
		std::lock_guard<std::mutex> lock(extension_registrars_mutex());
		extension_registrars().push_back(registrar);
		live_copy.assign(active_providers().begin(), active_providers().end());
	}
	if (registrar) {
		for (system_vfs_provider *inst : live_copy) {
			registrar(*inst);
		}
	}
}

bool system_vfs_provider::exists(const std::string &uri) const
{
	std::string path = resolve_path(uri);
	while (path.ends_with("/")) {
		path = path.substr(0, path.length() - 1);
	}

	if (path.empty() || path == "tool-families" ||
	    path == "toolcalls" || path == "toolcalls.md" || path == "tasks" || path == "tasks/index.md") {
		return true;
	}

	if (path.starts_with("toolcalls/")) {
		return true;
	}

	{
		dynamic_subtree_handler matched_handler;
		{
			std::lock_guard<std::mutex> lock(generators_mutex_);
			for (const auto &[prefix, handler] : subtree_handlers_) {
				std::string bare = prefix;
				if (bare.ends_with("/")) {
					bare.pop_back();
				}
				if (path == bare || path.starts_with(prefix)) {
					matched_handler = handler;
					break;
				}
			}
		}
		if (matched_handler.exists) {
			return matched_handler.exists(path);
		}
	}
	if (path.starts_with("tasks/")) {
		std::string tid = path.substr(6);
		if (tid.ends_with(".md")) {
			tid = tid.substr(0, tid.size() - 3);
		}
		return agentlib::background_task_manager::get_instance().task_exists(tid);
	}

	if (path.starts_with("tool-families/")) {
		std::string fam = path.substr(14);
		if (fam.ends_with(".md")) {
			fam = fam.substr(0, fam.length() - 3);
		}
		auto families = agentlib::tool_registry::get_instance().get_all_registered_families();
		return std::find(families.begin(), families.end(), fam) != families.end() || fam == "base";
	}

	{
		std::lock_guard<std::mutex> lock(generators_mutex_);
		if (generators_.find(path) != generators_.end()) {
			return true;
		}
		std::string dir_prefix = path + "/";
		for (const auto &[gpath, fn] : generators_) {
			if (gpath.starts_with(dir_prefix)) {
				return true;
			}
		}
	}

	const auto &docs = get_embedded_system_docs();
	if (docs.find(path) != docs.end()) {
		return true;
	}
	std::string dir_prefix = path + "/";
	for (const auto &[dpath, content] : docs) {
		if (dpath.starts_with(dir_prefix)) {
			return true;
		}
	}

	return false;
}

std::optional<agentlib::vfs_file_handle> system_vfs_provider::read_file(const std::string &uri)
{
	std::string query;
	std::string path = resolve_path(uri, &query);

	if (path == "tool-families.md") {
		std::string content = generate_tool_families_index(query);
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}
	if (path.starts_with("tool-families/")) {
		std::string fam_name = path.substr(14);
		std::string content = generate_tool_family_detail(fam_name);
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}
	{
		dynamic_subtree_handler matched_handler;
		{
			std::lock_guard<std::mutex> lock(generators_mutex_);
			for (const auto &[prefix, handler] : subtree_handlers_) {
				if (path.starts_with(prefix)) {
					matched_handler = handler;
					break;
				}
			}
		}
		if (matched_handler.read_file) {
			if (auto res = matched_handler.read_file(path, query)) {
				return res;
			}
		}
	}
	if (path == "toolcalls.md" || path == "toolcalls/summary.md") {
		std::string content = generate_toolcalls_summary(query);
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}
	if (path.starts_with("toolcalls/")) {
		std::string sub = path.substr(10);
		size_t slash = sub.find('/');
		std::string tool_name = (slash != std::string::npos) ? sub.substr(0, slash) : sub;
		if (tool_name.ends_with(".md")) {
			tool_name = tool_name.substr(0, tool_name.length() - 3);
		}
		std::string content = generate_toolcall_last_timing(tool_name);
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}
	if (path == "tasks/index.md") {
		std::string content = agentlib::background_task_manager::get_instance().format_index_markdown();
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}
	if (path.starts_with("tasks/")) {
		std::string tid = path.substr(6);
		if (tid.ends_with(".md")) {
			tid = tid.substr(0, tid.size() - 3);
		}
		if (!agentlib::background_task_manager::get_instance().task_exists(tid)) {
			return std::nullopt;
		}
		std::string content = agentlib::background_task_manager::get_instance().read_task_output(tid);
		return std::make_shared<agentlib::string_content_buffer>(std::move(content));
	}

	// Check dynamic generators first
	{
		std::lock_guard<std::mutex> lock(generators_mutex_);
		auto it = generators_.find(path);
		if (it != generators_.end() && it->second) {
			std::string gen_content = it->second(query);
			return std::make_shared<agentlib::string_content_buffer>(std::move(gen_content));
		}
	}

	// Check static embedded docs
	const auto &docs = get_embedded_system_docs();
	auto it = docs.find(path);
	if (it == docs.end()) {
		return std::nullopt;
	}

	std::string content = std::string(it->second);

	// Append custom project/user override if available on disk (e.g. .turbostar/docs/languages/cpp23.md)
	std::string proj_root = fs_utils::get_project_cache_root();
	if (!proj_root.empty()) {
		fs::path override_path = fs::path(proj_root) / "docs" / path;
		if (fs::exists(override_path)) {
			std::ifstream in(override_path);
			if (in.is_open()) {
				std::string override_text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				if (!override_text.empty()) {
					content += "\n\n*** PROJECT OVERRIDES (" + override_path.filename().string() + ") ***\n" + override_text;
				}
			}
		}
	}

	return std::make_shared<agentlib::string_content_buffer>(std::move(content));
}

std::optional<agentlib::vfs_file_info> system_vfs_provider::get_file_info(const std::string &uri) const
{
	if (!exists(uri)) {
		return std::nullopt;
	}

	std::string path = resolve_path(uri);
	std::string clean_path = path;
	while (clean_path.ends_with("/")) {
		clean_path = clean_path.substr(0, clean_path.length() - 1);
	}

	if (clean_path == "tool-families") {
		agentlib::vfs_file_info info;
		info.uri = "system://tool-families/";
		info.type = 'D';
		info.size = 0;
		info.size_in_lines = 0;
		info.details = "Directory containing tool family activation guides and member tool specifications.";
		return info;
	}
	if (clean_path == "tool-families.md") {
		std::string content = generate_tool_families_index("");
		agentlib::vfs_file_info info;
		info.uri = "system://tool-families.md";
		info.type = 'F';
		info.size = content.size();
		info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
		info.details = "Read to discover available tool families, activation criteria, and member tools.";
		return info;
	}
	if (clean_path.starts_with("tool-families/")) {
		std::string fam_name = clean_path.substr(14);
		std::string content = generate_tool_family_detail(fam_name);
		agentlib::vfs_file_info info;
		info.uri = "system://tool-families/" + fam_name;
		if (!info.uri.ends_with(".md")) info.uri += ".md";
		info.type = 'F';
		info.size = content.size();
		info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
		if (fam_name.ends_with(".md")) fam_name = fam_name.substr(0, fam_name.length() - 3);
		info.details = get_family_reason_helper(fam_name);
		return info;
	}

	{
		dynamic_subtree_handler matched_handler;
		{
			std::lock_guard<std::mutex> lock(generators_mutex_);
			for (const auto &[prefix, handler] : subtree_handlers_) {
				std::string bare = prefix;
				if (bare.ends_with("/")) {
					bare.pop_back();
				}
				if (clean_path == bare || clean_path == (bare + ".md") || clean_path.starts_with(prefix)) {
					matched_handler = handler;
					break;
				}
			}
		}
		if (matched_handler.get_file_info) {
			if (auto res = matched_handler.get_file_info(clean_path)) {
				return res;
			}
		}
	}

	if (clean_path == "toolcalls") {
		agentlib::vfs_file_info info;
		info.uri = "system://toolcalls/";
		info.type = 'D';
		info.details = "Directory containing live tool execution timing and mapped_file cache statistics.";
		return info;
	}
	if (clean_path == "toolcalls.md") {
		std::string content = generate_toolcalls_summary("");
		agentlib::vfs_file_info info;
		info.uri = "system://toolcalls.md";
		info.type = 'F';
		info.size = content.size();
		info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
		info.details = "Read to inspect live tool call timing summary and mapped_file cache statistics.";
		return info;
	}
	if (clean_path.starts_with("toolcalls/")) {
		std::string sub = clean_path.substr(10);
		size_t slash = sub.find('/');
		std::string tool_name = (slash != std::string::npos) ? sub.substr(0, slash) : sub;
		if (tool_name.ends_with(".md")) {
			tool_name = tool_name.substr(0, tool_name.length() - 3);
		}
		if (slash == std::string::npos && !sub.ends_with(".md")) {
			agentlib::vfs_file_info info;
			info.uri = "system://toolcalls/" + tool_name + "/";
			info.type = 'D';
			info.details = "Directory containing timing telemetry for tool " + tool_name;
			return info;
		}
		std::string content = generate_toolcall_last_timing(tool_name);
		agentlib::vfs_file_info info;
		info.uri = "system://toolcalls/" + tool_name + "/last_timing";
		info.type = 'F';
		info.size = content.size();
		info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
		info.details = "Last call timing & cache stats for " + tool_name;
		return info;
	}

	std::string dir_prefix = clean_path.empty() ? "" : (clean_path + "/");
	bool is_directory = clean_path.empty();

	if (!is_directory) {
		std::lock_guard<std::mutex> lock(generators_mutex_);
		for (const auto &[gpath, fn] : generators_) {
			if (gpath.starts_with(dir_prefix) && gpath != clean_path) {
				is_directory = true;
				break;
			}
		}
	}

	if (!is_directory) {
		const auto &docs = get_embedded_system_docs();
		for (const auto &[dpath, content] : docs) {
			if (dpath.starts_with(dir_prefix) && dpath != clean_path) {
				is_directory = true;
				break;
			}
		}
	}

	if (is_directory) {
		agentlib::vfs_file_info info;
		info.uri = "system://" + (clean_path.empty() ? "" : (clean_path + "/"));
		info.type = 'D';
		info.size = 0;
		info.size_in_lines = 0;
		std::lock_guard<std::mutex> lock(generators_mutex_);
		auto dit = descriptions_.find(clean_path);
		if (dit == descriptions_.end()) {
			dit = descriptions_.find(clean_path + "/");
		}
		if (dit != descriptions_.end()) {
			info.details = dit->second;
		}
		return info;
	}

	agentlib::vfs_file_info info;
	info.uri = "system://" + clean_path;
	info.type = 'F';
	info.size = 0;
	info.size_in_lines = 0;

	{
		std::lock_guard<std::mutex> lock(generators_mutex_);
		auto git = generators_.find(clean_path);
		if (git != generators_.end() && git->second) {
			std::string gen_content = git->second("");
			info.size = gen_content.size();
			info.size_in_lines = std::count(gen_content.begin(), gen_content.end(), '\n') + 1;
		}
	}

	if (info.size == 0) {
		const auto &docs = get_embedded_system_docs();
		auto it = docs.find(clean_path);
		if (it != docs.end()) {
			info.size = it->second.size();
			info.size_in_lines = std::count(it->second.begin(), it->second.end(), '\n') + 1;
		}
	}

	{
		std::lock_guard<std::mutex> lock(generators_mutex_);
		auto dit = descriptions_.find(clean_path);
		if (dit != descriptions_.end()) {
			info.details = dit->second;
		}
	}

	return info;
}

std::vector<agentlib::vfs_file_info> system_vfs_provider::list_directory(const std::string &prefix) const
{
	std::string norm_prefix = resolve_path(prefix);
	while (norm_prefix.starts_with("/")) {
		norm_prefix = norm_prefix.substr(1);
	}
	if (!norm_prefix.empty() && !norm_prefix.ends_with("/")) {
		norm_prefix += "/";
	}

	if (norm_prefix == "tool-families/") {
		std::vector<agentlib::vfs_file_info> results;
		auto families = agentlib::tool_registry::get_instance().get_all_registered_families();
		std::sort(families.begin(), families.end());
		for (const auto &fam : families) {
			if (fam.starts_with(':')) continue;
			std::string file_uri = "system://tool-families/" + fam + ".md";
			std::string content = generate_tool_family_detail(fam);
			agentlib::vfs_file_info info;
			info.uri = file_uri;
			info.type = 'F';
			info.size = content.size();
			info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
			info.details = get_family_reason_helper(fam);
			results.push_back(info);
		}
		return results;
	}

	{
		dynamic_subtree_handler matched_handler;
		{
			std::lock_guard<std::mutex> lock(generators_mutex_);
			for (const auto &[prefix, handler] : subtree_handlers_) {
				if (norm_prefix.starts_with(prefix)) {
					matched_handler = handler;
					break;
				}
			}
		}
		if (matched_handler.list_directory) {
			return matched_handler.list_directory(norm_prefix);
		}
	}

	if (norm_prefix == "toolcalls/") {
		std::vector<agentlib::vfs_file_info> results;
		auto stats = agentlib::tool_registry::get_instance().get_timing_stats();
		for (const auto &[tname, st] : stats) {
			agentlib::vfs_file_info dir_info;
			dir_info.uri = "system://toolcalls/" + tname + "/";
			dir_info.type = 'D';
			dir_info.details = std::format("Timing telemetry for {} ({} calls, last={} us)",
						       tname, st.calls, st.last_prepare_us + st.last_execute_us);
			results.push_back(dir_info);

			std::string content = generate_toolcall_last_timing(tname);
			agentlib::vfs_file_info file_info;
			file_info.uri = "system://toolcalls/" + tname + "/last_timing";
			file_info.type = 'F';
			file_info.size = content.size();
			file_info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
			file_info.details = std::format("Last call timing & cache stats for {}", tname);
			results.push_back(file_info);
		}
		return results;
	}

	if (norm_prefix.starts_with("toolcalls/")) {
		std::string sub = norm_prefix.substr(10);
		if (sub.ends_with("/")) sub = sub.substr(0, sub.length() - 1);
		std::vector<agentlib::vfs_file_info> results;
		std::string content = generate_toolcall_last_timing(sub);
		agentlib::vfs_file_info info;
		info.uri = "system://toolcalls/" + sub + "/last_timing";
		info.type = 'F';
		info.size = content.size();
		info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
		info.details = "Last call timing & cache stats for " + sub;
		results.push_back(info);
		return results;
	}

	if (norm_prefix == "tasks/") {
		std::vector<agentlib::vfs_file_info> results;
		std::string idx_content = agentlib::background_task_manager::get_instance().format_index_markdown();
		agentlib::vfs_file_info idx_info;
		idx_info.uri = "system://tasks/index.md";
		idx_info.type = 'F';
		idx_info.size = idx_content.size();
		idx_info.size_in_lines = std::count(idx_content.begin(), idx_content.end(), '\n') + 1;
		idx_info.details = "Live summary index of all queued, running, and recent background tasks";
		results.push_back(idx_info);

		for (const auto &t : agentlib::background_task_manager::get_instance().list_tasks()) {
			agentlib::vfs_file_info info;
			info.uri = t.result_vfs_uri;
			info.type = 'F';
			info.details = std::format("{} ({}) — {}",
			                           t.tool_name,
			                           agentlib::background_task_manager::status_to_string(t.status),
			                           agentlib::background_task_manager::format_progress(t.progress_current, t.progress_total, t.progress_label));
			results.push_back(info);
		}
		return results;
	}

	std::vector<agentlib::vfs_file_info> results;
	std::map<std::string, bool> seen;

	std::lock_guard<std::mutex> lock(generators_mutex_);

	auto process_path = [&](const std::string &p, size_t size, size_t lines) {
		if (!norm_prefix.empty() && !p.starts_with(norm_prefix)) {
			return;
		}

		std::string_view remainder = p;
		if (!norm_prefix.empty()) {
			remainder = remainder.substr(norm_prefix.length());
		}

		if (remainder.empty()) {
			return;
		}

		size_t slash_pos = remainder.find('/');
		if (slash_pos != std::string_view::npos) {
			std::string dir_name = std::string(remainder.substr(0, slash_pos));
			std::string dir_rel_path = norm_prefix + dir_name;
			std::string dir_uri = "system://" + dir_rel_path + "/";

			if (!seen[dir_uri]) {
				seen[dir_uri] = true;
				agentlib::vfs_file_info info;
				info.uri = dir_uri;
				info.type = 'D';
				info.size = 0;
				info.size_in_lines = 0;

				auto dit = descriptions_.find(dir_rel_path);
				if (dit == descriptions_.end()) {
					dit = descriptions_.find(dir_rel_path + "/");
				}
				if (dit != descriptions_.end()) {
					info.details = dit->second;
				} else if (dir_name == "languages") {
					info.details = "Directory containing language-specific development guidelines and standards.";
				} else if (dir_name == "workflows") {
					info.details = "Directory containing subagent and system workflow guidelines.";
				} else if (dir_name == "tool-families") {
					info.details = "Directory containing tool family activation guides and member tool specifications.";
				} else if (dir_name == "project") {
					info.details = "Directory containing project-level build status, diagnostics, and workspace information.";
				} else if (dir_name == "tasks") {
					info.details = "Directory containing live background task status (system://tasks/index.md) and task outputs (system://tasks/<task_id>.md).";
				}
				results.push_back(info);
			}
		} else {
			std::string file_uri = "system://" + p;
			if (!seen[file_uri]) {
				seen[file_uri] = true;
				agentlib::vfs_file_info info;
				info.uri = file_uri;
				info.type = 'F';
				info.size = size;
				info.size_in_lines = lines;

				auto dit = descriptions_.find(p);
				if (dit != descriptions_.end()) {
					info.details = dit->second;
				}
				results.push_back(info);
			}
		}
	};

	// 1. Process dynamic generator URIs
	for (const auto &[p, fn] : generators_) {
		size_t size = 0;
		size_t lines = 0;
		if (fn) {
			std::string gen_content = fn("");
			size = gen_content.size();
			lines = std::count(gen_content.begin(), gen_content.end(), '\n') + 1;
		}
		process_path(p, size, lines);
	}

	// 1b. Surface registered dynamic subtree directories (e.g. `verilog/design/` under `verilog/`)
	for (const auto &[prefix, _] : subtree_handlers_) {
		process_path(prefix, 0, 0);
	}

	// 2. Process embedded static docs URIs
	const auto &docs = get_embedded_system_docs();
	for (const auto &[p, content] : docs) {
		size_t lines = std::count(content.begin(), content.end(), '\n') + 1;
		process_path(p, content.size(), lines);
	}

	return results;
}

} // namespace turbostar
