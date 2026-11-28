#pragma once

#include "agentlib/virtual_file_system.h"
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace turbostar {

using vfs_generator_fn = std::function<std::string(const std::string &query)>;

/**
 * @brief Extension handler for dynamic system:// directory subtrees (e.g. system://subagents/).
 *
 * Allows optional agent/LLM subsystems to register dynamic VFS subtrees without creating
 * a hard link-time dependency from system_vfs_provider to ai_agent/subagent_manager/mcp_manager.
 */
struct dynamic_subtree_handler {
	std::function<bool(const std::string &path)> exists;
	std::function<std::optional<agentlib::vfs_file_handle>(const std::string &path, const std::string &query)> read_file;
	std::function<std::optional<agentlib::vfs_file_info>(const std::string &clean_path)> get_file_info;
	std::function<std::vector<agentlib::vfs_file_info>(const std::string &norm_prefix)> list_directory;
};

/**
 * @brief VFS provider for the system:// scheme.
 * Serves embedded static markdown documents (e.g. system://languages/cpp23.md)
 * and dynamic runtime generators (e.g. system://agents.md, system://tools.md, system://tools_detailed.md, system://mcp.md).
 */
class system_vfs_provider : public agentlib::vfs_provider
{
      public:
	using extension_registrar_fn = std::function<void(system_vfs_provider &)>;

	system_vfs_provider();
	~system_vfs_provider() override = default;

	bool exists(const std::string &uri) const override;
	std::optional<agentlib::vfs_file_handle> read_file(const std::string &uri) override;
	std::optional<agentlib::vfs_file_info> get_file_info(const std::string &uri) const override;
	std::vector<agentlib::vfs_file_info> list_directory(const std::string &prefix) const override;

	/**
	 * @brief Registers a dynamic file generator for a system URI.
	 */
	void register_generator(const std::string &path, vfs_generator_fn generator);

	/**
	 * @brief Registers a human-readable purpose description ("when to read this file") for a system URI.
	 */
	void register_description(const std::string &path, std::string description);

	/**
	 * @brief Registers a dynamic subtree handler for paths under a directory prefix (e.g. "subagents/").
	 */
	void register_subtree_handler(const std::string &prefix, dynamic_subtree_handler handler);

	/**
	 * @brief Registers a global extension callback invoked by every system_vfs_provider constructor.
	 * Used by optional subsystems (e.g. system_vfs_agent_extensions.cpp) so standalone binaries
	 * that link libagentlib with link_with (not link_whole) do not pull in LLM/A2A/YAML code.
	 */
	static void register_extension_registrar(extension_registrar_fn registrar);

      private:
	std::string resolve_path(const std::string &uri, std::string *out_query = nullptr) const;

	/*
	 * generators_mutex_ protects generators_, descriptions_, and subtree_handlers_ from concurrent modification.
	 * Locking Rules:
	 * - Read or write lock acquired when accessing or modifying registered generator lambdas, descriptions, or subtree handlers.
	 * - Never held while invoking external callbacks that may re-enter the VFS.
	 */
	mutable std::mutex generators_mutex_;
	std::map<std::string, vfs_generator_fn> generators_;
	std::map<std::string, std::string> descriptions_;
	std::map<std::string, dynamic_subtree_handler> subtree_handlers_;
};

} // namespace turbostar
