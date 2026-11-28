#pragma once

#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <memory>
#include "agentlib/tool_context.h"
#include "agentlib/virtual_file_system.h"

namespace agentlib
{

enum class mcp_tool_identity {
	turbostar,   // Canonical snake_case parameter names (e.g. start_line)
	antigravity, // Google/Antigravity PascalCase parameter names (e.g. StartLine)
	copilot      // Microsoft/Copilot camelCase parameter names (e.g. startLine)
};

struct mcp_resource_entry {
	std::string uri;
	std::string name;
	std::string description;
	std::string mime_type{"text/markdown"};
};

/*

# subclasses of mcp_stdio_server

| subclass        | filename                    |
| --------------- | --------------------------- |
| turbomcp_server | src/mcp/turbomcp_server.h   |

*/
class mcp_stdio_server
{
      public:
	mcp_stdio_server();
	virtual ~mcp_stdio_server() = default;

	// Runs the stdio JSON-RPC loop reading stdin and writing to stdout
	int run_stdio_loop();

	// Handles a JSON-RPC request and returns the response
	nlohmann::json handle_request(const nlohmann::json &req);

	// Server metadata & instructions advertised in the MCP initialize response
	void set_server_info(std::string_view name, std::string_view version = "0.1.0");
	void set_instructions(std::string_view instructions);
	void set_resources(std::vector<mcp_resource_entry> resources);

	// Configures or queries the parameter naming identity advertised by tools/list
	void set_tool_identity(mcp_tool_identity identity) noexcept;
	bool set_tool_identity(std::string_view untrusted_identity_name) noexcept;
	mcp_tool_identity get_tool_identity() const noexcept
	{
		return tool_identity_;
	}

	// Transforms a canonical JSON Schema object's property names, required fields, and parameter references
	// in descriptions to match the target identity. Optionally updates a top-level tool description as well.
	static nlohmann::json transform_schema_for_identity(const nlohmann::json &schema, mcp_tool_identity identity,
							    std::string *in_out_tool_description = nullptr);

	// Rewrites parameter name references inside a tool or property description using the exact (old_key, new_key)
	// pairs renamed for that tool.
	static std::string transform_description_for_identity(std::string_view description,
							      std::span<const std::pair<std::string, std::string>> renamed_params);

	// Context accessors for inspection, setup, or testing
	const tool_context &get_context() const
	{
		return mcp_context_;
	}
	tool_context &mutable_context()
	{
		return mcp_context_;
	}

      protected:
	void refresh_workspace_context();

	std::unique_ptr<virtual_file_system> default_vfs_;
	tool_context mcp_context_;
	mcp_tool_identity tool_identity_{mcp_tool_identity::turbostar};
	bool identity_explicitly_set_{false};

      private:
	nlohmann::json handle_initialize(const nlohmann::json &id, const nlohmann::json &untrusted_params);
	nlohmann::json handle_tools_list(const nlohmann::json &id);
	nlohmann::json handle_tools_call(const nlohmann::json &id, const nlohmann::json &params);
	nlohmann::json handle_resources_list(const nlohmann::json &id);
	nlohmann::json handle_resources_read(const nlohmann::json &id, const nlohmann::json &untrusted_params);

	void send_response(const nlohmann::json &resp);
	void send_error(const nlohmann::json &id, int code, const std::string &message);

	std::string server_name_{"turbomcp"};
	std::string server_version_{"0.1.0"};
	std::string server_instructions_;
	std::vector<mcp_resource_entry> resources_;
};

} // namespace agentlib
