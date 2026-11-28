# Background Task Manager (`agentlib::background_task_manager`)

## Goals & Responsibilities
Manages bounded-wait auto-backgrounded tool executions across both native TurboStar TUI sessions and external MCP (`turbomcp`) clients.

Key capabilities:
1. **Bounded-Wait Auto-Backgrounding (`run_with_wait`)**: Tools run synchronously for up to `wait_sec` (default `30s` native TUI, `90s` MCP, inline synchronous in CLI). Fast jobs return their full output in 1 turn; slow jobs seamlessly promote to tracked background tasks with readable IDs (`sim-1`, `formal-2`, `build-3`) and `system://tasks/<task_id>.md` persistence.
2. **Resource-Aware Gradual Pacing**: Computes `soft_limit = min(max(2, cores/4), max(2, ram_gb/4))`. When overloaded, new tasks enter `queued` with a gradual start delay (`2s * overflow`, capped at `30s`). Finishing or cancelling a running task wakes **only the single earliest-queued task** (FIFO) to avoid thundering herds. Default `wait_sec` windows grow by `start_delay_sec` (capped at 120s).
3. **Structured Progress & Cooperative Cancellation (`background_task_handle`)**: Workers report `current/total` progress and stage labels live, and register optional cancel callbacks (e.g., killing child subprocesses). Non-interruptible tasks detach silently on cancel without waking the agent.
4. **Dual-Mode Completion Notification**: Over MCP, agents inspect/wait via `manage_task` and read `system://tasks/<task_id>.md`; in native TUI sessions, completed background tasks also trigger reactive wakeup via `ai_agent::inject_untrusted_context`.

## Lessons Learned
- Always track worker `std::thread` handles and join them cleanly in `shutdown()` rather than detaching raw threads (per `docs/thread-lifecycle.md`).
- Waking only `queued_task_ids_.front()` when a slot frees prevents thundering-herd CPU spikes when multiple slow tasks are queued simultaneously.
