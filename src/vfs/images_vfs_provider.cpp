#include "vfs/images_vfs_provider.h"
#include "images/image_manager.h"
#include <format>
#include <fstream>
#include <iterator>

namespace agentlib
{

bool images_vfs_provider::exists(const std::string &uri) const
{
	images::image_metadata meta;
	return images::image_manager::get_instance().get_metadata(uri, meta);
}

std::optional<vfs_file_handle> images_vfs_provider::read_file(const std::string &uri)
{
	std::string resolved = images::image_manager::get_instance().resolve_uri(uri);
	if (resolved.empty()) {
		return std::nullopt;
	}

	std::ifstream ifs(resolved, std::ios::binary);
	if (!ifs) {
		return std::nullopt;
	}
	std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	return std::make_shared<string_content_buffer>(std::move(content));
}

std::optional<vfs_file_info> images_vfs_provider::get_file_info(const std::string &uri) const
{
	images::image_metadata meta;
	if (!images::image_manager::get_instance().get_metadata(uri, meta)) {
		return std::nullopt;
	}
	return vfs_file_info{uri, meta.size_bytes, 'F', 0};
}

std::vector<vfs_file_info> images_vfs_provider::list_directory(const std::string &prefix) const
{
	std::vector<vfs_file_info> results;
	auto mappings = images::image_manager::get_instance().get_all_mappings();
	for (const auto &meta : mappings) {
		for (const auto &name : meta.names) {
			std::string item_uri = std::format("images://{}", name);
			if (item_uri.starts_with(prefix)) {
				results.push_back({item_uri, meta.size_bytes, 'F', 0});
			}
		}
	}
	return results;
}

std::optional<vfs_write_handle> images_vfs_provider::create_file(const std::string &uri)
{
	class image_vfs_writer : public vfs_writer
	{
		std::string temp_path_;
		std::string alias_;
		std::ofstream ofs_;

	      public:
		image_vfs_writer(std::string temp_path, std::string alias)
		    : temp_path_(std::move(temp_path)), alias_(std::move(alias)), ofs_(temp_path_, std::ios::binary)
		{
		}

		bool write(const void *data, size_t size) override
		{
			if (!ofs_.is_open()) {
				return false;
			}
			ofs_.write(static_cast<const char *>(data), size);
			return !ofs_.bad();
		}

		std::string close() override
		{
			ofs_.close();
			std::string new_uri = images::image_manager::get_instance().ingest_image(temp_path_, alias_);
			if (new_uri.empty()) {
				return "";
			}
			return std::format("Successfully decompressed and ingested image into VFS database. URI: {}", new_uri);
		}
	};

	std::string temp_path = images::image_manager::get_instance().get_temp_image_path();
	std::string alias = uri.substr(9);
	if (alias.starts_with("by-name/")) {
		alias = alias.substr(8);
	}

	return std::make_unique<image_vfs_writer>(std::move(temp_path), std::move(alias));
}

bool images_vfs_provider::is_local_path_available(const std::string &uri) const
{
	return !images::image_manager::get_instance().resolve_uri(uri).empty();
}

std::string images_vfs_provider::get_local_path(const std::string &uri) const
{
	return images::image_manager::get_instance().resolve_uri(uri);
}

namespace
{

struct images_vfs_provider_registrar {
	images_vfs_provider_registrar()
	{
		virtual_file_system::register_default_provider_factory(
		    "images", []() { return std::make_shared<images_vfs_provider>(); });
	}
};

static images_vfs_provider_registrar g_images_vfs_provider_registrar;

} // namespace

} // namespace agentlib
