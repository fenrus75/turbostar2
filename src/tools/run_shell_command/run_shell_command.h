#pragma once
#include <string>
#include <memory>
#include "../../agentlib/tool_validator.h"
#include "../../agentlib/interactions/terminal.h"

namespace tools {

struct run_shell_command_args {
    std::string command;
    int timeout_sec = 600;
    int wait_sec = -1;
    bool force = false;
};

class run_shell_command_tool : public agentlib::llm_tool {
public:
    explicit run_shell_command_tool(run_shell_command_args args);

    std::shared_ptr<agentlib::agent_interaction> get_interaction() const override;
    bool validate_runtime(const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::string execute(agentlib::tool_context& ctx) override;

private:
    run_shell_command_args args_;
    std::shared_ptr<agentlib::interaction_terminal> interaction_;
};

class run_shell_command_validator : public agentlib::tool_validator {
public:
    std::string get_name() const override { return "run_shell_command"; }
    std::string get_description() const override;
    
    nlohmann::json get_parameters_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"command", {
                    {"type", "string"},
                    {"description", "The exact shell command to execute."}
                }},
                {"timeout_sec", {
                    {"type", "integer"},
                    {"description", "Optional timeout in seconds (1..3600). Default is 600."}
                }},
                {"wait_sec", {
                    {"type", "integer"},
                    {"description", "Optional. Seconds to wait for completion before returning a background task ID (0 = immediate background, max 120). Defaults to 30s in TUI or 90s over MCP."}
                }},
                {"force", {
                    {"type", "boolean"},
                    {"description", "Optional. Set to true ONLY if native specialized tools are genuinely insufficient and you require explicit user approval for a raw shell command."}
                }}
            }},
            {"required", nlohmann::json::array({"command"})}
        };
    }

    std::vector<agentlib::tool_example> get_examples() const override;


protected:
    bool validate_args_impl(const nlohmann::json& args, const agentlib::tool_context& ctx, std::string& out_error) const override;
    std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json& args) const override;

private:
    mutable run_shell_command_args parsed_args_;
};

} // namespace tools
