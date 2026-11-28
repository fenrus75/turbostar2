#include "vfs/github_vfs_provider.h"
#include <algorithm>
#include <cstdlib>
#include <curl/curl.h>
#include <format>
#include <nlohmann/json.hpp>

namespace agentlib
{

namespace
{

struct curl_global_guard {
	curl_global_guard()
	{
		curl_global_init(CURL_GLOBAL_DEFAULT);
	}
	~curl_global_guard()
	{
		curl_global_cleanup();
	}
};

static curl_global_guard g_curl_global_guard;

size_t curl_write_callback(void *contents, size_t size, size_t nmemb, void *userp)
{
	size_t realsize = size * nmemb;
	auto *mem = static_cast<std::string *>(userp);
	mem->append(static_cast<const char *>(contents), realsize);
	return realsize;
}

} // namespace

bool github_vfs_provider::exists(const std::string &uri) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return exists_unlocked(uri);
}

bool github_vfs_provider::exists_unlocked(const std::string &uri) const
{
	return get_file_info_unlocked(uri).has_value();
}

std::optional<vfs_file_handle> github_vfs_provider::read_file(const std::string &uri)
{
	std::lock_guard<std::mutex> lock(mutex_);
	auto parsed = parse_uri(uri);
	if (!parsed || parsed->is_user_only || parsed->is_repo_root) {
		return std::nullopt;
	}

	std::string branch = parsed->branch;
	if (branch.empty()) {
		branch = get_default_branch(parsed->owner, parsed->repo);
	}

	std::string cache_key = std::format("github://{}/{}@{}/{}", parsed->owner, parsed->repo, branch, parsed->path);

	auto cached = cache_get(cache_key);
	if (cached) {
		return std::make_shared<string_content_buffer>(*cached);
	}

	std::string url =
	    std::format("https://raw.githubusercontent.com/{}/{}/{}/{}", parsed->owner, parsed->repo, branch, parsed->path);
	int status = 0;
	std::string body = http_get(url, status);
	if (status == 200) {
		cache_put(cache_key, body);
		return std::make_shared<string_content_buffer>(body);
	}

	return std::nullopt;
}

std::optional<vfs_file_info> github_vfs_provider::get_file_info(const std::string &uri) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return get_file_info_unlocked(uri);
}

std::optional<vfs_file_info> github_vfs_provider::get_file_info_unlocked(const std::string &uri) const
{
	auto parsed = parse_uri(uri);
	if (!parsed) {
		return std::nullopt;
	}

	if (parsed->is_user_only || parsed->is_repo_root) {
		return vfs_file_info{uri, 0, 'D', 0};
	}

	std::string branch = parsed->branch;
	if (branch.empty()) {
		branch = get_default_branch(parsed->owner, parsed->repo);
	}

	// First, check if the parent directory is already cached
	std::string parent_uri = std::format("github://{}/{}", parsed->owner, parsed->repo);
	if (!parsed->branch.empty()) {
		parent_uri += std::format("@{}", branch);
	}
	parent_uri += "/";

	size_t last_slash = parsed->path.rfind('/');
	if (last_slash != std::string::npos) {
		parent_uri += parsed->path.substr(0, last_slash + 1);
	}

	auto dir_it = dir_cache_.find(parent_uri);
	if (dir_it != dir_cache_.end()) {
		for (const auto &item : dir_it->second) {
			if (item.uri == uri || item.uri == uri + "/") {
				return item;
			}
		}
	}

	// Direct lookup if not cached
	std::string url =
	    std::format("https://api.github.com/repos/{}/{}/contents/{}?ref={}", parsed->owner, parsed->repo, parsed->path, branch);
	int status = 0;
	std::string body = http_get(url, status);
	if (status == 200) {
		try {
			auto j = nlohmann::json::parse(body);
			if (j.is_array()) {
				return vfs_file_info{uri, 0, 'D', 0};
			} else if (j.is_object()) {
				size_t size = j.value("size", 0UL);
				std::string type_str = j.value("type", "file");
				char type = (type_str == "dir") ? 'D' : 'F';
				return vfs_file_info{uri, size, type, 0};
			}
		} catch (const std::exception &) {
			// Log silently
		}
	}

	return std::nullopt;
}

std::vector<vfs_file_info> github_vfs_provider::list_directory(const std::string &prefix) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	auto parsed = parse_uri(prefix);
	if (!parsed) {
		return {};
	}

	std::string norm_prefix = prefix;
	if (!norm_prefix.empty() && norm_prefix.back() != '/') {
		norm_prefix += '/';
	}

	auto it = dir_cache_.find(norm_prefix);
	if (it != dir_cache_.end()) {
		return it->second;
	}

	std::vector<vfs_file_info> results;

	if (parsed->is_user_only) {
		std::string url = std::format("https://api.github.com/users/{}/repos", parsed->owner);
		int status = 0;
		std::string body = http_get(url, status);
		if (status == 200) {
			try {
				auto j = nlohmann::json::parse(body);
				if (j.is_array()) {
					for (const auto &repo : j) {
						std::string repo_name = repo.at("name").get<std::string>();
						std::string item_uri = std::format("{}{}", norm_prefix, repo_name);
						results.push_back(vfs_file_info{item_uri, 0, 'D', 0});
					}
				}
			} catch (const std::exception &) {
				// Log silently
			}
		}
	} else {
		std::string branch = parsed->branch;
		if (branch.empty()) {
			branch = get_default_branch(parsed->owner, parsed->repo);
		}

		std::string url = std::format("https://api.github.com/repos/{}/{}/contents/{}?ref={}", parsed->owner,
		                              parsed->repo, parsed->path, branch);
		int status = 0;
		std::string body = http_get(url, status);
		if (status == 200) {
			try {
				auto j = nlohmann::json::parse(body);
				if (j.is_array()) {
					for (const auto &item : j) {
						std::string name = item.value("name", "");
						std::string item_type_str = item.value("type", "file");
						char type = (item_type_str == "dir") ? 'D' : 'F';
						size_t size = item.value("size", 0UL);

						std::string item_uri = std::format("{}{}", norm_prefix, name);
						results.push_back(vfs_file_info{item_uri, size, type, 0});
					}
				}
			} catch (const std::exception &) {
				// Log silently
			}
		}
	}

	if (!results.empty()) {
		dir_cache_[norm_prefix] = results;
	}

	return results;
}

std::optional<github_vfs_provider::github_uri> github_vfs_provider::parse_uri(const std::string &uri) const
{
	if (!uri.starts_with("github://")) {
		return std::nullopt;
	}

	std::string inner = uri.substr(9);
	while (!inner.empty() && inner.front() == '/') {
		inner = inner.substr(1);
	}
	while (!inner.empty() && inner.back() == '/') {
		inner.pop_back();
	}

	if (inner.empty()) {
		return std::nullopt;
	}

	github_uri res;
	size_t slash1 = inner.find('/');
	if (slash1 == std::string::npos) {
		res.owner = inner;
		res.is_user_only = true;
		return res;
	}

	res.owner = inner.substr(0, slash1);
	std::string repo_part = inner.substr(slash1 + 1);

	size_t slash2 = repo_part.find('/');
	std::string repo_name_with_branch;
	if (slash2 == std::string::npos) {
		repo_name_with_branch = repo_part;
		res.is_repo_root = true;
	} else {
		repo_name_with_branch = repo_part.substr(0, slash2);
		res.path = repo_part.substr(slash2 + 1);
	}

	size_t at_pos = repo_name_with_branch.find('@');
	if (at_pos != std::string::npos) {
		res.repo = repo_name_with_branch.substr(0, at_pos);
		res.branch = repo_name_with_branch.substr(at_pos + 1);
	} else {
		res.repo = repo_name_with_branch;
	}

	return res;
}

std::string github_vfs_provider::http_get(const std::string &url, int &out_status) const
{
	out_status = 0;
	if (!url.starts_with("https://")) {
		return "";
	}

	CURL *curl = curl_easy_init();
	if (!curl) {
		out_status = -1;
		return "";
	}

	std::string response_data;

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "Turbostar/1.0");

	const char *in_testsuite = std::getenv("TURBOSTAR_IN_TESTSUITE");
	if (in_testsuite && std::string(in_testsuite) == "1") {
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 500L);
		curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
	} else {
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
		curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
	}

	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_callback);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_data);

	struct curl_slist *headers = nullptr;
	const char *token = std::getenv("GITHUB_TOKEN");
	if (token) {
		std::string auth_header = std::format("Authorization: Bearer {}", token);
		headers = curl_slist_append(headers, auth_header.c_str());
	}

	if (headers) {
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	}

	CURLcode res = curl_easy_perform(curl);
	if (res == CURLE_OK) {
		long http_code = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
		out_status = static_cast<int>(http_code);
	} else {
		out_status = -1;
	}

	if (headers) {
		curl_slist_free_all(headers);
	}
	curl_easy_cleanup(curl);

	return response_data;
}

std::string github_vfs_provider::get_default_branch(const std::string &owner, const std::string &repo) const
{
	std::string key = std::format("{}/{}", owner, repo);
	auto it = branch_cache_.find(key);
	if (it != branch_cache_.end()) {
		return it->second;
	}

	std::string url = std::format("https://api.github.com/repos/{}/{}", owner, repo);
	int status = 0;
	std::string body = http_get(url, status);
	if (status == 200) {
		try {
			auto j = nlohmann::json::parse(body);
			if (j.contains("default_branch")) {
				std::string db = j.at("default_branch").get<std::string>();
				branch_cache_[key] = db;
				return db;
			}
		} catch (const std::exception &) {
			// Log silently
		}
	}

	return "main";
}

std::optional<std::string> github_vfs_provider::cache_get(const std::string &key) const
{
	auto it = file_cache_.find(key);
	if (it != file_cache_.end()) {
		update_lru(key);
		return it->second;
	}
	return std::nullopt;
}

void github_vfs_provider::cache_put(const std::string &key, const std::string &data) const
{
	if (file_cache_.size() >= 50) {
		if (!file_lru_.empty()) {
			std::string old_key = file_lru_.front();
			file_cache_.erase(old_key);
			file_lru_.erase(file_lru_.begin());
		}
	}
	file_cache_[key] = data;
	update_lru(key);
}

void github_vfs_provider::update_lru(const std::string &key) const
{
	auto it = std::find(file_lru_.begin(), file_lru_.end(), key);
	if (it != file_lru_.end()) {
		file_lru_.erase(it);
	}
	file_lru_.push_back(key);
}

namespace
{

struct github_vfs_provider_registrar {
	github_vfs_provider_registrar()
	{
		virtual_file_system::register_default_provider_factory(
		    "github", []() { return std::make_shared<github_vfs_provider>(); });
	}
};

static github_vfs_provider_registrar g_github_vfs_provider_registrar;

} // namespace

} // namespace agentlib
