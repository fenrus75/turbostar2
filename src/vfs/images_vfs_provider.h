#pragma once

#include "agentlib/virtual_file_system.h"
#include <optional>
#include <string>
#include <vector>

namespace agentlib
{

/**
 * @brief VFS provider for the images:// scheme backed by images::image_manager.
 *
 * Kept in its own translation unit and self-registered with virtual_file_system so
 * standalone static binaries (e.g. turbostar-verilog) do not pull in image_manager or libcrypto.
 */
class images_vfs_provider : public vfs_provider
{
      public:
	images_vfs_provider() = default;
	~images_vfs_provider() override = default;

	bool exists(const std::string &uri) const override;
	std::optional<vfs_file_handle> read_file(const std::string &uri) override;
	std::optional<vfs_file_info> get_file_info(const std::string &uri) const override;
	std::vector<vfs_file_info> list_directory(const std::string &prefix) const override;
	std::optional<vfs_write_handle> create_file(const std::string &uri) override;
	bool is_local_path_available(const std::string &uri) const override;
	std::string get_local_path(const std::string &uri) const override;
};

} // namespace agentlib
