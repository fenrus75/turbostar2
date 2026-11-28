/*
 * Optional VFS providers split out of virtual_file_system.cpp:
 * - src/vfs/github_vfs_provider.{h,cpp}: github:// VFS provider backed by libcurl.
 * - src/vfs/images_vfs_provider.{h,cpp}: images:// VFS provider backed by images::image_manager (libcrypto).
 * Both self-register via virtual_file_system::register_default_provider_factory().
 */
#include "vfs/system_vfs_provider.h"
#include "virtual_file_system.h"
#include "fs_utils.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <nlohmann/json.hpp>
#include <sys/mman.h>
#include <set>
#include <sys/stat.h>

#include <unistd.h>

namespace agentlib
{

namespace
{

std::mutex &default_provider_factories_mutex()
{
	static std::mutex mtx;
	return mtx;
}

std::vector<std::pair<std::string, virtual_file_system::provider_factory_fn>> &default_provider_factories()
{
	static std::vector<std::pair<std::string, virtual_file_system::provider_factory_fn>> factories;
	return factories;
}

} // namespace

static size_t count_lines(const void *data, size_t size)
{
	if (size == 0 || !data) {
		return 0;
	}

	size_t lines = 0;
	const char *p = static_cast<const char *>(data);
	const char *end = p + size;

	while (p < end) {
		const char *next = static_cast<const char *>(memchr(p, '\n', end - p));
		if (next == nullptr) {
			break;
		}
		lines++;
		p = next + 1;
	}

	if (size > 0 && *(end - 1) != '\n') {
		lines++;
	}

	return lines;
}

mmap_handle::~mmap_handle()
{
	if (data && data != MAP_FAILED && size > 0) {
		if (type == 'F') {
			munmap(data, size);
		} else if (type == 'M') {
			free(data);
		}
	}
}

void memory_vfs_provider::ensure_directories_exist(const std::string &file_uri)
{
	size_t scheme_pos = file_uri.find("://");
	if (scheme_pos == std::string::npos)
		return;

	size_t start = scheme_pos + 3;
	size_t slash_pos;

	while ((slash_pos = file_uri.find('/', start)) != std::string::npos) {
		std::string dir_uri = file_uri.substr(0, slash_pos + 1);

		if (!mounts_.contains(dir_uri)) {
			auto handle = std::make_shared<mmap_handle>();
			handle->type = 'D';
			mounts_[dir_uri] = std::move(handle);
		}
		start = slash_pos + 1;
	}
}

bool memory_vfs_provider::mount_file(const std::string &uri, const std::string &disk_path)
{
	int fd = open(disk_path.c_str(), O_RDONLY);
	if (fd < 0) {
		return false;
	}

	struct stat sb;
	if (fstat(fd, &sb) < 0) {
		close(fd);
		return false;
	}

	if (sb.st_size == 0) {
		close(fd);
		auto handle = std::make_shared<mmap_handle>();
		handle->size = 0;
		mounts_[uri] = std::move(handle);
		return true;
	}

	void *mapped = mmap(nullptr, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);

	if (mapped == MAP_FAILED) {
		return false;
	}

	auto handle = std::make_shared<mmap_handle>();
	handle->data = mapped;
	handle->size = sb.st_size;
	handle->type = 'F';
	handle->size_in_lines = count_lines(mapped, sb.st_size);

	ensure_directories_exist(uri);
	mounts_[uri] = std::move(handle);
	return true;
}

bool memory_vfs_provider::mount_buffer(const std::string &uri, const std::string &buffer)
{
	auto handle = std::make_shared<mmap_handle>();
	handle->type = 'M';
	handle->size = buffer.size();

	if (handle->size > 0) {
		handle->data = malloc(handle->size);
		if (!handle->data)
			return false;
		memcpy(handle->data, buffer.data(), handle->size);
	}

	handle->size_in_lines = count_lines(handle->data, handle->size);

	ensure_directories_exist(uri);
	mounts_[uri] = std::move(handle);
	return true;
}

void memory_vfs_provider::unmount_file(const std::string &uri)
{
	mounts_.erase(uri);
}

void memory_vfs_provider::unmount_prefix(const std::string &prefix)
{
	auto it = mounts_.lower_bound(prefix);
	while (it != mounts_.end() && it->first.starts_with(prefix)) {
		it = mounts_.erase(it);
	}
}

bool memory_vfs_provider::exists(const std::string &uri) const
{
	return mounts_.contains(uri);
}

std::optional<vfs_file_handle> memory_vfs_provider::read_file(const std::string &uri)
{
	auto it = mounts_.find(uri);
	if (it != mounts_.end()) {
		return std::make_shared<mmap_content_buffer>(it->second);
	}
	return std::nullopt;
}

std::optional<vfs_file_info> memory_vfs_provider::get_file_info(const std::string &uri) const
{
	auto it = mounts_.find(uri);
	if (it != mounts_.end()) {
		char exposed_type = it->second->type;
		if (exposed_type == 'M') {
			exposed_type = 'F';
		}
		return vfs_file_info{uri, it->second->size, exposed_type, it->second->size_in_lines};
	}
	return std::nullopt;
}

std::vector<vfs_file_info> memory_vfs_provider::list_directory(const std::string &prefix) const
{
	std::vector<vfs_file_info> results;
	auto it = mounts_.lower_bound(prefix);
	while (it != mounts_.end() && it->first.starts_with(prefix)) {
		char exposed_type = it->second->type;
		if (exposed_type == 'M') {
			exposed_type = 'F';
		}
		results.push_back({it->first, it->second->size, exposed_type, it->second->size_in_lines});
		++it;
	}
	return results;
}

void virtual_file_system::register_default_provider_factory(std::string scheme, provider_factory_fn factory)
{
	std::lock_guard<std::mutex> lock(default_provider_factories_mutex());
	default_provider_factories().emplace_back(std::move(scheme), std::move(factory));
}

virtual_file_system::virtual_file_system()
{
	default_provider_ = std::make_shared<memory_vfs_provider>();
	register_provider("skills", default_provider_);
	register_provider("agent", default_provider_);

	auto file_prov = std::make_shared<file_vfs_provider>();
	register_provider("file", file_prov);

	auto tmp_prov = std::make_shared<file_vfs_provider>("tmp");
	register_provider("tmp", tmp_prov);

	auto system_prov = std::make_shared<turbostar::system_vfs_provider>();
	register_provider("system", system_prov);

	auto include_prov = std::make_shared<include_vfs_provider>();
	register_provider("include", include_prov);

	// Mount optional self-registered providers (e.g. github://, images://)
	std::vector<std::pair<std::string, provider_factory_fn>> factories_copy;
	{
		std::lock_guard<std::mutex> lock(default_provider_factories_mutex());
		factories_copy = default_provider_factories();
	}
	for (const auto &[scheme, factory] : factories_copy) {
		if (factory) {
			if (auto prov = factory()) {
				register_provider(scheme, std::move(prov));
			}
		}
	}
}


bool virtual_file_system::mount_file(const std::string &uri, const std::string &disk_path)
{
	return default_provider_->mount_file(uri, disk_path);
}

bool virtual_file_system::mount_buffer(const std::string &uri, const std::string &buffer)
{
	return default_provider_->mount_buffer(uri, buffer);
}

void virtual_file_system::unmount_file(const std::string &uri)
{
	default_provider_->unmount_file(uri);
}

void virtual_file_system::unmount_prefix(const std::string &prefix)
{
	default_provider_->unmount_prefix(prefix);
}

std::shared_ptr<vfs_provider> virtual_file_system::get_provider_for_uri(const std::string &uri) const
{
	size_t scheme_pos = uri.find("://");
	if (scheme_pos != std::string::npos) {
		std::string scheme = uri.substr(0, scheme_pos);
		auto it = providers_.find(scheme);
		if (it != providers_.end()) {
			return it->second;
		}
	} else if (uri.starts_with("include:")) {
		auto it = providers_.find("include");
		if (it != providers_.end()) {
			return it->second;
		}
	}
	return default_provider_;
}


bool virtual_file_system::exists(const std::string &uri) const
{
	if (default_provider_->exists(uri)) return true;
	return get_provider_for_uri(uri)->exists(uri);
}

std::optional<vfs_file_handle> virtual_file_system::read_file(const std::string &uri)
{
	if (default_provider_->exists(uri)) {
		return default_provider_->read_file(uri);
	}
	return get_provider_for_uri(uri)->read_file(uri);
}

std::optional<vfs_file_info> virtual_file_system::get_file_info(const std::string &uri) const
{
	if (default_provider_->exists(uri)) {
		return default_provider_->get_file_info(uri);
	}
	return get_provider_for_uri(uri)->get_file_info(uri);
}


std::vector<vfs_file_info> virtual_file_system::list_directory(const std::string &prefix) const
{
	auto res = get_provider_for_uri(prefix)->list_directory(prefix);
	auto def_res = default_provider_->list_directory(prefix);
	std::set<std::string> seen;
	for (const auto &item : res) {
		seen.insert(item.uri);
	}
	for (const auto &item : def_res) {
		if (seen.insert(item.uri).second) {
			res.push_back(item);
		}
	}
	return res;
}


void virtual_file_system::register_provider(const std::string &scheme, std::shared_ptr<vfs_provider> provider)
{
	providers_[scheme] = provider;
}

std::optional<vfs_write_handle> virtual_file_system::create_file(const std::string &uri)
{
	auto provider = get_provider_for_uri(uri);
	if (provider) {
		return provider->create_file(uri);
	}
	return std::nullopt;
}

std::string virtual_file_system::write_file(const std::string &uri, const void *data, size_t size)
{
	auto provider = get_provider_for_uri(uri);
	if (provider) {
		return provider->write_file(uri, data, size);
	}
	return "";
}

bool virtual_file_system::create_directory(const std::string &uri)
{
	auto provider = get_provider_for_uri(uri);
	if (provider) {
		return provider->create_directory(uri);
	}
	return false;
}

bool virtual_file_system::is_local_path_available(const std::string &uri) const
{
	if (uri.find("://") == std::string::npos) {
		return true;
	}
	auto provider = get_provider_for_uri(uri);
	if (provider) {
		return provider->is_local_path_available(uri);
	}
	return false;
}

std::string virtual_file_system::get_local_path(const std::string &uri) const
{
	if (uri.find("://") == std::string::npos) {
		return uri;
	}
	auto provider = get_provider_for_uri(uri);
	if (provider) {
		return provider->get_local_path(uri);
	}
	return "";
}

// -------------------------------------------------------------------------
// file_vfs_provider Implementation
// -------------------------------------------------------------------------

std::string file_vfs_provider::get_base_dir() const
{
	if (!root_dir_.empty()) {
		return root_dir_;
	}
	if (scheme_ == "tmp") {
		return fs_utils::get_project_tmp_dir();
	}
	return fs_utils::get_project_dir();
}

std::string file_vfs_provider::parse_uri(const std::string &uri) const
{
	std::string prefix = scheme_ + "://";
	if (!uri.starts_with(prefix)) {
		return "";
	}
	std::string path = uri.substr(prefix.size());
	if (scheme_ == "file" && path.starts_with("localhost/")) {
		path = path.substr(9);
	}

	std::filesystem::path p(path);
	if (p.is_relative()) {
		std::string base_dir = get_base_dir();
		p = std::filesystem::absolute(base_dir) / p;
	}
	return std::filesystem::weakly_canonical(p).string();
}

bool file_vfs_provider::exists(const std::string &uri) const
{
	std::string path = parse_uri(uri);
	if (path.empty()) return false;
	std::error_code ec;
	return std::filesystem::exists(path, ec);
}

std::optional<vfs_file_handle> file_vfs_provider::read_file(const std::string &uri)
{
	std::string path = parse_uri(uri);
	if (path.empty()) return std::nullopt;

	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) return std::nullopt;

	std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	return std::make_shared<string_content_buffer>(std::move(content));
}

std::optional<vfs_file_info> file_vfs_provider::get_file_info(const std::string &uri) const
{
	std::string path = parse_uri(uri);
	if (path.empty()) return std::nullopt;

	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) return std::nullopt;

	size_t size = std::filesystem::file_size(path, ec);
	if (ec) size = 0;

	char type = 'F';
	if (std::filesystem::is_directory(path, ec)) {
		type = 'D';
	}

	size_t lines = 0;
	if (type == 'F' && size > 0) {
		std::ifstream ifs(path, std::ios::binary);
		if (ifs) {
			std::string line;
			while (std::getline(ifs, line)) {
				lines++;
			}
		}
	}

	return vfs_file_info{uri, size, type, lines};
}

std::vector<vfs_file_info> file_vfs_provider::list_directory(const std::string &prefix) const
{
	std::string path = parse_uri(prefix);
	if (path.empty()) return {};

	std::vector<vfs_file_info> results;
	std::error_code ec;
	if (!std::filesystem::is_directory(path, ec)) return {};

	for (const auto &entry : std::filesystem::directory_iterator(path, ec)) {
		std::string entry_path = entry.path().string();
		std::string item_uri;
		if (scheme_ == "file") {
			item_uri = scheme_ + "://" + entry_path;
		} else {
			std::filesystem::path rel = std::filesystem::relative(entry.path(), get_base_dir(), ec);
			if (ec) {
				item_uri = scheme_ + "://" + entry_path;
			} else {
				item_uri = scheme_ + "://" + rel.string();
			}
		}

		size_t size = 0;
		char type = 'F';
		if (entry.is_directory(ec)) {
			type = 'D';
		} else {
			size = entry.file_size(ec);
		}

		results.push_back({item_uri, size, type, 0});
	}
	return results;
}

std::optional<vfs_write_handle> file_vfs_provider::create_file(const std::string &uri)
{
	std::string raw_path = parse_uri(uri);
	if (raw_path.empty()) {
		return std::nullopt;
	}

	std::filesystem::path target = std::filesystem::weakly_canonical(raw_path);
	std::string base_dir = get_base_dir();
	std::filesystem::path project_root = std::filesystem::weakly_canonical(base_dir);

	std::string target_str = target.string();
	std::string root_str = project_root.string();
	if (!root_str.ends_with(std::filesystem::path::preferred_separator)) {
		root_str += std::filesystem::path::preferred_separator;
	}

	if (target_str != project_root.string() && !target_str.starts_with(root_str)) {
		return std::nullopt; // Block: Directory traversal escape hack detected
	}

	std::string dir_note;
	fs_utils::ensure_parent_directory_exists(target.string(), dir_note);

	class file_vfs_writer : public vfs_writer

	{
		std::filesystem::path path_;
		std::ofstream ofs_;

	      public:
		explicit file_vfs_writer(std::filesystem::path path)
		    : path_(std::move(path)), ofs_(path_, std::ios::binary)
		{
		}

		bool write(const void *data, size_t size) override
		{
			if (!ofs_.is_open()) return false;
			ofs_.write(static_cast<const char *>(data), size);
			return !ofs_.bad();
		}

		std::string close() override
		{
			ofs_.close();
			if (ofs_.fail()) {
				return "";
			}
			return "Successfully wrote file to " + path_.string();
		}
	};

	return std::make_unique<file_vfs_writer>(target);
}

bool file_vfs_provider::create_directory(const std::string &uri)
{
	std::string raw_path = parse_uri(uri);
	if (raw_path.empty()) {
		return false;
	}

	std::filesystem::path target = std::filesystem::weakly_canonical(raw_path);
	std::string base_dir = get_base_dir();
	std::filesystem::path project_root = std::filesystem::weakly_canonical(base_dir);

	std::string target_str = target.string();
	std::string root_str = project_root.string();
	if (!root_str.ends_with(std::filesystem::path::preferred_separator)) {
		root_str += std::filesystem::path::preferred_separator;
	}

	if (target_str != project_root.string() && !target_str.starts_with(root_str)) {
		return false; // Block: Directory traversal escape hack detected
	}

	std::error_code ec;
	std::filesystem::create_directories(target, ec);
	return !ec;
}

bool file_vfs_provider::is_local_path_available(const std::string &uri) const
{
	return !parse_uri(uri).empty();
}

std::string file_vfs_provider::get_local_path(const std::string &uri) const
{
	return parse_uri(uri);
}

// include_vfs_provider Implementation
std::vector<std::string> include_vfs_provider::get_search_bases(const std::string &rel) const
{
	std::vector<std::string> bases;
	auto append_base = [&](const std::string &base_path) {
		std::string path = rel.empty() ? base_path : (base_path.ends_with('/') ? base_path + rel : base_path + "/" + rel);
		bases.push_back(path);
	};

	append_base("/usr/include");
	append_base("/usr/include/x86_64-linux-gnu");

	// Discover libstdc++ C++ include versions under /usr/include/c++/
	std::filesystem::path cpp_dir("/usr/include/c++");
	if (std::filesystem::exists(cpp_dir) && std::filesystem::is_directory(cpp_dir)) {
		std::vector<std::string> cpp_versions;
		try {
			for (const auto &entry : std::filesystem::directory_iterator(cpp_dir)) {
				if (entry.is_directory()) {
					cpp_versions.push_back(entry.path().filename().string());
				}
			}
		} catch (...) {}
		std::sort(cpp_versions.rbegin(), cpp_versions.rend());
		for (const auto &ver : cpp_versions) {
			append_base("/usr/include/c++/" + ver);
			append_base("/usr/include/c++/" + ver + "/x86_64-linux-gnu");
			append_base("/usr/include/c++/" + ver + "/backward");
		}
	}

	// ALSO discover libstdc++ C++ include versions under /usr/include/x86_64-linux-gnu/c++/
	std::filesystem::path arch_dir("/usr/include/x86_64-linux-gnu");
	if (std::filesystem::exists(arch_dir) && std::filesystem::is_directory(arch_dir)) {
		std::filesystem::path arch_cpp_dir = arch_dir / "c++";
		if (std::filesystem::exists(arch_cpp_dir) && std::filesystem::is_directory(arch_cpp_dir)) {
			std::vector<std::string> cpp_versions;
			try {
				for (const auto &entry : std::filesystem::directory_iterator(arch_cpp_dir)) {
					if (entry.is_directory()) {
						cpp_versions.push_back(entry.path().filename().string());
					}
				}
			} catch (...) {}
			std::sort(cpp_versions.rbegin(), cpp_versions.rend());
			for (const auto &ver : cpp_versions) {
				append_base("/usr/include/x86_64-linux-gnu/c++/" + ver);
			}
		}
	}

	// Discover LLVM/Clang include dirs under /usr/lib/llvm-*/lib/clang/*/include/
	std::filesystem::path usr_lib("/usr/lib");
	if (std::filesystem::exists(usr_lib) && std::filesystem::is_directory(usr_lib)) {
		try {
			std::vector<std::string> llvm_dirs;
			for (const auto &entry : std::filesystem::directory_iterator(usr_lib)) {
				if (entry.is_directory() && entry.path().filename().string().starts_with("llvm-")) {
					llvm_dirs.push_back(entry.path().string());
				}
			}
			std::sort(llvm_dirs.rbegin(), llvm_dirs.rend());
			for (const auto &llvm_dir : llvm_dirs) {
				std::filesystem::path clang_dir = std::filesystem::path(llvm_dir) / "lib" / "clang";
				if (std::filesystem::exists(clang_dir) && std::filesystem::is_directory(clang_dir)) {
					for (const auto &ver_entry : std::filesystem::directory_iterator(clang_dir)) {
						if (ver_entry.is_directory()) {
							append_base((ver_entry.path() / "include").string());
						}
					}
				}
			}
		} catch (...) {}

		// Discover GCC include dirs under /usr/lib/gcc/
		std::filesystem::path gcc_dir("/usr/lib/gcc");
		if (std::filesystem::exists(gcc_dir) && std::filesystem::is_directory(gcc_dir)) {
			try {
				for (const auto &arch_entry : std::filesystem::directory_iterator(gcc_dir)) {
					if (arch_entry.is_directory()) {
						for (const auto &ver_entry : std::filesystem::directory_iterator(arch_entry.path())) {
							if (ver_entry.is_directory()) {
								append_base((ver_entry.path() / "include").string());
								append_base((ver_entry.path() / "include-fixed").string());
							}
						}
					}
				}
			} catch (...) {}
		}
	}

	return bases;
}

std::string include_vfs_provider::resolve_header_path(const std::string &uri) const
{
	std::string rel = uri;
	if (rel.starts_with("include://")) {
		rel = rel.substr(10);
	} else if (rel.starts_with("include:/")) {
		rel = rel.substr(9);
	} else if (rel.starts_with("include:")) {
		rel = rel.substr(8);
	}
	while (rel.starts_with("/")) {
		rel = rel.substr(1);
	}


	if (rel.empty()) {
		if (std::filesystem::exists("/usr/include")) {
			return "/usr/include";
		}
		return "";
	}

	// If rel is an explicit path starting with usr/include/ or usr/lib/
	if (rel.starts_with("usr/include/") || rel.starts_with("usr/lib/")) {
		std::string abs_path = "/" + rel;
		if (std::filesystem::exists(abs_path)) {
			return abs_path;
		}
	}

	auto bases = get_search_bases(rel);
	for (const auto &candidate : bases) {
		std::filesystem::path p(candidate);
		if (std::filesystem::exists(p)) {
			return p.string();
		}
	}

	return "";
}

bool include_vfs_provider::exists(const std::string &uri) const
{
	return !resolve_header_path(uri).empty();
}

std::optional<vfs_file_handle> include_vfs_provider::read_file(const std::string &uri)
{
	std::string resolved = resolve_header_path(uri);
	if (resolved.empty() || !std::filesystem::is_regular_file(resolved)) {
		return std::nullopt;
	}

	std::ifstream ifs(resolved, std::ios::binary);
	if (!ifs) return std::nullopt;

	std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	return std::make_shared<string_content_buffer>(std::move(content));
}

std::optional<vfs_file_info> include_vfs_provider::get_file_info(const std::string &uri) const
{
	std::string resolved = resolve_header_path(uri);
	if (resolved.empty()) {
		return std::nullopt;
	}

	std::error_code ec;
	if (!std::filesystem::exists(resolved, ec)) return std::nullopt;

	size_t size = std::filesystem::file_size(resolved, ec);
	if (ec) size = 0;

	char type = 'F';
	if (std::filesystem::is_directory(resolved, ec)) {
		type = 'D';
	}

	size_t lines = 0;
	if (type == 'F' && size > 0) {
		std::ifstream ifs(resolved, std::ios::binary);
		if (ifs) {
			std::string line;
			while (std::getline(ifs, line)) {
				lines++;
			}
		}
	}

	vfs_file_info info;
	info.uri = uri;
	info.size = size;
	info.type = type;
	info.size_in_lines = lines;
	return info;
}

std::vector<vfs_file_info> include_vfs_provider::list_directory(const std::string &prefix) const
{
	std::vector<vfs_file_info> results;
	std::string rel = prefix;
	if (rel.starts_with("include://")) {
		rel = rel.substr(10);
	} else if (rel.starts_with("include:/")) {
		rel = rel.substr(9);
	} else if (rel.starts_with("include:")) {
		rel = rel.substr(8);
	}
	while (rel.starts_with("/")) {
		rel = rel.substr(1);
	}


	auto bases = get_search_bases(rel);
	std::set<std::string> seen_names;

	for (const auto &base_dir : bases) {
		std::filesystem::path dir_p(base_dir);
		if (!std::filesystem::exists(dir_p) || !std::filesystem::is_directory(dir_p)) {
			continue;
		}

		try {
			for (const auto &entry : std::filesystem::directory_iterator(dir_p)) {
				std::string name = entry.path().filename().string();
				if (seen_names.contains(name)) {
					continue;
				}
				seen_names.insert(name);

				vfs_file_info info;
				std::string rel_item = prefix;
				if (!rel_item.ends_with('/')) rel_item += "/";
				rel_item += name;

				info.uri = rel_item;
				info.type = entry.is_directory() ? 'D' : 'F';
				if (info.type == 'F') {
					std::error_code ec;
					info.size = entry.file_size(ec);
				}
				results.push_back(info);
			}
		} catch (...) {}
	}

	return results;
}


bool include_vfs_provider::is_local_path_available(const std::string &uri) const
{
	return !resolve_header_path(uri).empty();
}

std::string include_vfs_provider::get_local_path(const std::string &uri) const
{
	return resolve_header_path(uri);
}

} // namespace agentlib


