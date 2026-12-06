#pragma once
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include "agent_properties.h"
#include "llm_tool.h"
#include "tool_context.h"

#include "json_utils.h"

namespace agentlib
{

/*

# subclasses of tool_validator

| subclass                     | filename                                                    |
| ---------------------------- | ----------------------------------------------------------- |
| fs_man_validator             | src/tools/fs_man/fs_man.h                                   |
| fs_replace_content_validator | src/tools/fs_replace_content/fs_replace_content.h           |
| fs_list_dir_validator        | src/tools/fs_list_dir/fs_list_dir.h                          |
| fs_batch_read_validator      | src/tools/fs_read_lines/fs_batch_read_security.cpp          |
| confirm_code_review_item_validator | src/tools/confirm_code_review_item/confirm_code_review_item.h |
| resolve_code_review_item_validator | src/tools/resolve_code_review_item/resolve_code_review_item.h |
| list_code_review_items_validator   | src/tools/list_code_review_items/list_code_review_items.h   |
| get_code_review_item_validator     | src/tools/get_code_review_item/get_code_review_item.h       |
| security_review_with_agent_validator | src/plugins/securityagent/security_review_with_agent/security_review_with_agent.h |
| git_blame_validator          | src/tools/git_blame/git_blame.h                              |
| security_verify_html_validator | src/plugins/securityagent/security_verify_html/security_verify_html.h |
| hexdump_validator | src/plugins/hexedit/hexdump_validator.h |
| hexwrite_validator | src/plugins/hexedit/hexwrite_validator.h |
| apply_text_filter_validator | src/tools/apply_text_filter/apply_text_filter.h |
| image_resize_validator | src/plugins/image_basic/image_resize_validator.h |
| image_crop_validator | src/plugins/image_basic/image_crop_validator.h |
| image_rotate_validator | src/plugins/image_basic/image_rotate_validator.h |
| image_mirror_validator | src/plugins/image_basic/image_mirror_validator.h |
| image_grayscale_validator | src/plugins/image_basic/image_grayscale_validator.h |
| image_threshold_validator | src/plugins/image_basic/image_threshold_validator.h |
| image_import_validator | src/tools/image_import/image_import.h |
| image_export_validator | src/tools/image_export/image_export.h |
| fs_purge_tmp_validator | src/tools/fs_purge_tmp/fs_purge_tmp.h |
| agent_wait_for_app_validator | src/tools/agent_wait_for_app/agent_wait_for_app_security.cpp |
| perform_code_review_validator | src/tools/perform_code_review/perform_code_review.h |
| create_code_review_item_validator | src/tools/create_code_review_item/create_code_review_item.h |
| update_code_review_item_validator | src/tools/update_code_review_item/update_code_review_item.h |
| confirm_code_review_item_validator | src/tools/confirm_code_review_item/confirm_code_review_item.h |
| resolve_code_review_item_validator | src/tools/resolve_code_review_item/resolve_code_review_item.h |
| get_code_review_item_validator | src/tools/get_code_review_item/get_code_review_item.h |
| list_code_review_items_validator | src/tools/list_code_review_items/list_code_review_items.h |
| fs_glob_validator            | src/tools/fs_glob/fs_glob.h                                 |
| fs_find_files_validator      | src/tools/fs_glob/fs_glob.h                                 |
| git_log_validator            | src/tools/git_log/git_log.h                                 |
| vcd_file_info_validator      | src/plugins/verilog/vcd_file_info_validator.h                |
| vcd_wave_validator           | src/plugins/verilog/vcd_wave_validator.h                     |
| vcd_signal_labels_validator  | src/plugins/verilog/vcd_signal_labels_validator.h             |
| vcd_search_validator         | src/plugins/verilog/vcd_search_validator.h                    |
| vcd_signal_qualifier_validator | src/plugins/verilog/vcd_signal_qualifier_validator.h         |
| vcd_signal_to_code_validator  | src/plugins/verilog/vcd_signal_to_code_validator.h           |
| verilog_logic_depth_validator | src/plugins/verilog/verilog_logic_depth_validator.h          |
| verilog_update_timing_validator | src/plugins/verilog/verilog_update_timing_validator.h      |
| verilog_simulate_validator   | src/plugins/verilog/verilog_simulate_validator.h             |
| verilog_configure_testbench_validator | src/plugins/verilog/verilog_configure_testbench_validator.h |
| verilog_compile_validator    | src/plugins/verilog/verilog_compile_validator.h              |
| vcd_compare_validator        | src/plugins/verilog/vcd_compare_validator.h                  |
| verilog_project_settings_validator | src/plugins/verilog/verilog_project_settings_validator.h |
| verilog_project_map_validator | src/plugins/verilog/verilog_project_map_validator.h         |
| verilog_pnr_timing_validator | src/plugins/verilog/verilog_pnr_timing_validator.h           |
| verilog_formal_validator     | src/plugins/verilog/verilog_formal_validator.h               |
| manage_task_validator        | src/tools/manage_task/manage_task.h                         |
*/

struct tool_example {
	std::string title;
	nlohmann::json input_args;
	std::string explanation;
};

class tool_validator
{
      public:
	virtual ~tool_validator() = default;

	// Schema definition for the LLM payload
	virtual std::string get_name() const = 0;
	virtual std::string get_description() const = 0;
	virtual nlohmann::json get_parameters_schema() const = 0;
	virtual std::vector<tool_example> get_examples() const
	{
		return {};
	}

	// Indicates if the tool is "pure" (has no persistent side effects on the project codebase).
	// Pure tools (e.g., read, list, status, code review database, scratch VFS) can be safely executed by read-only agents.
	virtual bool is_pure() const
	{
		return false;
	}
	virtual bool is_pure(const nlohmann::json & /*args*/) const
	{
		return is_pure();
	}

	// Returns the tool family name (default is "base")
	virtual std::string get_family() const
	{
		return "base";
	}

	// Indicates if the tool's execution should be hidden from the UI by default.
	virtual bool is_silent_by_default() const
	{
		return is_pure();
	}

	// Indicates if the tool should be exposed over the MCP stdio interface.
	// Defaults to true. Override to return false for TUI/editor-bound tools.
	virtual bool expose_in_mcp() const
	{
		return true;
	}

	// Indicates if MCP clients (e.g. Antigravity via `_meta["antigravity/alwaysLoad"]`)
	// should eagerly load this tool's full schema at session startup rather than lazy-loading it.
	// Reserved for high-frequency core tools that overlap with built-in agent tools.
	virtual bool eager_in_mcp() const noexcept
	{
		return false;
	}

	// Indicates if the tool can be executed by the given agent properties.
	// By default, summarizers are allowed no tools, while other roles can run any tool.
	virtual bool is_allowed_for_agent(const agent_properties &properties) const;

	// Parameter alias mapping: maps incoming alias parameter names to canonical schema property names.
	// Derived classes may override to declare custom tool-specific aliases.
	virtual std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const
	{
		return {};
	}

	// Non-Virtual Interface (NVI): Enforces state and execution order.
	// Parses and validates args before the tool is allowed to be instantiated.
	bool validate_args(const nlohmann::json &raw_args, const tool_context &ctx, std::string &out_error)
	{
		is_validated_ = false;

		// Centralized Automated Schema Validation
		nlohmann::json schema = get_parameters_schema();

		// Apply parameter alias rewriting and PascalCase/camelCase -> snake_case normalization
		// to resolve cross-harness variations to canonical parameter names.
		nlohmann::json args = raw_args.is_object() ? raw_args : nlohmann::json::object();
		normalize_object_args(args, schema, get_custom_parameter_aliases());
		validated_args_ = args;

		if (schema.contains("required") && schema["required"].is_array()) {
			for (const auto &req : schema["required"]) {
				if (!req.is_string())
					continue;
				std::string key = req.get<std::string>();
				if (!args.contains(key)) {
					out_error = "Schema Validation Failed: Missing required argument '" + key + "'";
					return false;
				}
			}
		}

		if (schema.contains("properties") && schema["properties"].is_object()) {
			for (auto it = args.begin(); it != args.end(); ++it) {
				if (!schema["properties"].contains(it.key())) {
					out_error = "Schema Validation Failed: Unexpected argument '" + it.key() + "'";
					return false;
				}
				auto prop_schema = schema["properties"][it.key()];
				if (prop_schema.contains("type") && prop_schema["type"].is_string()) {
					std::string expected_type = prop_schema["type"].get<std::string>();
					bool type_ok = false;
					if (expected_type == "string") {
						if (it.value().is_string()) {
							type_ok = true;
						} else if (it.value().is_number_integer()) {
							it.value() = std::to_string(it.value().get<int64_t>());
							type_ok = true;
						} else if (it.value().is_number_unsigned()) {
							it.value() = std::to_string(it.value().get<uint64_t>());
							type_ok = true;
						}
					} else if (expected_type == "integer") {
						if (it.value().is_number_integer()) {
							type_ok = true;
						} else if (it.value().is_boolean()) {
							it.value() = it.value().get<bool>() ? 1 : 0;
							type_ok = true;
						} else if (it.value().is_string()) {
							std::string dummy_err;
							int64_t dummy_val = 0;
							if (json_utils::get_number(args, it.key(), dummy_val, int64_t(0), dummy_err)) {
								it.value() = dummy_val;
								type_ok = true;
							}
						}
					} else if (expected_type == "boolean") {
						if (it.value().is_boolean()) {
							type_ok = true;
						} else if (it.value().is_number_integer()) {
							it.value() = (it.value().get<int64_t>() != 0);
							type_ok = true;
						}
					} else if (expected_type == "array") {
						if (it.value().is_array()) {
							type_ok = true;
						} else if (it.value().is_string()) {
							it.value() = nlohmann::json::array({it.value().get<std::string>()});
							type_ok = true;
						} else if (it.value().is_object()) {
							it.value() = nlohmann::json::array({it.value()});
							type_ok = true;
						}
					} else if (expected_type == "object" && it.value().is_object())
						type_ok = true;
					else if (expected_type == "number") {
						if (it.value().is_number()) {
							type_ok = true;
						} else if (it.value().is_string()) {
							std::string dummy_err;
							double dummy_val = 0.0;
							if (json_utils::get_number(args, it.key(), dummy_val, 0.0, dummy_err)) {
								type_ok = true;
							}
						}
					}

					if (!type_ok) {
						out_error = "Schema Validation Failed: Type mismatch for argument '" + it.key() +
							    "'. Expected " + expected_type;
						return false;
					}
				}
			}
		}

		validated_args_ = args;

		// Delegate to tool-specific validation
		if (validate_args_impl(args, ctx, out_error)) {
			is_validated_ = true;
			return true;
		}
		return false;
	}

	// Instantiates the actual tool. STRICTLY FAILS if validate_args was not successful.
	std::unique_ptr<llm_tool> create_tool(const nlohmann::json &args) const
	{
		if (!is_validated_) {
			return nullptr;
		}
		// If args is empty or matches original, prioritize the alias-rewritten validated_args_
		if (!validated_args_.is_null()) {
			return create_tool_impl(validated_args_);
		}
		return create_tool_impl(args);
	}

	const nlohmann::json &get_validated_args() const
	{
		return validated_args_;
	}

	// Normalizes incoming JSON argument keys for a schema object by applying:
	// 1. Standard and tool-specific vocabulary aliases (e.g. target_file/absolute_path -> path, command_line -> command).
	// 2. Automatic PascalCase/camelCase -> snake_case conversion (e.g. StartLine/startLine -> start_line).
	// 3. Recursive normalization for nested objects and array-of-object items (e.g. chunks, edits, items).
	static void normalize_object_args(nlohmann::json &args, const nlohmann::json &schema,
					  const std::unordered_map<std::string, std::string> &custom_aliases = {});

      protected:
	// Derived classes MUST implement these protected methods instead of the public ones.
	virtual bool validate_args_impl(const nlohmann::json &args, const tool_context &ctx, std::string &out_error) const = 0;
	virtual std::unique_ptr<llm_tool> create_tool_impl(const nlohmann::json &args) const = 0;

      private:
	bool is_validated_ = false;
	nlohmann::json validated_args_;
};

} // namespace agentlib
