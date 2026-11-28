#include "vfs/system_vfs_provider.h"
#include "agentlib/ai_agent.h"
#include "agentlib/skill_manager.h"
#include "agentlib/subagent_manager.h"
#include "fs_utils.h"
#include "mcp/mcp_manager.h"
#include "utf8.h"
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

namespace turbostar {

namespace {

bool contains_case_insensitive_ext(const std::string &haystack, const std::string &needle)
{
	if (needle.empty()) {
		return true;
	}
	auto it = std::search(
		haystack.begin(), haystack.end(),
		needle.begin(), needle.end(),
		[](char ch1, char ch2) { return utf8::to_lower(ch1) == utf8::to_lower(ch2); }
	);
	return it != haystack.end();
}

std::string generate_subagents_index(const std::string &query)
{
	auto agents = agentlib::ai_agent::get_all_active_agents();
	std::stringstream ss;
	ss << "# Active & Recent Subagents\n\n";
	ss << "| ID | Name / Role | Status | Model | Task Summary |\n";
	ss << "| --- | ----------- | ------ | ----- | ------------ |\n";

	int count = 0;
	for (const auto &agent : agents) {
		if (!agent) {
			continue;
		}
		int id = agent->get_id();
		std::string name = agent->get_name();
		std::string status_str = agentlib::agent_status_to_string(agent->get_status());
		std::string model_name = agent->get_model() ? agent->get_model()->get_name() : "default";
		std::string task = agent->get_task_description();

		if (!query.empty() && !contains_case_insensitive_ext(std::format("{} {} {} {}", id, name, task, status_str), query)) {
			continue;
		}

		std::string short_task = task.length() > 60 ? std::format("{}...", task.substr(0, 57)) : task;
		ss << std::format("| [`{}`](system://subagents/{}.md) | `{}` | `{}` | {} | {} |\n",
		                  id, id, name, status_str, model_name, short_task);

		count++;
	}

	if (count == 0) {
		if (!query.empty()) {
			return "No subagents match the query.";
		}
		return "No active or recent subagents found.";
	}

	return ss.str();
}

std::string generate_subagent_summary(int id)
{
	auto agent = agentlib::ai_agent::find_agent_by_id(id);
	if (!agent) {
		std::string archive_path = std::format("{}/agents/{}/status.md", fs_utils::get_project_cache_root(), id);
		if (std::filesystem::exists(archive_path)) {
			std::ifstream in(archive_path);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}
		return std::format("Subagent ID {} was not found or has exited.", id);
	}

	std::stringstream ss;
	ss << std::format("# Subagent {} ({})\n\n", id, agent->get_name());
	ss << std::format("- **Subagent ID**: `{}`\n", id);
	ss << std::format("- **Role / Profile**: `{}`\n", agent->get_name());
	ss << std::format("- **Status**: `{}`\n", agentlib::agent_status_to_string(agent->get_status()));
	ss << std::format("- **Model**: `{}`\n", agent->get_model() ? agent->get_model()->get_name() : "default");
	if (agent->has_final_result()) {
		ss << std::format("- **Has Final Result**: Yes (`system://subagents/{}/final_result.md`)\n\n", id);
	} else {
		ss << "- **Has Final Result**: No\n\n";
	}

	ss << "## Target Task\n";
	ss << (agent->get_task_description().empty() ? "(none specified)" : agent->get_task_description()) << "\n\n";

	if (agent->has_final_result()) {
		ss << "## Final Result Output Summary\n";
		std::string res = agent->get_final_result();
		if (res.length() > 300) {
			ss << std::format("{}...\n*(Read [final_result.md](system://subagents/{}/final_result.md) for full result)*\n\n",
			                  res.substr(0, 300), id);
		} else {
			ss << res << "\n\n";
		}
	}

	ss << "## Navigation & Detailed Logs\n";
	ss << std::format("- [Final Result Output](system://subagents/{}/final_result.md)\n", id);
	ss << std::format("- [Full Execution Transcript](system://subagents/{}/transcript.md)\n", id);

	return ss.str();
}

std::string generate_subagent_final_result(int id)
{
	auto agent = agentlib::ai_agent::find_agent_by_id(id);
	if (!agent) {
		std::string archive_path = std::format("{}/agents/{}/final_result.md", fs_utils::get_project_cache_root(), id);
		if (std::filesystem::exists(archive_path)) {
			std::ifstream in(archive_path);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}
		return std::format("Subagent ID {} was not found or has exited.", id);
	}

	if (!agent->has_final_result()) {
		return std::format("Subagent {} ({}) has not reported a final result yet.", id, agent->get_name());
	}

	return std::format("# Final Result for Subagent {} ({})\n\n{}\n", id, agent->get_name(), agent->get_final_result());
}

std::string generate_subagent_transcript(int id, const std::string &query)
{
	auto agent = agentlib::ai_agent::find_agent_by_id(id);
	if (!agent) {
		std::string archive_path = std::format("{}/agents/{}/transcript.md", fs_utils::get_project_cache_root(), id);
		if (std::filesystem::exists(archive_path)) {
			std::ifstream in(archive_path);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}
		return std::format("Subagent ID {} was not found or has exited.", id);
	}

	auto interactions = agent->get_interactions();
	std::stringstream ss;
	ss << std::format("# Execution Transcript for Subagent {} ({})\n\n", id, agent->get_name());

	if (interactions.empty()) {
		ss << std::format("No interaction turns recorded yet for subagent {}.\n", id);
		return ss.str();
	}

	int tail_count = 0;
	if (query.starts_with("tail=")) {
		try {
			tail_count = std::stoi(query.substr(5));
		} catch (...) {
			tail_count = 0;
		}
	}

	size_t start_idx = 0;
	if (tail_count > 0 && static_cast<size_t>(tail_count) < interactions.size()) {
		start_idx = interactions.size() - static_cast<size_t>(tail_count);
	}

	for (size_t i = start_idx; i < interactions.size(); ++i) {
		const auto &inter = interactions[i];
		std::string raw = inter ? inter->get_raw_text() : "";
		if (!query.empty() && !query.starts_with("tail=") && !contains_case_insensitive_ext(raw, query)) {
			continue;
		}
		ss << std::format("### Turn {}\n{}\n\n", i + 1, raw);
	}

	return ss.str();
}

void register_agent_vfs_extensions(system_vfs_provider &provider)
{
	// 1. Dynamic Generator: system://agents.md
	provider.register_generator("agents.md", [](const std::string &) -> std::string {
		auto &sm = agentlib::subagent_manager::get_instance();
		auto agents = sm.get_subagents();
		std::string out = "# Available Subagents\n\n";
		out += "| Subagent Name | Description |\n";
		out += "| :--- | :--- |\n";
		for (const auto &sa : agents) {
			out += std::format("| `{}` | {} |\n", sa.name, sa.description);
		}
		return out;
	});

	// 2. Dynamic Generator: system://mcp.md
	provider.register_generator("mcp.md", [](const std::string &) -> std::string {
		auto &mcp = agentlib::mcp_manager::get_instance();
		auto servers = mcp.get_servers();
		std::string out = "# Configured MCP Servers\n\n";
		out += "| Server Name | Status |\n";
		out += "| :--- | :--- |\n";
		for (const auto &s : servers) {
			if (s) {
				out += std::format("| `{}` | {} |\n", s->get_name(), s->is_enabled() ? "Enabled" : "Disabled");
			}
		}
		return out;
	});

	// 3. Dynamic Generator: system://skills.md
	provider.register_generator("skills.md", [](const std::string &query) -> std::string {
		auto &skills = agentlib::skill_manager::get_instance().get_skills();
		std::stringstream ss;
		ss << "# Available Agent Skills\n\n";
		ss << "| Skill Name | URI | Description |\n";
		ss << "| ---------- | --- | ----------- |\n";
		int count = 0;
		for (const auto &s : skills) {
			if (s.visible) {
				if (!query.empty() && !contains_case_insensitive_ext(std::format("{} {}", s.name, s.description), query)) {
					continue;
				}
				ss << std::format("| `{}` | `{}` | {} |\n", s.name, s.uri, s.description);
				count++;
			}
		}
		if (count == 0) {
			if (!query.empty()) {
				return "No skills match the query.";
			}
			return "No skills are currently available.";
		}
		return ss.str();
	});

	// 4. Dynamic Generator: system://subagents.md
	provider.register_generator("subagents.md", [](const std::string &query) -> std::string {
		return generate_subagents_index(query);
	});

	// 5. Dynamic Subtree: system://subagents/...
	dynamic_subtree_handler subagents_handler;
	subagents_handler.exists = [](const std::string & /*path*/) -> bool {
		return true;
	};
	subagents_handler.read_file = [](const std::string &path,
	                                 const std::string &query) -> std::optional<agentlib::vfs_file_handle> {
		std::string sub = path.substr(10);
		size_t slash = sub.find('/');
		if (slash != std::string::npos) {
			std::string id_str = sub.substr(0, slash);
			std::string target_file = sub.substr(slash + 1);
			try {
				int id = std::stoi(id_str);
				if (target_file == "final_result.md") {
					std::string content = generate_subagent_final_result(id);
					return std::make_shared<agentlib::string_content_buffer>(std::move(content));
				}
				if (target_file == "transcript.md") {
					std::string content = generate_subagent_transcript(id, query);
					return std::make_shared<agentlib::string_content_buffer>(std::move(content));
				}
			} catch (...) {
			}
		} else if (sub.ends_with(".md")) {
			std::string id_str = sub.substr(0, sub.length() - 3);
			try {
				int id = std::stoi(id_str);
				std::string content = generate_subagent_summary(id);
				return std::make_shared<agentlib::string_content_buffer>(std::move(content));
			} catch (...) {
			}
		}
		return std::nullopt;
	};
	subagents_handler.get_file_info = [](const std::string &clean_path) -> std::optional<agentlib::vfs_file_info> {
		if (clean_path == "subagents") {
			agentlib::vfs_file_info info;
			info.uri = "system://subagents/";
			info.type = 'D';
			info.details = "Directory containing active subagent dashboards, final results, and execution transcripts.";
			return info;
		}
		if (clean_path == "subagents.md") {
			std::string content = generate_subagents_index("");
			agentlib::vfs_file_info info;
			info.uri = "system://subagents.md";
			info.type = 'F';
			info.size = content.size();
			info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
			info.details = "Read to check summary index of all active and recent subagents.";
			return info;
		}
		if (clean_path.starts_with("subagents/")) {
			std::string sub = clean_path.substr(10);
			if (sub.ends_with("/")) {
				sub = sub.substr(0, sub.length() - 1);
			}
			size_t slash = sub.find('/');
			if (slash != std::string::npos) {
				std::string id_str = sub.substr(0, slash);
				std::string file_str = sub.substr(slash + 1);
				try {
					int id = std::stoi(id_str);
					if (file_str == "final_result.md") {
						std::string content = generate_subagent_final_result(id);
						agentlib::vfs_file_info info;
						info.uri = std::format("system://subagents/{}/final_result.md", id);
						info.type = 'F';
						info.size = content.size();
						info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
						info.details = std::format("Output of report_final_result tool call for subagent {}", id);
						return info;
					}
					if (file_str == "transcript.md") {
						std::string content = generate_subagent_transcript(id, "");
						agentlib::vfs_file_info info;
						info.uri = std::format("system://subagents/{}/transcript.md", id);
						info.type = 'F';
						info.size = content.size();
						info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
						info.details = std::format("Step-by-step execution transcript for subagent {}", id);
						return info;
					}
				} catch (...) {
				}
			} else if (sub.ends_with(".md")) {
				std::string id_str = sub.substr(0, sub.length() - 3);
				try {
					int id = std::stoi(id_str);
					std::string content = generate_subagent_summary(id);
					agentlib::vfs_file_info info;
					info.uri = std::format("system://subagents/{}.md", id);
					info.type = 'F';
					info.size = content.size();
					info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
					info.details = std::format("Status dashboard & summary for subagent {}", id);
					return info;
				} catch (...) {
				}
			} else {
				try {
					int id = std::stoi(sub);
					agentlib::vfs_file_info info;
					info.uri = std::format("system://subagents/{}/", id);
					info.type = 'D';
					info.details = std::format("Directory for subagent {}", id);
					return info;
				} catch (...) {
				}
			}
		}
		return std::nullopt;
	};
	subagents_handler.list_directory = [](const std::string &norm_prefix) -> std::vector<agentlib::vfs_file_info> {
		if (norm_prefix == "subagents/") {
			std::vector<agentlib::vfs_file_info> results;
			auto active_agents = agentlib::ai_agent::get_all_active_agents();
			for (const auto &ag : active_agents) {
				if (!ag) {
					continue;
				}
				int id = ag->get_id();
				std::string status_str = agentlib::agent_status_to_string(ag->get_status());

				agentlib::vfs_file_info dir_info;
				dir_info.uri = std::format("system://subagents/{}/", id);
				dir_info.type = 'D';
				dir_info.size = 0;
				dir_info.size_in_lines = 0;
				dir_info.details = std::format("Subagent {} ({}) - Status: {}", id, ag->get_name(), status_str);
				results.push_back(dir_info);

				std::string content = generate_subagent_summary(id);
				agentlib::vfs_file_info file_info;
				file_info.uri = std::format("system://subagents/{}.md", id);
				file_info.type = 'F';
				file_info.size = content.size();
				file_info.size_in_lines = std::count(content.begin(), content.end(), '\n') + 1;
				file_info.details = std::format("Status dashboard & summary for subagent {}", id);
				results.push_back(file_info);
			}
			return results;
		}
		if (norm_prefix.starts_with("subagents/")) {
			std::string sub = norm_prefix.substr(10);
			if (sub.ends_with("/")) {
				sub = sub.substr(0, sub.length() - 1);
			}
			try {
				int id = std::stoi(sub);
				std::vector<agentlib::vfs_file_info> results;

				std::string fr_content = generate_subagent_final_result(id);
				agentlib::vfs_file_info fr_info;
				fr_info.uri = std::format("system://subagents/{}/final_result.md", id);
				fr_info.type = 'F';
				fr_info.size = fr_content.size();
				fr_info.size_in_lines = std::count(fr_content.begin(), fr_content.end(), '\n') + 1;
				fr_info.details = std::format("Output of report_final_result tool call for subagent {}", id);
				results.push_back(fr_info);

				std::string tr_content = generate_subagent_transcript(id, "");
				agentlib::vfs_file_info tr_info;
				tr_info.uri = std::format("system://subagents/{}/transcript.md", id);
				tr_info.type = 'F';
				tr_info.size = tr_content.size();
				tr_info.size_in_lines = std::count(tr_content.begin(), tr_content.end(), '\n') + 1;
				tr_info.details = std::format("Step-by-step execution transcript for subagent {}", id);
				results.push_back(tr_info);

				return results;
			} catch (...) {
			}
		}
		return {};
	};
	provider.register_subtree_handler("subagents/", std::move(subagents_handler));
}

struct system_vfs_agent_ext_registrar {
	system_vfs_agent_ext_registrar()
	{
		system_vfs_provider::register_extension_registrar(register_agent_vfs_extensions);
	}
};

static system_vfs_agent_ext_registrar g_system_vfs_agent_ext_registrar;

} // namespace

} // namespace turbostar
