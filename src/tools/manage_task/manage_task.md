# `tools::manage_task_tool`

Unified base-family tool for listing, inspecting, waiting on, and cancelling background tasks managed by `agentlib::background_task_manager`.

## Goals & Constraints
- **Zero-Friction Inspection**: Calling `manage_task()` with no arguments returns an instant snapshot of all queued, running, and recent tasks.
- **Environment-Aware Blocking Wait**: Passing `task_id` blocks on a condition variable for up to `wait_sec` (defaulting to `30s` in native TUI or `90s` over MCP, clamped to `0..120s` so MCP clients never hit their 180s hard timeout).
- **Cancellation**: `action="cancel"` (alias `"kill"`) invokes the task's cancellation callback when available or detaches silently otherwise, immediately clearing the task from the active queue.

## Lessons Learned
- Always include the outstanding-tasks summary table on status/cancel responses so agents never lose sight of parallel background work.
