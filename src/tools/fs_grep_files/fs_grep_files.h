#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "agentlib/interactions/tool_interaction.h"
#include "agentlib/llm_tool.h"
#include "agentlib/tool_validator.h"
#include "lsp_manager.h"
#include "pcre2_regex.h"

namespace tools {

struct fs_grep_files_args {
    std::string pattern;
    std::optional<std::string> include_ext;
    std::optional<std::string> search_path;
    std::optional<std::string> exclude_path;
    std::optional<std::string> exclude_ext;
    std::optional<std::string> exclude_pattern;
    bool is_regex{false};
    bool case_insensitive{false};
    bool include_binary{false};
    int limit{50};
    int context_lines{0};
    
    // Resolved safe path
    std::string safe_search_path;
};

class fs_grep_files_tool : public agentlib::llm_tool {
public:
    explicit fs_grep_files_tool(fs_grep_files_args args);

    std::shared_ptr<agentlib::agent_interaction> get_interaction() const override { return interaction_; }
    bool validate_runtime(const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::string execute(agentlib::tool_context& ctx) override;

protected:
    virtual std::vector<lsp_manager::symbol_info> get_lsp_symbols(const std::string& query);

private:
    fs_grep_files_args args_;
    bool use_literal_match_{false};
    mutable std::unique_ptr<pcre2_regex> compiled_regex_;
    mutable std::unique_ptr<pcre2_regex> compiled_multiline_regex_;
    mutable std::unique_ptr<pcre2_regex> compiled_exclude_regex_;
    std::shared_ptr<agentlib::interaction_fs_grep_files> interaction_;

    bool matches_line(std::string_view line) const;
    bool matches_file_buffer(std::string_view file_view) const;
    std::string escape_markdown(const std::string& text) const;
};

class fs_grep_files_validator : public agentlib::tool_validator {
public:
    std::string get_name() const override { return "fs_grep_files"; }
    std::string get_description() const override { return "Search for a pattern (string or RE2 regular expression) across files or directories. Use this instead of shell grep. Returns formatted markdown with line numbers and enclosing symbol annotations. Ideal for finding definitions, usages, or error messages across the codebase.";; }
    nlohmann::json get_parameters_schema() const override;
    std::vector<agentlib::tool_example> get_examples() const override;

    bool is_pure() const override { return true; }
    bool eager_in_mcp() const noexcept override { return true; }


protected:
    bool validate_args_impl(const nlohmann::json& raw_args, const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json& args) const override;

private:
    mutable fs_grep_files_args args_;
};

} // namespace tools
