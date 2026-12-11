#pragma once
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include "agent_properties.h"
#include "agent_run_registry.h"
#include "document_provider.h"
#include "event_queue.h"
#include "file_security_manager.h"

namespace agentlib
{

class ai_agent; // Forward declaration

struct file_drift_state {
	int cumulative_shift = 0;
	int edit_turns = 0;
};

enum class lsp_health_state { unknown, clean, dirty };

struct file_health_state {
	lsp_health_state state = lsp_health_state::unknown;
	std::string originating_edit_id;
};

struct codemap_history_entry {
	std::filesystem::file_time_type last_mtime{};
	// Maps symbol name -> steady_clock timestamp when it was reported
	std::unordered_map<std::string, std::chrono::steady_clock::time_point> reported_symbols;
};

// A placeholder for the context that tools will receive.
// In a full integration, this would hold references to the active document,
// event queue, or other Turbostar editor state.
class tool_context
{
      public:
	file_security_manager fs_security{};
	document_provider *doc_provider = nullptr;
	event_queue *queue = nullptr;
	ai_agent *active_agent = nullptr;
	agent_properties properties{};
	bool mutation_possible = true;
	bool is_cli_mode = false;
	bool is_mcp_mode = false;
	std::string tool_call_id{};
	std::shared_ptr<agent_run_registry> run_registry{std::make_shared<agent_run_registry>()};

	// Returns true when this tool context belongs to a native interactive TUI ai_agent
	// that can receive reactive completion notifications via inject_untrusted_context().
	bool supports_reactive_notify() const noexcept
	{
		return active_agent != nullptr && !is_mcp_mode && !is_cli_mode;
	}

	// Default bounded-wait window (seconds) before long-running tools auto-background:
	// - CLI mode: -1 (synchronous, no backgrounding)
	// - Native TUI agent: 30s (reactive wakeup makes backgrounding cheap)
	// - External MCP client (is_mcp_mode or active_agent == nullptr): 90s (safely below 180s MCP timeout)
	int default_wait_sec() const noexcept
	{
		if (is_cli_mode) {
			return -1;
		}
		return supports_reactive_notify() ? 30 : 90;
	}

	// Default execution timeout (seconds) for long-running EDA/build/sim tools:
	// - CLI mode: 86400s (24h; user can Ctrl-C anytime)
	// - Agent / MCP mode: 600s (10 minutes)
	int default_tool_timeout_sec() const noexcept
	{
		return is_cli_mode ? 86400 : 600;
	}

	// Maximum allowed explicit timeout_sec:
	// - CLI mode: 86400s (24h)
	// - Agent / MCP mode: 3600s (1h)
	int max_tool_timeout_sec() const noexcept
	{
		return is_cli_mode ? 86400 : 3600;
	}

	// Callback to trigger a UI redraw during long-running tool executions
	std::function<void()> trigger_ui_update{};

	// Optional live progress callback for synchronous CLI invocations (wait_sec < 0).
	// Signature: (current, total, stage) where total == 0 indicates indeterminate stage.
	std::function<void(int64_t, int64_t, std::string_view)> progress_callback{};

	// Optional reactive completion notification callback for native TUI ai_agent sessions.
	// Signature: (source_label, message, trigger_wakeup). Registered by ai_agent using a
	// weak_ptr to itself so background_task_manager does not link against ai_agent.cpp.
	std::function<void(const std::string &, const std::string &, bool)> reactive_notify_callback{};

	// Callback to check if a tool family is active
	std::function<bool(const std::string &)> is_family_active{};

	// File drift tracking state across a session
	std::unordered_map<std::string, file_drift_state> file_drift_tracker{};

	// File health tracking state machine (CLEAN / DIRTY / UNKNOWN) across a session
	std::unordered_map<std::string, file_health_state> file_health_tracker{};
	size_t edit_sequence_counter = 0;

	// Recent grep search patterns for codemap relevance boosting
	std::deque<std::string> recent_grep_patterns{};

	// Per-file codemap history tracking for deduplication
	std::unordered_map<std::string, codemap_history_entry> codemap_history{};

	// One-time session hint flag for fs_file_codemap tool availability in truncated codemaps
	bool has_hinted_fs_file_codemap = false;

	// Set of type definitions already reported to the agent in this session (for deduplication)
	std::set<std::string> reported_type_definitions{};

	// Timestamp when the fs_batch_read tip was last shown (rate limited to once per 5 minutes)
	std::chrono::steady_clock::time_point last_batch_read_tip_time{};
};

} // namespace agentlib
