#include "agentlib/background_task_manager.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <unistd.h>

#include "agentlib/tool_context.h"
#include "fs_utils.h"

namespace fs = std::filesystem;

namespace agentlib
{

struct background_task_entry {
	std::string task_id;
	std::string tool_name;
	std::string target_summary;
	background_task_status status{background_task_status::queued};
	int64_t progress_current{0};
	int64_t progress_total{0};
	std::string progress_label;
	std::string result_summary;
	std::string result_output;
	std::string result_vfs_uri;
	std::string result_disk_path;
	std::chrono::steady_clock::time_point created_at{};
	std::chrono::steady_clock::time_point started_at{};
	std::chrono::steady_clock::time_point finished_at{};
	int start_delay_sec{0};
	size_t allocated_workers{1};
	bool early_start{false};
	bool was_backgrounded{false};
	bool result_delivered{false};
	std::atomic<bool> cancel_requested{false};
	/*
	 * entry_mutex protects progress fields, log_ring / total_log_lines, and cancel_cb when updated
	 * from worker threads independently of background_task_manager::mutex_.
	 * Locking Rules:
	 * - Short-lived lock; never held while invoking cancel_cb or acquiring manager mutex_.
	 * - Lock ordering: if both are ever needed, acquire background_task_manager::mutex_ first,
	 *   then entry_mutex.
	 */
	mutable std::mutex entry_mutex;
	std::function<void()> cancel_cb;
	static constexpr size_t kMaxLogRingLines = 200;
	std::deque<std::string> log_ring;
	uint64_t total_log_lines{0};
};

background_task_handle::background_task_handle(std::shared_ptr<background_task_entry> entry)
	: entry_(std::move(entry))
{
}

background_task_handle::background_task_handle(progress_callback_fn progress_cb, size_t allocated_workers)
	: progress_cb_(std::move(progress_cb))
	, cli_allocated_workers_(std::max<size_t>(1, allocated_workers))
{
}

void background_task_handle::set_progress(int64_t current, int64_t total, std::string_view stage)
{
	if (!entry_) {
		if (progress_cb_) {
			progress_cb_(current, total, stage);
		}
		return;
	}
	std::lock_guard<std::mutex> lock(entry_->entry_mutex);
	entry_->progress_current = current;
	entry_->progress_total = total;
	if (!stage.empty()) {
		entry_->progress_label = std::string(stage);
	}
}

void background_task_handle::set_stage(std::string_view stage)
{
	if (!entry_) {
		if (progress_cb_) {
			progress_cb_(0, 0, stage);
		}
		return;
	}
	std::lock_guard<std::mutex> lock(entry_->entry_mutex);
	entry_->progress_label = std::string(stage);
}

void background_task_handle::append_log_line(std::string_view line)
{
	if (!entry_) {
		return;
	}
	while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
		line.remove_suffix(1);
	}
	if (line.empty()) {
		return;
	}
	constexpr size_t kMaxLineLen = 512;
	std::string stored = (line.size() > kMaxLineLen)
	                         ? (std::string(line.substr(0, kMaxLineLen - 3)) + "...")
	                         : std::string(line);
	std::lock_guard<std::mutex> lock(entry_->entry_mutex);
	entry_->log_ring.push_back(std::move(stored));
	if (entry_->log_ring.size() > background_task_entry::kMaxLogRingLines) {
		entry_->log_ring.pop_front();
	}
	++entry_->total_log_lines;
}

void background_task_handle::set_cancel_callback(std::function<void()> cb)
{
	if (!entry_) {
		return;
	}
	bool already_cancelled = false;
	{
		std::lock_guard<std::mutex> lock(entry_->entry_mutex);
		entry_->cancel_cb = std::move(cb);
		already_cancelled = entry_->cancel_requested.load(std::memory_order_acquire);
	}
	if (already_cancelled) {
		std::function<void()> to_call;
		{
			std::lock_guard<std::mutex> lock(entry_->entry_mutex);
			to_call = entry_->cancel_cb;
		}
		if (to_call) {
			to_call();
		}
	}
}

bool background_task_handle::is_cancelled() const noexcept
{
	return entry_ && entry_->cancel_requested.load(std::memory_order_acquire);
}

std::string_view background_task_handle::task_id() const noexcept
{
	return entry_ ? std::string_view(entry_->task_id) : std::string_view{};
}

size_t background_task_handle::allocated_workers() const noexcept
{
	return entry_ ? std::max<size_t>(1, entry_->allocated_workers) : cli_allocated_workers_;
}

background_task_manager &background_task_manager::get_instance()
{
	static background_task_manager instance;
	return instance;
}

background_task_manager::~background_task_manager()
{
	shutdown();
}

size_t background_task_manager::detect_soft_concurrency_limit()
{
	return fs_utils::get_max_parallel_jobs(2, 4);
}

size_t background_task_manager::worker_slot_budget() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return (test_soft_limit_ > 0) ? test_soft_limit_ : detect_soft_concurrency_limit();
}

background_task_manager::scoped_worker_slot::scoped_worker_slot(background_task_manager &mgr,
                                                                const background_task_handle &handle)
	: mgr_(&mgr)
{
	const size_t budget = std::max<size_t>(1, mgr.worker_slot_budget());
	std::unique_lock<std::mutex> ul(mgr.worker_slots_mutex_);
	while (!handle.is_cancelled()) {
		bool shutting_down = false;
		{
			std::lock_guard<std::mutex> mlock(mgr.mutex_);
			shutting_down = mgr.shutdown_requested_;
		}
		if (shutting_down) {
			return;
		}
		if (mgr.active_worker_slots_ < budget) {
			++mgr.active_worker_slots_;
			acquired_ = true;
			return;
		}
		mgr.worker_slots_cv_.wait_for(ul, std::chrono::milliseconds(50));
	}
}

background_task_manager::scoped_worker_slot::~scoped_worker_slot()
{
	if (mgr_ && acquired_) {
		{
			std::lock_guard<std::mutex> lock(mgr_->worker_slots_mutex_);
			if (mgr_->active_worker_slots_ > 0) {
				--mgr_->active_worker_slots_;
			}
		}
		mgr_->worker_slots_cv_.notify_one();
	}
}

background_task_manager::scoped_worker_slot::scoped_worker_slot(scoped_worker_slot &&other) noexcept
	: mgr_(other.mgr_), acquired_(other.acquired_)
{
	other.mgr_ = nullptr;
	other.acquired_ = false;
}

background_task_manager::scoped_worker_slot &
background_task_manager::scoped_worker_slot::operator=(scoped_worker_slot &&other) noexcept
{
	if (this != &other) {
		if (mgr_ && acquired_) {
			{
				std::lock_guard<std::mutex> lock(mgr_->worker_slots_mutex_);
				if (mgr_->active_worker_slots_ > 0) {
					--mgr_->active_worker_slots_;
				}
			}
			mgr_->worker_slots_cv_.notify_one();
		}
		mgr_ = other.mgr_;
		acquired_ = other.acquired_;
		other.mgr_ = nullptr;
		other.acquired_ = false;
	}
	return *this;
}

background_task_manager::scoped_worker_slot
background_task_manager::acquire_worker_slot(const background_task_handle &handle)
{
	return scoped_worker_slot(*this, handle);
}

size_t background_task_manager::compute_allocated_slots_locked(task_concurrency_hint hint, size_t total_budget) const noexcept
{
	if (hint.mode == task_parallelism::sequential || hint.mode == task_parallelism::dynamic) {
		return 1;
	}
	const size_t free_slots = (running_count_ < total_budget) ? (total_budget - running_count_) : 1;
	const size_t want = (hint.max_needed > 0) ? std::min(hint.max_needed, total_budget) : total_budget;
	return std::max<size_t>(1, std::min(want, free_slots));
}

std::string_view background_task_manager::status_to_string(background_task_status st) noexcept
{
	switch (st) {
	case background_task_status::queued:
		return "queued";
	case background_task_status::running:
		return "running";
	case background_task_status::completed:
		return "completed";
	case background_task_status::failed:
		return "failed";
	case background_task_status::cancelled:
		return "cancelled";
	}
	return "unknown";
}

std::string background_task_manager::format_progress(int64_t current, int64_t total, std::string_view label)
{
	std::string prog;
	if (total > 0) {
		int64_t clamped = std::clamp<int64_t>(current, 0, total);
		int pct = static_cast<int>((clamped * 100) / total);
		prog = std::format("{}/{} ({}%)", clamped, total, pct);
	}
	if (!label.empty()) {
		if (!prog.empty()) {
			return std::format("{} — {}", prog, label);
		}
		return std::string(label);
	}
	return prog.empty() ? "-" : prog;
}

background_task_info background_task_manager::snapshot_locked(const background_task_entry &entry,
                                                              std::chrono::steady_clock::time_point now)
{
	background_task_info info;
	info.task_id = entry.task_id;
	info.tool_name = entry.tool_name;
	info.target_summary = entry.target_summary;
	info.status = entry.status;
	info.result_summary = entry.result_summary;
	info.result_vfs_uri = entry.result_vfs_uri;
	info.result_disk_path = entry.result_disk_path;
	info.start_delay_sec = entry.start_delay_sec;

	{
		std::lock_guard<std::mutex> elock(entry.entry_mutex);
		info.progress_current = entry.progress_current;
		info.progress_total = entry.progress_total;
		info.progress_label = entry.progress_label;
	}

	auto end_tp = (entry.status == background_task_status::queued || entry.status == background_task_status::running)
		? now
		: entry.finished_at;
	auto start_tp = (entry.started_at.time_since_epoch().count() > 0) ? entry.started_at : entry.created_at;
	info.elapsed_sec = std::max(0.0, std::chrono::duration<double>(end_tp - start_tp).count());
	return info;
}

void background_task_manager::wake_earliest_queued_locked()
{
	// Wake ONLY the single earliest-queued task per freed slot to avoid a thundering herd.
	while (!queued_task_ids_.empty()) {
		std::string next_id = queued_task_ids_.front();
		queued_task_ids_.pop_front();
		auto it = tasks_.find(next_id);
		if (it != tasks_.end() && it->second &&
		    it->second->status == background_task_status::queued &&
		    !it->second->cancel_requested.load(std::memory_order_acquire)) {
			it->second->early_start = true;
			return;
		}
	}
}

void background_task_manager::prune_completed_locked()
{
	constexpr size_t kMaxCompletedHistory = 50;
	size_t completed_cnt = 0;
	for (const auto &tid : task_order_) {
		auto it = tasks_.find(tid);
		if (it != tasks_.end() && it->second &&
		    it->second->status != background_task_status::queued &&
		    it->second->status != background_task_status::running) {
			++completed_cnt;
		}
	}
	if (completed_cnt <= kMaxCompletedHistory) {
		return;
	}
	size_t to_remove = completed_cnt - kMaxCompletedHistory;
	for (auto it = task_order_.begin(); it != task_order_.end() && to_remove > 0;) {
		auto tit = tasks_.find(*it);
		if (tit == tasks_.end() || !tit->second) {
			it = task_order_.erase(it);
			continue;
		}
		if (tit->second->status != background_task_status::queued &&
		    tit->second->status != background_task_status::running) {
			tasks_.erase(tit);
			it = task_order_.erase(it);
			--to_remove;
		} else {
			++it;
		}
	}
}

void background_task_manager::reap_finished_threads_locked()
{
	// Keep worker_threads_ bounded; completed threads are joined in shutdown() or clear_for_test().
	// Note: std::thread does not expose a non-blocking is_finished check, so active/completed threads
	// are joined during shutdown() / clear_for_test() to satisfy thread-lifecycle.md without detaching.
}

task_run_result background_task_manager::run_with_wait(std::string_view prefix,
                                                       std::string_view tool_name,
                                                       std::string_view target_summary,
                                                       int wait_sec,
                                                       bool wait_is_default,
                                                       tool_context &ctx,
                                                       work_fn work,
                                                       task_concurrency_hint concurrency)
{
	// Synchronous inline fast-path (e.g. standalone CLI mode)
	if (wait_sec < 0) {
		task_run_result res;
		const size_t total_budget = (test_soft_limit_ > 0) ? test_soft_limit_ : detect_soft_concurrency_limit();
		size_t cli_workers = 1;
		if (concurrency.mode == task_parallelism::parallel) {
			cli_workers = (concurrency.max_needed > 0)
			                  ? std::max<size_t>(1, std::min(concurrency.max_needed, total_budget))
			                  : std::max<size_t>(1, total_budget);
		}
		background_task_handle cli_handle(ctx.progress_callback, cli_workers);
		std::string summary;
		res.succeeded = work(cli_handle, res.output, summary);
		res.completed = true;
		return res;
	}

	auto entry = std::make_shared<background_task_entry>();
	entry->tool_name = std::string(tool_name);
	entry->target_summary = std::string(target_summary);
	entry->created_at = std::chrono::steady_clock::now();

	int start_delay_ms = 0;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		uint64_t id_num = next_id_++;
		entry->task_id = std::format("{}-{}", prefix.empty() ? "task" : prefix, id_num);
		entry->result_vfs_uri = std::format("system://tasks/{}.md", entry->task_id);

		std::string tmp_dir = fs_utils::get_project_tmp_dir();
		if (!tmp_dir.empty()) {
			entry->result_disk_path = (fs::path(tmp_dir) / "tasks" / std::format("{}.md", entry->task_id)).string();
		}

		size_t total_budget = (test_soft_limit_ > 0) ? test_soft_limit_ : detect_soft_concurrency_limit();
		if (running_count_ >= total_budget) {
			size_t overflow = (running_count_ - total_budget) + 1;
			start_delay_ms = std::min<int>(30000, static_cast<int>(overflow) * pacing_step_ms_);
			entry->start_delay_sec = (start_delay_ms + 999) / 1000;
			entry->status = background_task_status::queued;
			queued_task_ids_.push_back(entry->task_id);
		} else {
			entry->status = background_task_status::running;
			entry->started_at = entry->created_at;
			entry->allocated_workers = compute_allocated_slots_locked(concurrency, total_budget);
			running_count_ += entry->allocated_workers;
		}

		tasks_[entry->task_id] = entry;
		task_order_.push_back(entry->task_id);
		prune_completed_locked();
	}

	std::function<void(const std::string &, const std::string &, bool)> notify_cb;
	if (ctx.supports_reactive_notify()) {
		notify_cb = ctx.reactive_notify_callback;
	}

	// Launch tracked worker thread
	{
		std::lock_guard<std::mutex> lock(mutex_);
		worker_threads_.emplace_back([this, entry, start_delay_ms, notify_cb = std::move(notify_cb), concurrency, work = std::move(work)]() mutable {
			fs_utils::set_current_thread_name(std::format("bg_{}", entry->task_id));

			// 1. Optional gradual pacing delay (cancelled early if another task frees a slot)
			if (start_delay_ms > 0) {
				std::unique_lock<std::mutex> ul(mutex_);
				cv_.wait_for(ul, std::chrono::milliseconds(start_delay_ms), [&]() {
					return entry->early_start ||
					       entry->cancel_requested.load(std::memory_order_acquire) ||
					       shutdown_requested_;
				});

				// Remove self from queued_task_ids_ if still present
				auto qit = std::find(queued_task_ids_.begin(), queued_task_ids_.end(), entry->task_id);
				if (qit != queued_task_ids_.end()) {
					queued_task_ids_.erase(qit);
				}

				if (entry->cancel_requested.load(std::memory_order_acquire) || shutdown_requested_) {
					entry->status = background_task_status::cancelled;
					entry->finished_at = std::chrono::steady_clock::now();
					cv_.notify_all();
					return;
				}

				size_t total_budget = (test_soft_limit_ > 0) ? test_soft_limit_ : detect_soft_concurrency_limit();
				entry->status = background_task_status::running;
				entry->started_at = std::chrono::steady_clock::now();
				entry->allocated_workers = compute_allocated_slots_locked(concurrency, total_budget);
				running_count_ += entry->allocated_workers;
			}

			// 2. Execute work outside mutex_
			background_task_handle handle(entry);
			std::string out_result;
			std::string out_summary;
			bool ok = false;
			try {
				ok = work(handle, out_result, out_summary);
			} catch (const std::exception &e) {
				ok = false;
				out_result = std::format("Execution Error: {}", e.what());
				out_summary = "Execution exception";
			} catch (...) {
				ok = false;
				out_result = "Execution Error: Unknown exception";
				out_summary = "Execution exception";
			}

			// Clear cancel callback now that work has finished
			{
				std::lock_guard<std::mutex> elock(entry->entry_mutex);
				entry->cancel_cb = nullptr;
			}

			bool cancelled = entry->cancel_requested.load(std::memory_order_acquire);

			// 3. Persist output to <project_tmp>/tasks/<task_id>.md (best-effort)
			if (!cancelled && !entry->result_disk_path.empty()) {
				std::error_code ec;
				fs::create_directories(fs::path(entry->result_disk_path).parent_path(), ec);
				std::ofstream ofs(entry->result_disk_path, std::ios::binary | std::ios::trunc);
				if (ofs.is_open()) {
					ofs << out_result;
				}
			}

			bool should_notify_agent = false;
			std::string notify_msg;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				running_count_ = (running_count_ > entry->allocated_workers) ? (running_count_ - entry->allocated_workers) : 0;
				entry->finished_at = std::chrono::steady_clock::now();
				if (cancelled) {
					entry->status = background_task_status::cancelled;
				} else {
					entry->status = ok ? background_task_status::completed : background_task_status::failed;
					entry->result_output = std::move(out_result);
					entry->result_summary = std::move(out_summary);
					if (entry->was_backgrounded) {
						should_notify_agent = true;
						notify_msg = std::format(
							"Background task `{}` ({}{}) {} — read full output at `{}` or inspect via `manage_task(task_id=\"{}\")`.",
							entry->task_id,
							entry->tool_name,
							entry->target_summary.empty() ? "" : std::format(" {}", entry->target_summary),
							ok ? "completed" : "failed",
							entry->result_vfs_uri,
							entry->task_id
						);
					}
				}
				// Wake up to `freed_slots` queued tasks so freeing a multi-slot task immediately
				// ramps up waiting siblings (a 1-slot task still wakes exactly 1 queued task).
				const size_t wake_count = std::max<size_t>(1, entry->allocated_workers);
				for (size_t wk = 0; wk < wake_count; ++wk) {
					wake_earliest_queued_locked();
				}
				cv_.notify_all();
			}

			// 4. Reactive wakeup for native ai_agent sessions (never called while holding mutex_)
			if (should_notify_agent && notify_cb) {
				notify_cb("system", notify_msg, true);
			}
		});
	}

	// Grow effective wait window by start_delay_ms when using the default wait_sec (capped at 120s)
	int effective_wait_ms = wait_sec * 1000;
	if (wait_is_default && wait_sec > 0 && start_delay_ms > 0) {
		effective_wait_ms = std::min(120000, effective_wait_ms + start_delay_ms);
	}

	task_run_result res;
	res.task_id = entry->task_id;

	std::unique_lock<std::mutex> ul(mutex_);
	if (effective_wait_ms > 0) {
		cv_.wait_for(ul, std::chrono::milliseconds(effective_wait_ms), [&]() {
			return entry->status != background_task_status::queued &&
			       entry->status != background_task_status::running;
		});
	}

	if (entry->status != background_task_status::queued &&
	    entry->status != background_task_status::running) {
		entry->result_delivered = true;
		res.completed = true;
		res.succeeded = (entry->status == background_task_status::completed);
		res.output = entry->result_output;
		return res;
	}

	entry->was_backgrounded = true;
	auto info = snapshot_locked(*entry, std::chrono::steady_clock::now());
	ul.unlock();

	std::string prog_str = format_progress(info.progress_current, info.progress_total, info.progress_label);
	std::ostringstream ss;
	ss << std::format("Task `{}` (`{}`{}) is {} in the background.\n",
	                  info.task_id,
	                  info.tool_name,
	                  info.target_summary.empty() ? "" : std::format(" — {}", info.target_summary),
	                  status_to_string(info.status));
	if (prog_str != "-") {
		ss << std::format("- **Progress**: {}\n", prog_str);
	}
	ss << std::format("- **Output URI**: `{}`\n", info.result_vfs_uri);
	ss << std::format("- **Check / Wait**: `manage_task(task_id=\"{}\")` or `manage_task()` to list all active tasks.\n",
	                  info.task_id);
	if (ctx.supports_reactive_notify()) {
		ss << "- **Auto-Notify**: You will be notified automatically when this task completes.\n";
	}
	res.completed = false;
	res.succeeded = true;
	res.status_text = ss.str();
	return res;
}

std::optional<background_task_info> background_task_manager::wait_for_task(std::string_view task_id,
                                                                           int wait_sec,
                                                                           std::string *out_result)
{
	std::unique_lock<std::mutex> ul(mutex_);
	auto it = tasks_.find(std::string(task_id));
	if (it == tasks_.end() || !it->second) {
		return std::nullopt;
	}
	auto entry = it->second;
	if (wait_sec > 0 &&
	    (entry->status == background_task_status::queued || entry->status == background_task_status::running)) {
		cv_.wait_for(ul, std::chrono::seconds(std::clamp(wait_sec, 0, 120)), [&]() {
			return entry->status != background_task_status::queued &&
			       entry->status != background_task_status::running;
		});
	}
	auto info = snapshot_locked(*entry, std::chrono::steady_clock::now());
	if (entry->status != background_task_status::queued &&
	    entry->status != background_task_status::running) {
		entry->result_delivered = true;
	}
	if (out_result &&
	    (entry->status == background_task_status::completed || entry->status == background_task_status::failed)) {
		*out_result = entry->result_output;
	}
	return info;
}

std::optional<background_task_info> background_task_manager::wait_for_any_task(int wait_sec,
                                                                               std::string *out_result)
{
	std::unique_lock<std::mutex> ul(mutex_);

	// 1. Drain any backgrounded task that already finished before wait_any was called
	//    so fast siblings (1-4s) return immediately instead of blocking on a 90s sibling.
	for (const auto &tid : task_order_) {
		auto it = tasks_.find(tid);
		if (it != tasks_.end() && it->second &&
		    it->second->was_backgrounded && !it->second->result_delivered &&
		    it->second->status != background_task_status::queued &&
		    it->second->status != background_task_status::running) {
			auto finished = it->second;
			finished->result_delivered = true;
			auto info = snapshot_locked(*finished, std::chrono::steady_clock::now());
			if (out_result &&
			    (finished->status == background_task_status::completed ||
			     finished->status == background_task_status::failed)) {
				*out_result = finished->result_output;
			}
			return info;
		}
	}

	std::vector<std::shared_ptr<background_task_entry>> active_entries;
	for (const auto &tid : task_order_) {
		auto it = tasks_.find(tid);
		if (it != tasks_.end() && it->second &&
		    (it->second->status == background_task_status::queued ||
		     it->second->status == background_task_status::running)) {
			active_entries.push_back(it->second);
		}
	}
	if (active_entries.empty()) {
		return std::nullopt;
	}

	auto find_finished = [&]() -> std::shared_ptr<background_task_entry> {
		for (const auto &e : active_entries) {
			if (e->status != background_task_status::queued &&
			    e->status != background_task_status::running) {
				return e;
			}
		}
		return nullptr;
	};

	std::shared_ptr<background_task_entry> finished = find_finished();
	if (!finished && wait_sec > 0) {
		cv_.wait_for(ul, std::chrono::seconds(std::clamp(wait_sec, 0, 120)), [&]() {
			finished = find_finished();
			return finished != nullptr || shutdown_requested_;
		});
	}

	if (!finished) {
		return std::nullopt;
	}
	finished->result_delivered = true;
	auto info = snapshot_locked(*finished, std::chrono::steady_clock::now());
	if (out_result &&
	    (finished->status == background_task_status::completed || finished->status == background_task_status::failed)) {
		*out_result = finished->result_output;
	}
	return info;
}

bool background_task_manager::cancel_task(std::string_view task_id, bool &out_had_callback)
{
	out_had_callback = false;
	std::shared_ptr<background_task_entry> entry;
	std::function<void()> cb;

	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = tasks_.find(std::string(task_id));
		if (it == tasks_.end() || !it->second) {
			return false;
		}
		entry = it->second;
		if (entry->status != background_task_status::queued &&
		    entry->status != background_task_status::running) {
			return true; // Already finished
		}

		bool was_running = (entry->status == background_task_status::running);
		entry->cancel_requested.store(true, std::memory_order_release);
		entry->status = background_task_status::cancelled;
		entry->finished_at = std::chrono::steady_clock::now();

		auto qit = std::find(queued_task_ids_.begin(), queued_task_ids_.end(), entry->task_id);
		if (qit != queued_task_ids_.end()) {
			queued_task_ids_.erase(qit);
		}
		if (was_running) {
			wake_earliest_queued_locked();
		}

		{
			std::lock_guard<std::mutex> elock(entry->entry_mutex);
			cb = entry->cancel_cb;
		}
		cv_.notify_all();
	}

	if (cb) {
		out_had_callback = true;
		cb();
	}
	return true;
}

void background_task_manager::register_external_task(std::string_view task_id,
                                                     std::string_view tool_name,
                                                     std::string_view target_summary,
                                                     std::function<void()> cancel_cb)
{
	if (task_id.empty()) {
		return;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	auto now = std::chrono::steady_clock::now();
	auto entry = std::make_shared<background_task_entry>();
	entry->task_id = std::string(task_id);
	entry->tool_name = std::string(tool_name);
	entry->target_summary = std::string(target_summary);
	entry->result_vfs_uri = std::format("system://tasks/{}.md", entry->task_id);
	entry->status = background_task_status::running;
	entry->created_at = now;
	entry->started_at = now;
	{
		std::lock_guard<std::mutex> elock(entry->entry_mutex);
		entry->cancel_cb = std::move(cancel_cb);
		entry->progress_label = "Running";
	}

	bool is_new = (tasks_.find(entry->task_id) == tasks_.end());
	tasks_[entry->task_id] = entry;
	if (is_new) {
		task_order_.push_back(entry->task_id);
	}
	prune_completed_locked();
}

void background_task_manager::complete_external_task(std::string_view task_id,
                                                     background_task_status final_status,
                                                     std::string_view summary,
                                                     std::string_view output)
{
	if (task_id.empty()) {
		return;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = tasks_.find(std::string(task_id));
	if (it == tasks_.end() || !it->second) {
		return;
	}
	auto &entry = it->second;
	if (entry->status != background_task_status::queued &&
	    entry->status != background_task_status::running) {
		return;
	}
	entry->status = final_status;
	entry->finished_at = std::chrono::steady_clock::now();
	if (!summary.empty()) {
		entry->result_summary = std::string(summary);
	}
	if (!output.empty()) {
		entry->result_output = std::string(output);
	}
	cv_.notify_all();
}

std::optional<background_task_info> background_task_manager::get_task_info(std::string_view task_id) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = tasks_.find(std::string(task_id));
	if (it == tasks_.end() || !it->second) {
		return std::nullopt;
	}
	return snapshot_locked(*it->second, std::chrono::steady_clock::now());
}

std::vector<background_task_info> background_task_manager::list_tasks() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	auto now = std::chrono::steady_clock::now();
	std::vector<background_task_info> out;
	out.reserve(task_order_.size());
	for (const auto &tid : task_order_) {
		auto it = tasks_.find(tid);
		if (it != tasks_.end() && it->second) {
			out.push_back(snapshot_locked(*it->second, now));
		}
	}
	return out;
}

bool background_task_manager::task_exists(std::string_view task_id) const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return tasks_.contains(std::string(task_id));
}

std::optional<std::vector<std::string>> background_task_manager::tail_task_log(std::string_view task_id,
                                                                               size_t max_lines,
                                                                               uint64_t *out_total_lines) const
{
	std::shared_ptr<background_task_entry> entry;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = tasks_.find(std::string(task_id));
		if (it == tasks_.end()) {
			return std::nullopt;
		}
		entry = it->second;
	}
	std::lock_guard<std::mutex> elock(entry->entry_mutex);
	if (out_total_lines != nullptr) {
		*out_total_lines = entry->total_log_lines;
	}
	const size_t n = std::min(max_lines, entry->log_ring.size());
	std::vector<std::string> out;
	out.reserve(n);
	const size_t start = entry->log_ring.size() - n;
	for (size_t i = start; i < entry->log_ring.size(); ++i) {
		out.push_back(entry->log_ring[i]);
	}
	return out;
}

std::string background_task_manager::read_task_output(std::string_view task_id) const
{
	std::string disk_path;
	std::string mem_output;
	std::optional<background_task_info> info;

	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = tasks_.find(std::string(task_id));
		if (it == tasks_.end() || !it->second) {
			return std::format("(Task `{}` not found.)\n", task_id);
		}
		const auto &entry = *it->second;
		info = snapshot_locked(entry, std::chrono::steady_clock::now());
		disk_path = entry.result_disk_path;
		mem_output = entry.result_output;
	}

	if (info->status == background_task_status::queued || info->status == background_task_status::running) {
		return std::format("# Task `{}` ({})\n\n- **Status**: {}\n- **Progress**: {}\n- **Elapsed**: {:.1f}s\n",
		                   info->task_id,
		                   info->tool_name,
		                   status_to_string(info->status),
		                   format_progress(info->progress_current, info->progress_total, info->progress_label),
		                   info->elapsed_sec);
	}
	if (info->status == background_task_status::cancelled) {
		return std::format("# Task `{}` ({})\n\n- **Status**: cancelled (after {:.1f}s)\n",
		                   info->task_id, info->tool_name, info->elapsed_sec);
	}
	if (!mem_output.empty()) {
		return mem_output;
	}
	if (!disk_path.empty()) {
		std::ifstream ifs(disk_path, std::ios::binary);
		if (ifs.is_open()) {
			std::ostringstream ss;
			ss << ifs.rdbuf();
			return ss.str();
		}
	}
	return std::format("(Task `{}` completed with no output.)\n", task_id);
}

std::string background_task_manager::format_tasks_table(bool include_completed, size_t max_completed) const
{
	auto items = list_tasks();
	std::vector<background_task_info> active_items;
	std::vector<background_task_info> completed_items;
	for (const auto &it : items) {
		bool is_active = (it.status == background_task_status::queued || it.status == background_task_status::running);
		if (is_active) {
			active_items.push_back(it);
		} else if (include_completed) {
			completed_items.push_back(it);
		}
	}

	size_t omitted_completed = 0;
	if (include_completed && max_completed > 0 && completed_items.size() > max_completed) {
		omitted_completed = completed_items.size() - max_completed;
		completed_items.erase(completed_items.begin(),
		                      completed_items.begin() + static_cast<std::ptrdiff_t>(omitted_completed));
	}

	if (active_items.empty() && completed_items.empty()) {
		return "";
	}
	std::ostringstream ss;
	ss << "| Task ID | Tool | Target | Status | Progress | Elapsed | Output URI |\n";
	ss << "|---------|------|--------|--------|----------|---------|------------|\n";
	auto emit_row = [&](const background_task_info &it) {
		std::string prog = format_progress(it.progress_current, it.progress_total, it.progress_label);
		if (it.status == background_task_status::queued && prog == "-") {
			prog = std::format("queued (delay {}s)", it.start_delay_sec);
		}
		ss << std::format("| `{}` | `{}` | {} | **{}** | {} | {:.1f}s | `{}` |\n",
		                  it.task_id,
		                  it.tool_name,
		                  it.target_summary.empty() ? "-" : it.target_summary,
		                  status_to_string(it.status),
		                  prog,
		                  it.elapsed_sec,
		                  it.result_vfs_uri);
	};
	for (const auto &it : active_items) {
		emit_row(it);
	}
	for (const auto &it : completed_items) {
		emit_row(it);
	}
	if (omitted_completed > 0) {
		ss << std::format("\n*... and {} earlier completed task(s) omitted (read individual outputs via their `system://tasks/<id>.md` URIs).*\n",
		                  omitted_completed);
	}
	return ss.str();
}

std::string background_task_manager::format_index_markdown(size_t max_completed) const
{
	std::string tbl = format_tasks_table(/*include_completed=*/true, max_completed);
	if (tbl.empty()) {
		return "# Background Tasks\n\n*No background tasks recorded in this session.*\n";
	}
	return std::format("# Background Tasks\n\n{}\n", tbl);
}

void background_task_manager::shutdown()
{
	std::vector<std::function<void()>> cbs;
	std::vector<std::thread> to_join;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		shutdown_requested_ = true;
		for (auto &[id, entry] : tasks_) {
			if (entry && (entry->status == background_task_status::queued ||
			              entry->status == background_task_status::running)) {
				entry->cancel_requested.store(true, std::memory_order_release);
				std::lock_guard<std::mutex> elock(entry->entry_mutex);
				if (entry->cancel_cb) {
					cbs.push_back(entry->cancel_cb);
				}
			}
		}
		to_join.swap(worker_threads_);
		cv_.notify_all();
		worker_slots_cv_.notify_all();
	}
	for (auto &cb : cbs) {
		cb();
	}
	for (auto &t : to_join) {
		if (t.joinable()) {
			t.join();
		}
	}
}

void background_task_manager::set_soft_concurrency_limit_for_test(size_t limit)
{
	std::lock_guard<std::mutex> lock(mutex_);
	test_soft_limit_ = limit;
	worker_slots_cv_.notify_all();
}

void background_task_manager::set_pacing_step_ms_for_test(int step_ms)
{
	std::lock_guard<std::mutex> lock(mutex_);
	pacing_step_ms_ = std::max(1, step_ms);
}

void background_task_manager::clear_for_test()
{
	shutdown();
	{
		std::lock_guard<std::mutex> wlock(worker_slots_mutex_);
		active_worker_slots_ = 0;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	tasks_.clear();
	task_order_.clear();
	queued_task_ids_.clear();
	running_count_ = 0;
	next_id_ = 1;
	shutdown_requested_ = false;
	test_soft_limit_ = 0;
	pacing_step_ms_ = 2000;
}

} // namespace agentlib
