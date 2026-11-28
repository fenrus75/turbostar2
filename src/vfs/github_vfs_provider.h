#pragma once

#include "agentlib/virtual_file_system.h"
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace agentlib
{

/**
 * @brief VFS provider for the github:// scheme backed by libcurl and the GitHub REST/raw APIs.
 *
 * Kept in its own translation unit and self-registered with virtual_file_system so
 * standalone static binaries (e.g. turbostar-verilog) that do not link libagentlib with
 * link_whole do not pull in libcurl or OpenSSL.
 */
class github_vfs_provider : public vfs_provider
{
      public:
	github_vfs_provider() = default;
	~github_vfs_provider() override = default;

	bool exists(const std::string &uri) const override;
	std::optional<vfs_file_handle> read_file(const std::string &uri) override;
	std::optional<vfs_file_info> get_file_info(const std::string &uri) const override;
	std::vector<vfs_file_info> list_directory(const std::string &prefix) const override;

      private:
	struct github_uri {
		std::string owner;
		std::string repo;
		std::string branch;
		std::string path;
		bool is_user_only{false};
		bool is_repo_root{false};
	};

	std::optional<github_uri> parse_uri(const std::string &uri) const;

	std::string http_get(const std::string &url, int &out_status) const;
	std::string get_default_branch(const std::string &owner, const std::string &repo) const;

	std::optional<vfs_file_info> get_file_info_unlocked(const std::string &uri) const;
	bool exists_unlocked(const std::string &uri) const;

	std::optional<std::string> cache_get(const std::string &key) const;
	void cache_put(const std::string &key, const std::string &data) const;
	void update_lru(const std::string &key) const;

	mutable std::map<std::string, std::string> file_cache_;
	mutable std::vector<std::string> file_lru_;
	mutable std::map<std::string, std::vector<vfs_file_info>> dir_cache_;
	mutable std::map<std::string, std::string> branch_cache_;
	/*
	 * mutex_ protects the internal GitHub VFS cache maps and LRU lists (file_cache_,
	 * file_lru_, dir_cache_, branch_cache_).
	 * Locking Rules:
	 * - Held briefly when querying or putting items into the VFS cache, or updating the LRU.
	 */
	mutable std::mutex mutex_;
};

} // namespace agentlib
