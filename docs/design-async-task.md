# Unified Async Task & Progress Architecture

This document describes TurboStar's unified bounded-wait asynchronous task architecture (`agentlib::background_task_manager`), live progress reporting API (`background_task_handle`), resource-aware gradual pacing, `system://tasks/` VFS persistence, and the `manage_task` tool. All long-running batch tools MUST follow this architecture so behavior is identical across native TUI sessions, external MCP clients (`turbomcp`), and standalone CLIs.

---

## 1. Core Model: Bounded-Wait Auto-Backgrounding

Instead of a separate `async: bool` flag, long-running tools accept a single standardized **`wait_sec`** parameter (`integer`, optional, `0..120`):

- **Global parameter aliases** (registered in `src/agentlib/tool_validator.cpp`): `wait_for_time`, `wait_seconds`, `wait_before_async` automatically normalize to `wait_sec`.
- **Environment-aware defaults** (`agentlib::tool_context::default_wait_sec()`):
  - **Native TurboStar TUI (`ctx.active_agent != nullptr`)**: **`30s`** — reactive completion notifications make backgrounding cheap while keeping the UI responsive.
  - **External MCP (`ctx.active_agent == nullptr`)**: **`90s`** — comfortably below typical 180s MCP client timeouts while minimizing resume round-trips.
  - **Standalone CLI (`ctx.is_cli_mode == true`, e.g., `turbostar-verilog`)**: **`-1`** — inline synchronous fast path with zero thread overhead.
- **`wait_sec = 0`**: starts immediately in the background and returns the `task_id` for explicit parallel fan-out.
- **Fast path**: if the work completes within `wait_sec`, the tool returns its full result directly in the same turn.
- **Auto-backgrounding**: if still running when `wait_sec` expires, the task continues running in the background and the tool returns:
  - `task_id` (monotonic readable ID: `sim-1`, `formal-2`, `pnr-3`, `build-4`, `test-5`, `cmd-6`, etc.)
  - Current live progress (`current/total (pct%) — stage`)
  - Output VFS URI (`system://tasks/<task_id>.md`)
  - Next-step hint (`manage_task(task_id="...")` or `manage_task()`)
  - In native TUI sessions (`ctx.active_agent != nullptr`): an explicit note that the agent will be notified automatically upon completion (avoiding unnecessary polling).
- **`timeout_sec` vs. `wait_sec`**: `wait_sec` bounds how long *a single tool call* blocks before returning a `task_id`; `timeout_sec` (default `600s`, max `3600s`, with global aliases `timeout` and `timeout_seconds`) bounds total wall-clock runtime of the underlying job (or per-module / per-testbench unit) before it is killed. `fs_utils::execute_command_sync(..., is_cancelled)` also honors `handle.is_cancelled()` so cancelling a task kills active `sby`, `nextpnr`, `yosys`, or `verilator` subprocesses immediately.

---

## 2. Core Components

### 2.1 `agentlib::background_task_manager`
- **Files**: `src/agentlib/background_task_manager.{h,cpp,md}`
- **Singleton lifecycle**: Tracks all worker threads in `worker_threads_` (no detached threads) and joins them cleanly on `shutdown()` per `docs/thread-lifecycle.md`.
- **Task states**: `queued` → `running` → `completed | failed | cancelled`.
- **Retention**: Keeps all `queued`/`running` tasks plus the last 50 completed tasks in memory and under `<project_tmp>/tasks/<task_id>.md`.
- **Dual-mode completion**:
  - Persists full output to `<project_tmp>/tasks/<task_id>.md` (served at `system://tasks/<task_id>.md`).
  - Wakes any blocked `manage_task(task_id=...)` callers via `cv_.notify_all()`.
  - If `was_backgrounded` and `ctx.active_agent` is still alive (native TUI), injects a reactive system completion notice via `agent->inject_untrusted_context("system", ..., true)` (suppressed if cancelled).

### 2.2 Resource-Aware Gradual Pacing & Weighted Slot Budget (No $O(N^2)$ Oversubscription)
Rather than a hard concurrency cap or letting nested parallel tools spawn $N \times N$ workers, all tools share a central hardware helper (`fs_utils::get_max_parallel_jobs(ram_gb_per_job = 2, os_reserve_gb = 4)`) and weighted slot accounting in `background_task_manager`:

1. **Central Hardware Worker Budget (`fs_utils::get_max_parallel_jobs`)**:
   - Reserves **`4 GB`** for the OS before computing memory capacity: `usable_ram_gb = max(0, total_ram_gb - 4)`.
   - Allocates **`2 GB`** per heavy parallel job (integer division rounds down): `mem_slots = usable_ram_gb / 2`.
   - `total_budget = max(1, min(cpu_cores, mem_slots))` (always at least `1`).
   - Pass `ram_gb_per_job = 0` for lightweight memory-neutral CPU scans (e.g. `fs_grep_files`).
2. **Per-Task Concurrency Profile (`task_concurrency_hint`) & Elastic Worker Allocation**:
   - Each tool declares either `task_concurrency_hint::sequential()` (1 slot) or `task_concurrency_hint::parallel(max_needed)` (elastic: claims remaining free slots up to `max_needed`, or `total_budget` when `max_needed == 0`).
   - Tools query `handle.allocated_workers()` inside their worker lambda and pass it directly to `meson compile -j <N>`, `cmake --build -j <N>`, `MESON_TESTTHREADS=<N>`, `ctest -j <N>`, or Verilator parallel build workers.
3. **Gradual start delay**:
   - When `running_count_ < total_budget`: `start_delay_sec = 0` (immediate start, claiming `allocated_workers` slots).
   - When `running_count_ >= total_budget`: `overflow = (running_count_ - total_budget) + 1`, `start_delay_sec = min(30, overflow * 2)` seconds (`2s, 4s, 6s, ...`, capped at `30s`).
   - Queued workers wait on `cv_` in FIFO order (`queued_task_ids_`).
3. **Single-task FIFO early start (no thundering herd)**:
   - Whenever a running task finishes or is cancelled, `wake_earliest_queued_locked()` pops **only the single earliest-queued task** from `queued_task_ids_`, sets `early_start = true`, and notifies `cv_` so that one task starts immediately while remaining queued tasks keep pacing.
   - Once a queued task's `start_delay_sec` expires, it starts anyway so long-running jobs never starve new ones.
4. **Default `wait_sec` compensation**:
   - When using the default `wait_sec` (not an explicit `wait_sec=0`), the effective wait window grows by `start_delay_sec` (`min(120, default_wait_sec + start_delay_sec)`) so pacing delay does not prematurely background a fast task.

### 2.3 Live Progress & Cancellation (`background_task_handle`)
Inside a `run_with_wait` worker lambda, tools receive a `background_task_handle &handle`:
- `handle.set_progress(current, total, stage)` — reports structured `current/total (pct%) — stage` (e.g., `14/40 (35%) — tb_alu.sv` or `800/1200 (67%) — Compiling foo.cpp`).
- `handle.set_stage(stage)` — reports an indeterminate stage label (e.g., `"Synthesizing top"`).
- `handle.set_cancel_callback(cb)` — registers an active cancellation hook (e.g., killing a child process group or terminating an interactive run).
- `handle.is_cancelled()` — cooperative cancellation check between iterations (testbenches, formal modules, P&R seeds) or inside `terminal_command_runner::set_cancel_check(...)`.

For subprocess-backed tools, `tools::terminal_command_runner` (`src/tools/terminal_command_runner.h`) provides:
- `set_cancel_check([&handle]() { return handle.is_cancelled(); })` — wired into `command_runner::should_continue()`, which kills the child process group (`kill(-pid, SIGKILL)`) immediately on cancellation.
- `set_line_callback(...)` + inline helpers `parse_ninja_progress_line` and `parse_test_progress_line` for live Ninja (`[cur/tot]`) and Meson/CTest (`cur/tot`) progress extraction.

### 2.4 VFS Endpoints (`system://tasks/`)
Registered in `src/vfs/system_vfs_provider.cpp`:
- `system://tasks/index.md` — live Markdown table of all active and recent tasks (`Task ID | Tool | Target | Status | Progress | Elapsed | Output URI`).
- `system://tasks/<task_id>.md` — full persisted output of a completed task, or a live progress snapshot if still queued/running.

### 2.5 Unified Management Tool (`manage_task`)
- **Files**: `src/tools/manage_task/` (`base` tool family, exposed in both TUI and MCP).
- **Parameters**:
  - `action` (`"list" | "status" | "wait_any" | "log" | "tail" | "cancel" | "kill"`, optional): defaults to `"list"` when `task_id` is omitted, `"status"` when `task_id` is provided (`"kill"` aliases `"cancel"`, `"tail"` aliases `"log"`). `"wait_any"` blocks up to `wait_sec` until *any* currently active task finishes and returns its result alongside remaining outstanding tasks. `"log"` returns an instant sneak-peek of the last `tail_lines` streamed log lines from the task's in-memory 200-line ring buffer (populated via `handle.append_log_line(...)`).
  - `task_id` (`string`, optional): target task ID (required for `"log"`/`"tail"` and `"cancel"`/`"kill"`).
  - `wait_sec` (`integer`, optional, `0..120`): defaults to **`0`** when `task_id` is omitted (instant snapshot), and to `ctx.default_wait_sec()` (`30s` TUI / `90s` MCP) when `task_id` is provided for `"status"`.
  - `tail_lines` (`integer`, optional, `1..200`, default `40`): number of recent log lines to return when `action` is `"log"`/`"tail"`.
- **Output**: Always includes a compact table of currently active (`running`/`queued`) tasks alongside the requested status, inline result (capped at 12 KB with full output pointer to `system://tasks/<task_id>.md`), or cancellation confirmation.

### 2.6 Interactive Process Bridge (`run_executable` / `agent_run_registry`)
- `background_task_manager::register_external_task(...)` and `complete_external_task(...)` bridge interactive `run_executable` sessions (`app-<id>`, `gdb-<id>`) into the global task table **without** consuming batch `running_count_` concurrency slots.
- Interactive control remains on specialized tools (`agent_write_to_run`, `agent_get_run_screenshot`, `agent_get_run_terminaldump`, `agent_wait_for_app`, `agent_terminate_run`), while `manage_task(action="list")` shows all active runs and `manage_task(action="cancel", task_id="app-<id>")` terminates the run cleanly.
- Subagent-spawning tools (`perform_code_review`, `markdown_extract`) remain on `subagent_manager`.

---

## 3. Recipe: Adding Async Support to a New Tool

1. **Validator & Schema**:
   - Add `int wait_sec{-1};` to the tool's args struct.
   - Add `"wait_sec"` (`type: "integer"`, `0..120`) to `get_parameters_schema()` (global aliases `wait_for_time` / `wait_seconds` / `wait_before_async` work automatically).
   - Clamp `wait_sec` to `0..120` when explicitly provided.
2. **Thread-Safe Capture in `execute(tool_context &ctx)`**:
   - Perform fast synchronous pre-flight steps (saving documents, resolving paths/targets, user permission prompts) on the caller thread.
   - **Never capture `this` or `&ctx` in the worker lambda**: `tool_registry` destroys the `llm_tool` instance as soon as `execute()` returns a backgrounded status string. Capture `args_`, resolved paths, `ctx.fs_security` (by value), and `std::weak_ptr<ai_agent>` instead.
3. **Run via `background_task_manager::run_with_wait(...)`**:
   ```cpp
   bool wait_is_default = (args_.wait_sec < 0);
   int wait_sec = wait_is_default ? ctx.default_wait_sec() : std::clamp(args_.wait_sec, 0, 120);
   auto task_res = agentlib::background_task_manager::get_instance().run_with_wait(
       "myprefix", "my_tool", target_summary, wait_sec, wait_is_default, ctx,
       [captured_args](agentlib::background_task_handle &handle,
                       std::string &out_result,
                       std::string &out_summary) -> bool {
           handle.set_progress(0, total_items, "Starting...");
           for (size_t i = 0; i < total_items; ++i) {
               if (handle.is_cancelled()) {
                   out_summary = "Cancelled";
                   return false;
               }
               handle.set_progress(static_cast<int64_t>(i), static_cast<int64_t>(total_items), item_name);
               // ... work ...
           }
           out_result = formatted_report;
           out_summary = "Completed";
           return true;
       });
   return task_res.completed ? task_res.output : task_res.status_text;
   ```
4. **Subprocess-backed tools**: wire `runner.set_cancel_check([&handle]() { return handle.is_cancelled(); })` and `runner.set_line_callback(...)` to report progress live and terminate cleanly on cancel.
