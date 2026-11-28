#pragma once
#include <string>
#include <memory>
#include "../../agentlib/llm_tool.h"
#include "../../agentlib/tool_validator.h"
#include "../../agentlib/interactions/terminal.h"

namespace tools {

struct fs_compile_file_args {
    std::string path;
    int wait_sec{-1};
    int timeout_sec{600};
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(fs_compile_file_args, path, wait_sec, timeout_sec);

class fs_compile_file_tool : public agentlib::llm_tool {
public:
    fs_compile_file_tool(fs_compile_file_args args, std::string safe_path);

    std::shared_ptr<agentlib::agent_interaction> get_interaction() const override;
    bool validate_runtime(const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::string execute(agentlib::tool_context& ctx) override;

private:
    fs_compile_file_args args_;
    std::string safe_path_;
    std::shared_ptr<agentlib::interaction_terminal> interaction_;
};

class fs_compile_file_validator : public agentlib::tool_validator {
public:
    std::string get_name() const override { return "fs_compile_file"; }
    std::string get_description() const override { return "Compiles a single file and returns the console output. Use this for fast compile and syntax feedback on a single file without running a full project build or link. NOTE: This does NOT link the project, so the binary is NOT updated; to rebuild/link the executable, use fs_compile_project."; }
    
    nlohmann::json get_parameters_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path", {
                    {"type", "string"},
                    {"description", "The path to the file to compile, relative to the project root."}
                }},
                {"wait_sec", {
                    {"type", "integer"},
                    {"description", "Optional. Seconds to wait for completion before returning a background task ID (0 = immediate background, max 120). Defaults to 30s in TUI or 90s over MCP."}
                }},
                {"timeout_sec", {
                    {"type", "integer"},
                    {"description", "Optional timeout in seconds (1..3600). Default is 600."}
                }}
            }},
            {"required", nlohmann::json::array({"path"})}
        };
    }
    
protected:
    bool validate_args_impl(const nlohmann::json& args, const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json& /*args*/) const override;

private:
    mutable fs_compile_file_args args_;
    mutable std::string resolved_path_;
};

} // namespace tools
