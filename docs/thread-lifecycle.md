# Turbostar Thread Lifecycle & Fast Exit Architecture Blueprint

This document defines the architectural blueprint, design patterns, and coding standards for thread management and subprocess teardown in Turbostar. Adherence to these guidelines is critical to maintaining a highly responsive user interface and achieving near-instantaneous exit times (under 50ms).

---

## 1. Thread Inventory in Turbostar

The Turbostar editor leverages a multi-threaded architecture to decouple heavy I/O, subprocess communication, and LLM reasoning from the primary user interface thread.

| Thread Name | Owner Class | Lifetime | Teardown Mechanism |
| :--- | :--- | :--- | :--- |
| **Main / UI Thread** | `editor` / `main()` | App start to App exit | Direct return from `main()` |
| **Git Status Worker** | `git_manager` | App start to Editor exit | Mutex + `std::condition_variable` + flag |
| **LLM Background Summarizer** | `ai_agent` | Agent session | Cancellation of `httplib_transport` + exit flag |
| **LSP Connection Message Reader** | `lsp_manager` | LSP Server runtime | Stream shutdown + exit flag + thread join |
| **MCP Startup Coordinator** | `mcp_manager` | Startup phase | Short-lived thread join |
| **MCP Tool Generation Worker** | `mcp_manager` | App runtime | Mutex + `std::condition_variable` + exiting flag |
| **MCP Subprocess Reader (STDOUT/STDERR)** | `mcp_server` | Subprocess runtime | Process kill (`SIGKILL`) + pipe close + join |
| **Process Run PTY Reader** | `process_runner` | Subprocess runtime | Process kill (`SIGKILL`) + pipe close + join |
| **Mapped File Readahead Worker** | `mapped_file` | Lazy start to `project_manager::shutdown()` | Mutex + `std::condition_variable` + `shutdown_cache()` join |
| **Background Task Workers (`bg_<id>`)** | `background_task_manager` | Bounded-wait async tool runs | Cancellation callbacks + `cv_.notify_all()` + `shutdown()` join (no detached threads) |
---

## 1.1 The Distinction Between `is_running_` and `is_exiting()`

A clear distinction must be maintained between the local UI loop flag and the global application shutdown state:

| Property | `is_running_` (in `editor`) | `is_exiting()` (in `project_manager`) |
| :--- | :--- | :--- |
| **Scope** | Local member of the `editor` class (Main Thread only). | Global atomic state accessible by all background threads. |
| **Purpose** | Controls the ncurses main loop execution. | Signals background processes/threads to cancel and abort. |
| **Lifecycle** | Set to `false` when a clean quit is committed (after saving/discarding all dirty documents) or a force quit is triggered. | Set to `true` immediately after the `is_running_` loop terminates (or in `editor`'s destructor as a fallback). |
| **Thread Safety** | Non-thread-safe. Must only be accessed by the main UI thread. | Fully thread-safe (`std::atomic<bool>`). |
| **Abortability** | Can be aborted (e.g. user hits "Cancel" on a save prompt, keeping `is_running_` `true`). | Irreversible. Once `true`, the application is exiting. |

> [!NOTE]
> During exit, the user may have unsaved files. The editor dispatches a `quit` event, but does **not** set `is_running_ = false` yet; it first prompts the user to save/discard each file. If the user selects **"Cancel"**, the exit sequence is aborted, and the editor remains fully running. 
> 
> By keeping `project_manager::is_exiting()` set to `false` during this prompt phase, we prevent background services (like LSP or MCP) from being killed prematurely. Only after all prompts are resolved and `is_running_` becomes `false` does `project_manager::set_exiting(true)` execute.

---

## 2. Core Thread Design Patterns

To prevent exit delays and hangs, all threads in Turbostar must implement one of the following termination patterns.

### Pattern A: Mutex / Condition Variable Queue Worker

For background workers that poll or wait for jobs from an internal queue (e.g., `git_manager`, `ai_agent` background summary thread).

> [!IMPORTANT]
> **Key Rule**: The worker thread must check the shutdown flag *both* inside the condition variable predicate and immediately after waking up.

#### Implementation Template
```cpp
// 1. Teardown trigger (invoked from Main Thread)
void stop_worker() {
	is_exiting_ = true;
	cv_.notify_all(); // Wake up the thread immediately
	if (worker_thread_.joinable()) {
		worker_thread_.join(); // Blocks briefly until thread finishes current pass
	}
}

// 2. Loop structure (running on Worker Thread)
void worker_loop() {
	while (!is_exiting_) {
		Job job;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			cv_.wait(lock, [this] { return !queue_.empty() || is_exiting_; });

			if (is_exiting_) {
				break;
			}
			job = queue_.front();
			queue_.pop();
		}
		process(job);
	}
}
```

---

### Pattern A.1: Timed Polling Loops (Max Sleep Rule)

If a background thread runs a timed loop (e.g. periodically checking file timestamps or refreshing state every few seconds), it must never block the thread using a long `std::this_thread::sleep_for()` call. 

If a thread is sleeping for 1 second, it will take up to 1 second to respond to a shutdown signal, directly causing a 1-second hang during exit.

> [!IMPORTANT]
> **Recommended Approach**:
> 1. **Option 1: Short Sleeps ($\le$ 50ms)**: Keep loop sleep intervals to at most **50ms** per iteration if using direct sleeps (e.g., `sleep_for(milliseconds(30))`). For longer periods (e.g., 5 seconds), use a loop counter:
>    ```cpp
>    int check_counter = 0;
>    while (!is_exiting_) {
>        std::this_thread::sleep_for(std::chrono::milliseconds(30));
>        if (++check_counter >= 166) { // ~5 seconds (5000ms / 30ms)
>            check_counter = 0;
>            perform_periodic_check();
>        }
>    }
>    ```
> 2. **Option 2: Interruptible Waits via Condition Variables (Preferred)**: Instead of `sleep_for`, use `cv.wait_for()` to perform interruptible sleeps that wake up instantly upon a shutdown notification:
>    ```cpp
>    while (!is_exiting_) {
>        std::unique_lock<std::mutex> lock(mutex_);
>        cv_.wait_for(lock, std::chrono::seconds(5), [this] { return is_exiting_; });
>        if (is_exiting_) break;
>        perform_periodic_check();
>    }
>    ```

---

### Pattern B: Subprocess I/O Reader Thread

For threads that run in a loop blocking on synchronous I/O read operations (e.g., pipes or sockets connected to a subprocess like LSP or MCP).

```mermaid
sequenceDiagram
    participant M as Main Thread
    participant W as Reader Thread
    participant P as Subprocess (LSP/MCP)

    Note over M,W: Normal Operation
    W->>W: Blocks on read(fd)
    
    Note over M,W: Shutdown Triggered
    M->>M: Set stop_flag = true
    
    rect rgb(250, 240, 240)
        Note over M,P: Pipe/Socket teardown
        M->>P: Close file descriptors (stdout_fd/stderr_fd)
        M->>P: Send SIGTERM to Subprocess
        P->>W: read() returns EOF/Error (EBADF)
        W->>W: Detects closed stream, exits loop
        M->>W: reader_thread.join() (instant)
        Note over M,P: Subprocess reaping
        M->>P: waitpid(WNOHANG) or wait with 50ms timeout
        alt Subprocess did not exit
            M->>P: Send SIGKILL
        end
    end
```

> [!CAUTION]
> **The Anti-Pattern**: Setting `is_running_ = false` and calling `join()` *without* closing the file descriptors or killing the process. Since the read operation blocks indefinitely, the thread will never see the flag, causing a hang.

#### Implementation Template
```cpp
// 1. Teardown trigger (invoked from Main Thread)
void stop_reader() {
	is_running_ = false;

	// Close standard handles first to unblock read() in the thread
	if (stdout_fd_ >= 0) {
		close(stdout_fd_);
		stdout_fd_ = -1;
	}

	// Kill the child process (or send SIGTERM)
	if (pid_ > 0) {
		kill(pid_, SIGTERM);
	}

	// Join is now instant because read() returned immediately due to EBADF/EOF
	if (reader_thread_.joinable()) {
		reader_thread_.join();
	}
}
```

---

### Pattern C: Asynchronous / Detached Threads

Used only for dynamic, one-off background operations spawned by agent tools (e.g. running a long compiler command in the background). 

> [!WARNING]
> Detached threads must use a `std::weak_ptr` when referencing parent context structures (such as `ai_agent`). Referencing `shared_from_this()` directly will extend the lifetime of the parent, preventing it from being destructed and stopping its threads on shutdown!

#### Implementation Template
```cpp
std::weak_ptr<ai_agent> weak_agent = shared_from_this();

std::thread([weak_agent]() {
	// Perform heavy task
	run_compiler();

	// Check if parent still exists before updating status
	if (auto agent = weak_agent.lock()) {
		agent->inject_context("system", "Build completed.");
	}
}).detach();
```

---

## 3. Subprocess Teardown & Fast Exit Protocol

When exiting the editor, child processes (LSP language servers, MCP servers, running debuggers) can delay the shutdown sequence. To avoid blocking:

1. **Close Pipes First**: Always close the parent ends of the communication pipes first. This signals EOF to the child and unblocks the local reader thread.
2. **Terminate Asynchronously / With Timeout**:
   - Send `SIGTERM` to allow the child to perform cleanup.
   - Run a non-blocking poll loop (`waitpid(pid, &status, WNOHANG)`) with a maximum total timeout of **50ms**.
   - If the process is still running after 50ms, issue `SIGKILL` to force exit and immediately reap using `waitpid(pid, &status, 0)`.
3. **Avoid Indefinite Blocks**: Never call blocking wait operations (`waitpid(pid, nullptr, 0)` or `Process::wait()`) directly on the main thread if the child process might ignore `SIGTERM` or take a long time to shutdown.

---

## 3.1 Pipelining Shutdown: "Request Async First, Then Wait for Everyone"

When coordinating the shutdown of multiple services, threads, or subprocesses, sequentially stopping them one-by-one is a major bottleneck (causing exit latencies to scale linearly with the number of services). 

> [!TIP]
> **Recommended Teardown Pattern**: 
> 1. **Signal/Request Stop to Everyone (Asynchronously)**: Fire all asynchronous termination requests, close pipes, send signals, and flag threads to stop *first*.
> 2. **Block and Wait/Join Everyone (Synchronously)**: Only after all services have been notified do we execute the blocking `join()` or `wait()` steps.
> 
> This pipelines the teardown phase so all background services perform cleanup and terminate *concurrently in parallel*, reducing total exit latency to the maximum teardown duration of a single service (instead of the sum of all durations).

---

## 3.2 Deadlock Prevention: Mutex Scope & Blocking I/O

> [!CAUTION]
> **Do Not Hold Mutexes Across Blocking I/O**:
> Never call blocking network requests, file reads, or process handshake commands (such as `send_request` or `initialize`) while holding a state mutex (e.g. `state_mutex_` protecting a service's lifecycle).
> 
> Doing so blocks other threads (including the main UI thread during shutdown) from checking or modifying the service's state, and leads to self-deadlocks if the error handler of the blocking call tries to clean up the service (which invokes `stop()` and tries to acquire the same mutex).
> 
> **Correct Pattern**:
> 1. Acquire the state mutex, verify pre-conditions, spawn the process, and update primitive states.
> 2. **Release/unlock the mutex**.
> 3. Perform the blocking handshake/query requests.
> 4. Re-acquire the mutex to update the final initialization status or tools lists.

### Example: Concurrent LSP Shutdown
Instead of sequentially stopping each language server on the main thread, Turbostar starts a pool of short-lived helper threads to shut down each server concurrently, and then joins the helper threads:

```cpp
void lsp_manager::stop()
{
	std::lock_guard<std::mutex> lock(servers_mutex_);
	std::vector<std::thread> stop_threads;

	// Phase 1: Notify all servers in parallel
	for (auto &server : servers_) {
		if (!server->is_running) continue;

		stop_threads.push_back(std::thread([server]() {
			server->message_handler->sendRequest<lsp::requests::Shutdown>();
			server->message_handler->sendNotification<lsp::notifications::Exit>();
			server->process->terminate(); // Synchronously waits for this child
			server->is_running.store(false);
			if (server->message_thread.joinable()) {
				server->message_thread.join();
			}
		}));
	}

	// Phase 2: Join all termination threads
	for (auto &t : stop_threads) {
		if (t.joinable()) t.join();
	}
	servers_.clear();
}
```

---

## 4. Case Study: LSP Manager Exit Latency

In `lsp_manager::lsp_stop()`, the main thread blocks during exit:
```cpp
// Delay source
if (server->process) {
    server->process->terminate(); // Synchronously calls waitpid(..., 0)
}
```
If the LSP process (e.g. `clangd` or `gopls`) is cleaning up cache, it blocks the main thread for 500ms+. 

**The Fix**:
* Signal the process, close pipes, and join the reader thread.
* Let the process reap asynchronously or kill it with `SIGKILL` if it exceeds the 50ms timeout threshold, preventing any visible exit lag for the user.
