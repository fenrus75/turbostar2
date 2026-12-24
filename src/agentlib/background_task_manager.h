#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace agentlib
{

class tool_context;
class ai_agent;

enum class background_task_status {
	queued,
	running,
	completed,
	failed,
	cancelled
};

struct background_task_info {
	std::string task_id;
	std::string tool_name;
	std::string target_summary;
	background_task_status status{background_task_status::queued};
	int64_t progress_current{0};
	int64_t progress_total{0};
	std::string progress_label;
	std::string result_summary;
	std::string result_vfs_uri;
	std::string result_disk_path;
	double elapsed_sec{0.0};
	int start_delay_sec{0};
};

struct task_run_result {
	bool completed{false};
	bool succeeded{false};
	std::string task_id;
	std::string output;      // Full tool output when completed within wait_sec
	std::string status_text; // Concise backgrounded status message when still running/queued
};

struct background_task_entry;

// Thread-safe handle passed into long-running tool work lambdas for live progress
// reporting and cooperative cancellation. Default-constructed handles are safe no-ops
// for synchronous CLI/test invocations.
enum class task_parallelism {
	sequential, // Uses 1 worker slot
	parallel,   // Elastic static reservation: claims available slots up to max_needed (0 = unbounded)
	dynamic     // Dynamic pool: reserves 1 task slot and borrows/returns CPU slots via acquire_worker_slot()
};

struct task_concurrency_hint {
	task_parallelism mode{task_parallelism::sequential};
	size_t max_needed{1};

	static constexpr task_concurrency_hint sequential() noexcept
	{
		return {task_parallelism::sequential, 1};
	}
	static constexpr task_concurrency_hint parallel(size_t max_needed = 0) noexcept
	{
		return {task_parallelism::parallel, max_needed};
	}
	static constexpr task_concurrency_hint dynamic() noexcept
	{
		return {task_parallelism::dynamic, 1};
	}
};

class background_task_handle
{
      public:
	using progress_callback_fn = std::function<void(int64_t, int64_t, std::string_view)>;

	background_task_handle() = default;
	explicit background_task_handle(std::shared_ptr<background_task_entry> entry);
	explicit background_task_handle(progress_callback_fn progress_cb, size_t allocated_workers = 1);

	void set_progress(int64_t current, int64_t total, std::string_view stage = "");
	void set_stage(std::string_view stage);
	void append_log_line(std::string_view line);
	void set_cancel_callback(std::function<void()> cb);
	bool is_cancelled() const noexcept;
	std::string_view task_id() const noexcept;
	size_t allocated_workers() const noexcept;

      private:
	std::shared_ptr<background_task_entry> entry_;
	progress_callback_fn progress_cb_;
	size_t cli_allocated_workers_{1};
};

// Process-wide manager for bounded-wait auto-backgrounded tool tasks.
// Provides resource-aware gradual pacing (FIFO early-start of one task per freed slot),
// live progress reporting, cooperative/subprocess cancellation, VFS persistence under
// system://tasks/<task_id>.md, and reactive completion wakeup for native ai_agent sessions.
class background_task_manager
{
      public:
	using work_fn = std::function<bool(background_task_handle &handle, std::string &out_result, std::string &out_summary)>;

	static background_task_manager &get_instance();

	// Computes total parallel worker slot budget from host CPU cores and RAM:
	// fs_utils::get_max_parallel_jobs(2, 4) — reserves 4 GB for OS, 2 GB per job, >= 1.
	static size_t detect_soft_concurrency_limit();

	static std::string_view status_to_string(background_task_status st) noexcept;
	static std::string format_progress(int64_t current, int64_t total, std::string_view label);

	// RAII guard representing one dynamically borrowed CPU worker slot from the global pool.
	// Released automatically on destruction so concurrent parallel tasks dynamically share
	// all host cores and expand immediately when a sibling task finishes.
	class scoped_worker_slot
	{
	      public:
		scoped_worker_slot() = default;
		scoped_worker_slot(background_task_manager &mgr, const background_task_handle &handle);
		~scoped_worker_slot();

		scoped_worker_slot(const scoped_worker_slot &) = delete;
		scoped_worker_slot &operator=(const scoped_worker_slot &) = delete;
		scoped_worker_slot(scoped_worker_slot &&other) noexcept;
		scoped_worker_slot &operator=(scoped_worker_slot &&other) noexcept;

		[[nodiscard]] bool acquired() const noexcept { return acquired_; }

	      private:
		background_task_manager *mgr_{nullptr};
		bool acquired_{false};
	};

	// Current dynamic worker-slot budget (test override when set, else detect_soft_concurrency_limit()).
	size_t worker_slot_budget() const;

	// Acquire one dynamic worker slot from the process-wide pool (wakes promptly on cancellation/shutdown).
	[[nodiscard]] scoped_worker_slot acquire_worker_slot(const background_task_handle &handle);

	// Execute work with a bounded synchronous wait.
	// - wait_sec < 0: run inline synchronously (CLI mode, zero thread overhead).
	// - wait_sec == 0: start immediately in background and return task_id.
	// - wait_sec > 0: wait up to wait_sec (plus any gradual start delay when wait_is_default is true),
	//   returning full output if completed in time or promoting seamlessly to a background task.
	task_run_result run_with_wait(std::string_view prefix,
	                              std::string_view tool_name,
	                              std::string_view target_summary,
	                              int wait_sec,
	                              bool wait_is_default,
	                              tool_context &ctx,
	                              work_fn work,
	                              task_concurrency_hint concurrency = task_concurrency_hint::sequential());

	// Wait up to wait_sec (0 = instant snapshot) for task_id to finish.
	// Optionally populates out_result with the task's output if completed.
	std::optional<background_task_info> wait_for_task(std::string_view task_id,
	                                                  int wait_sec,
	                                                  std::string *out_result = nullptr);

	// Wait up to wait_sec for ANY currently queued/running task to finish.
	// Returns the first task that finishes (with out_result populated), or std::nullopt if none finish in time.
	std::optional<background_task_info> wait_for_any_task(int wait_sec,
	                                                      std::string *out_result = nullptr);

	// Cancel a queued or running task. Sets out_had_callback to true if the task registered
	// an active cancellation callback (e.g. subprocess kill), or false if detached silently.
	bool cancel_task(std::string_view task_id, bool &out_had_callback);

	// Bridge externally managed interactive sessions (e.g. run_executable app-<id> / gdb-<id>)
	// into the global task table for unified manage_task visibility and cancellation without
	// consuming batch concurrency slots.
	void register_external_task(std::string_view task_id,
	                            std::string_view tool_name,
	                            std::string_view target_summary,
	                            std::function<void()> cancel_cb = nullptr);
	void complete_external_task(std::string_view task_id,
	                            background_task_status final_status,
	                            std::string_view summary = "",
	                            std::string_view output = "");

	std::optional<background_task_info> get_task_info(std::string_view task_id) const;
	std::vector<background_task_info> list_tasks() const;
	std::string read_task_output(std::string_view task_id) const;
	// Returns the last `max_lines` streamed log lines from the task's in-memory ring buffer
	// (up to 200 lines), or std::nullopt if `task_id` does not exist.
	std::optional<std::vector<std::string>> tail_task_log(std::string_view task_id,
	                                                      size_t max_lines = 40,
	                                                      uint64_t *out_total_lines = nullptr) const;
	bool task_exists(std::string_view task_id) const;

	// Markdown formatters for manage_task and system://tasks/index.md
	// When include_completed is true and max_completed > 0, caps completed history rows to the
	// most recent `max_completed` tasks (always keeping all active tasks) to avoid token bloat.
	std::string format_tasks_table(bool include_completed = true, size_t max_completed = 10) const;
	std::string format_index_markdown(size_t max_completed = 10) const;

	// Cleanly cancel and join all active worker threads (called on process shutdown).
	void shutdown();

	// Test helpers
	void set_soft_concurrency_limit_for_test(size_t limit);
	void set_pacing_step_ms_for_test(int step_ms);
	void clear_for_test();

      private:
	background_task_manager() = default;
	~background_task_manager();
	background_task_manager(const background_task_manager &) = delete;
	background_task_manager &operator=(const background_task_manager &) = delete;

	size_t compute_allocated_slots_locked(task_concurrency_hint hint, size_t total_budget) const noexcept;
	void wake_earliest_queued_locked();
	void prune_completed_locked();
	void reap_finished_threads_locked();
	static background_task_info snapshot_locked(const background_task_entry &entry,
	                                            std::chrono::steady_clock::time_point now);

	/*
	 * mutex_ protects all task records (tasks_, task_order_), the FIFO queued_task_ids_ deque,
	 * running_count_, next_id_, shutdown_requested_, test overrides, and finished_threads_.
	 * Locking Rules:
	 * - Never held while executing tool work_fn, invoking cancel callbacks, performing disk I/O
	 *   for full task outputs, or notifying ai_agent.
	 * - Paired with cv_ for bounded waits, gradual pacing delays, and FIFO early-start wakeups.
	 */
	mutable std::mutex mutex_;
	std::condition_variable cv_;
	std::unordered_map<std::string, std::shared_ptr<background_task_entry>> tasks_;
	std::deque<std::string> task_order_;
	std::deque<std::string> queued_task_ids_;
	std::vector<std::thread> worker_threads_;
	size_t running_count_{0};
	uint64_t next_id_{1};
	bool shutdown_requested_{false};
	size_t test_soft_limit_{0};
	int pacing_step_ms_{2000};

	/*
	 * worker_slots_mutex_ protects active_worker_slots_ and is paired with worker_slots_cv_
	 * for the process-wide dynamic CPU worker-slot pool (scoped_worker_slot).
	 * Locking Rules:
	 * - Independent of mutex_ (never held while acquiring mutex_).
	 * - Released before running any user/subprocess work; held only to increment/decrement
	 *   active_worker_slots_ and wait on worker_slots_cv_.
	 */
	mutable std::mutex worker_slots_mutex_;
	std::condition_variable worker_slots_cv_;
	size_t active_worker_slots_{0};
};

} // namespace agentlib
