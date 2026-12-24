#pragma once

#include <optional>
#include <string>
#include "agentlib/llm_tool_action.h"
#include "agentlib/tool_validator.h"

namespace tools
{

struct manage_task_args {
	std::string action; // "list", "status", "wait_any", "log", or "cancel" ("kill" -> "cancel", "tail" -> "log")
	std::string task_id;
	std::optional<int> wait_sec; // nullopt -> default (0 if no task_id; ctx.default_wait_sec() if task_id given)
	size_t tail_lines{40};       // Number of recent log lines to return for action="log" (1..200)
};

class manage_task_tool : public agentlib::llm_tool_action
{
      public:
	explicit manage_task_tool(manage_task_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

      private:
	manage_task_args args_;
};

class manage_task_validator : public agentlib::tool_validator
{
      public:
	manage_task_validator() = default;
	~manage_task_validator() override = default;

	std::string get_name() const override { return "manage_task"; }
	std::string get_family() const override { return "base"; }
	std::string get_description() const override;
	nlohmann::json get_parameters_schema() const override;
	std::unordered_map<std::string, std::string> get_custom_parameter_aliases() const override;

      protected:
	bool validate_args_impl(const nlohmann::json &untrusted_args,
	                        const agentlib::tool_context &ctx,
	                        std::string &out_error) const override;
	std::unique_ptr<agentlib::llm_tool> create_tool_impl(const nlohmann::json &untrusted_args) const override;

      private:
	mutable manage_task_args args_;
};

} // namespace tools
