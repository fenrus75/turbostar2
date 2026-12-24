// Tested source file: src/agentlib/background_task_manager.cpp, src/tools/manage_task/manage_task_entry.cpp
#include "agentlib/background_task_manager.h"
#include "agentlib/tool_context.h"
#include "fs_utils.h"
#include "test_watchdog.h"
#include "tools/manage_task/manage_task.h"
#include "vfs/system_vfs_provider.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

using namespace std::chrono_literals;

static void test_fast_path_sync_and_cli()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();

	agentlib::tool_context ctx;
	// Default wait_sec: MCP (active_agent == nullptr) -> 90, CLI -> -1
	assert(ctx.default_wait_sec() == 90);
	ctx.is_cli_mode = true;
	assert(ctx.default_wait_sec() == -1);

	// 1. CLI inline synchronous path (wait_sec < 0)
	auto cli_res = mgr.run_with_wait("sim", "verilog_simulate", "tb_fast.sv", -1, true, ctx,
		[](agentlib::background_task_handle &h, std::string &out, std::string &summary) {
			assert(h.task_id().empty());
			out = "CLI PASS";
			summary = "ok";
			return true;
		});
	assert(cli_res.completed && cli_res.succeeded && cli_res.output == "CLI PASS");

	// 2. Fast-path sync return (finishes within wait_sec)
	ctx.is_cli_mode = false;
	auto fast_res = mgr.run_with_wait("sim", "verilog_simulate", "tb_quick.sv", 5, false, ctx,
		[](agentlib::background_task_handle &h, std::string &out, std::string &summary) {
			h.set_progress(1, 1, "Done");
			out = "FAST PASS";
			summary = "1 passed";
			return true;
		});
	assert(fast_res.completed && fast_res.succeeded);
	assert(fast_res.task_id == "sim-1");
	assert(fast_res.output == "FAST PASS");
}

static void test_async_progress_vfs_and_manage_task()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();

	agentlib::tool_context ctx;
	std::mutex gate_mu;
	std::condition_variable gate_cv;
	bool release = false;

	// Launch with wait_sec = 0 (immediate async)
	auto async_res = mgr.run_with_wait("build", "fs_compile_project", "ninja -C build", 0, false, ctx,
		[&](agentlib::background_task_handle &h, std::string &out, std::string &summary) {
			h.set_progress(800, 1200, "Compiling foo.cpp");
			{
				std::unique_lock<std::mutex> ul(gate_mu);
				gate_cv.wait_for(ul, 5s, [&]() { return release || h.is_cancelled(); });
			}
			h.set_progress(1200, 1200, "Linked");
			out = "BUILD SUCCEEDED (1200 targets)\n";
			summary = "1200 targets built";
			return true;
		});
	assert(!async_res.completed);
	assert(async_res.task_id == "build-1");
	assert(async_res.status_text.find("system://tasks/build-1.md") != std::string::npos);

	// Give worker a moment to set progress
	std::this_thread::sleep_for(30ms);

	// manage_task() with no args -> instant list showing build-1 and 800/1200 (66%)
	tools::manage_task_validator mt_val;
	std::string err;
	assert(mt_val.validate_args(nlohmann::json::object(), ctx, err));
	std::string list_out = mt_val.create_tool(nlohmann::json::object())->execute(ctx);
	assert(list_out.find("build-1") != std::string::npos);
	assert(list_out.find("800/1200 (66%)") != std::string::npos);
	assert(list_out.find("Compiling foo.cpp") != std::string::npos);

	// VFS system://tasks/index.md and system://tasks/build-1.md work while running
	turbostar::system_vfs_provider vfs;
	assert(vfs.exists("system://tasks/index.md"));
	assert(vfs.exists("system://tasks/build-1.md"));
	auto running_doc = vfs.read_file("system://tasks/build-1.md");
	assert(running_doc && *running_doc);
	assert((*running_doc)->view().find("800/1200 (66%)") != std::string_view::npos);

	// Release worker and wait via manage_task(task_id="build-1", wait_sec=5)
	{
		std::lock_guard<std::mutex> lk(gate_mu);
		release = true;
	}
	gate_cv.notify_all();

	nlohmann::json wait_args = {{"task_id", "build-1"}, {"wait_sec", 5}};
	assert(mt_val.validate_args(wait_args, ctx, err));
	std::string wait_out = mt_val.create_tool(wait_args)->execute(ctx);
	assert(wait_out.find("**completed**") != std::string::npos);
	assert(wait_out.find("BUILD SUCCEEDED (1200 targets)") != std::string::npos);

	// VFS now serves final output
	auto done_doc = vfs.read_file("system://tasks/build-1.md");
	assert(done_doc && *done_doc);
	assert((*done_doc)->view().find("BUILD SUCCEEDED (1200 targets)") != std::string_view::npos);
}

static void test_gradual_pacing_single_fifo_early_start()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(1);
	mgr.set_pacing_step_ms_for_test(3000); // 3s delay if not woken early

	agentlib::tool_context ctx;
	std::mutex gate_mu;
	std::condition_variable gate_cv;
	bool release_first = false;
	std::atomic<bool> second_started{false};
	std::atomic<bool> third_started{false};

	// Task 1 occupies the single soft_limit slot
	auto t1 = mgr.run_with_wait("t", "test_tool", "t1", 0, false, ctx,
		[&](agentlib::background_task_handle &h, std::string &out, std::string &) {
			std::unique_lock<std::mutex> ul(gate_mu);
			gate_cv.wait_for(ul, 5s, [&]() { return release_first || h.is_cancelled(); });
			out = "t1 done";
			return true;
		});
	assert(!t1.completed);

	// Tasks 2 and 3 both overflow soft_limit=1 -> queued
	auto t2 = mgr.run_with_wait("t", "test_tool", "t2", 0, false, ctx,
		[&](agentlib::background_task_handle &, std::string &out, std::string &) {
			second_started.store(true, std::memory_order_release);
			out = "t2 done";
			return true;
		});
	auto t3 = mgr.run_with_wait("t", "test_tool", "t3", 0, false, ctx,
		[&](agentlib::background_task_handle &h, std::string &out, std::string &) {
			third_started.store(true, std::memory_order_release);
			while (!h.is_cancelled()) {
				std::this_thread::sleep_for(10ms);
			}
			out = "t3 done";
			return true;
		});
	assert(mgr.get_task_info(t2.task_id)->status == agentlib::background_task_status::queued);
	assert(mgr.get_task_info(t3.task_id)->status == agentlib::background_task_status::queued);

	// Release task 1 -> should wake ONLY t2 immediately (not t3!)
	auto t_rel = std::chrono::steady_clock::now();
	{
		std::lock_guard<std::mutex> lk(gate_mu);
		release_first = true;
	}
	gate_cv.notify_all();

	auto t2_done = mgr.wait_for_task(t2.task_id, 2);
	auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_rel).count();
	assert(t2_done.has_value() && t2_done->status == agentlib::background_task_status::completed);
	assert(second_started.load(std::memory_order_acquire));
	// Woken early well before the 3000ms pacing delay!
	assert(elapsed_ms < 1500);

	// Cancel t3 cleanly
	bool had_cb = false;
	assert(mgr.cancel_task(t3.task_id, had_cb));
	assert(mgr.get_task_info(t3.task_id)->status == agentlib::background_task_status::cancelled);
}

static void test_cancel_via_manage_task()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();

	agentlib::tool_context ctx;
	std::atomic<bool> cancel_cb_called{false};

	auto t = mgr.run_with_wait("formal", "verilog_formal", "div_mod", 0, false, ctx,
		[&](agentlib::background_task_handle &h, std::string &out, std::string &) {
			h.set_cancel_callback([&]() { cancel_cb_called.store(true, std::memory_order_release); });
			for (int i = 0; i < 200 && !h.is_cancelled(); ++i) {
				std::this_thread::sleep_for(10ms);
			}
			out = "done";
			return true;
		});
	assert(!t.completed);
	std::this_thread::sleep_for(30ms);

	tools::manage_task_validator mt_val;
	std::string err;
	// Verify 'kill' aliases 'cancel' and 'wait_for_time' global alias works
	nlohmann::json cancel_args = {{"action", "kill"}, {"task_id", t.task_id}};
	assert(mt_val.validate_args(cancel_args, ctx, err));
	std::string cancel_out = mt_val.create_tool(cancel_args)->execute(ctx);
	assert(cancel_out.find("cancelled") != std::string::npos);
	assert(cancel_cb_called.load(std::memory_order_acquire));

	// Global alias wait_for_time -> wait_sec
	nlohmann::json alias_args = {{"task_id", t.task_id}, {"wait_for_time", 0}};
	assert(mt_val.validate_args(alias_args, ctx, err));

	mgr.clear_for_test();
}

static void test_cli_inline_progress_callback()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	agentlib::tool_context ctx;
	ctx.is_cli_mode = true;
	assert(ctx.default_wait_sec() == -1);
	assert(!ctx.supports_reactive_notify());

	std::vector<std::string> updates;
	ctx.progress_callback = [&](int64_t cur, int64_t tot, std::string_view stage) {
		updates.push_back(agentlib::background_task_manager::format_progress(cur, tot, stage));
	};

	auto res = mgr.run_with_wait(
	    "formal", "verilog_formal", "all", -1, true, ctx,
	    [](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    h.set_stage("Discovering");
		    h.set_progress(1, 3, "mod_a");
		    h.set_progress(3, 3, "mod_c");
		    out = "done";
		    sum = "ok";
		    return true;
	    });
	assert(res.completed && res.succeeded && res.output == "done");
	assert(updates.size() == 3);
	assert(updates[0] == "Discovering");
	assert(updates[1].find("1/3") != std::string::npos && updates[1].find("mod_a") != std::string::npos);
	assert(updates[2].find("3/3") != std::string::npos && updates[2].find("mod_c") != std::string::npos);
}

static void test_weighted_parallel_slot_budget()
{
	assert(fs_utils::get_cpu_core_count() >= 1);
	assert(fs_utils::get_max_parallel_jobs() >= 1);
	assert(fs_utils::get_max_parallel_jobs() <= fs_utils::get_cpu_core_count());
	assert(fs_utils::get_max_parallel_jobs(0) == fs_utils::get_cpu_core_count());

	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(4);
	mgr.set_pacing_step_ms_for_test(3000);

	agentlib::tool_context ctx;
	std::atomic<bool> gate{false};
	std::atomic<size_t> t1_workers{0};
	std::atomic<size_t> t2_workers{0};

	// Launch parallel task needing at most 3 of 4 slots -> should get 3 slots
	auto r1 = mgr.run_with_wait(
	    "sim", "verilog_simulate", "3 tbs", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    t1_workers.store(h.allocated_workers(), std::memory_order_release);
		    while (!gate.load(std::memory_order_acquire) && !h.is_cancelled()) {
			    std::this_thread::sleep_for(10ms);
		    }
		    out = "r1";
		    sum = "ok";
		    return true;
	    },
	    agentlib::task_concurrency_hint::parallel(3));
	assert(!r1.completed);

	// Wait briefly for r1 to record allocated_workers
	for (int i = 0; i < 50 && t1_workers.load(std::memory_order_acquire) == 0; ++i) {
		std::this_thread::sleep_for(5ms);
	}
	assert(t1_workers.load(std::memory_order_acquire) == 3);

	// Launch unbounded parallel task while 1 of 4 slots remains -> should immediately claim the 1 remaining slot
	auto r2 = mgr.run_with_wait(
	    "build", "fs_compile_project", "build", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    t2_workers.store(h.allocated_workers(), std::memory_order_release);
		    while (!gate.load(std::memory_order_acquire) && !h.is_cancelled()) {
			    std::this_thread::sleep_for(10ms);
		    }
		    out = "r2";
		    sum = "ok";
		    return true;
	    },
	    agentlib::task_concurrency_hint::parallel());
	assert(!r2.completed);
	for (int i = 0; i < 50 && t2_workers.load(std::memory_order_acquire) == 0; ++i) {
		std::this_thread::sleep_for(5ms);
	}
	assert(t2_workers.load(std::memory_order_acquire) == 1);

	// Now 4/4 slots are occupied; a 3rd task must enter queued state
	auto r3 = mgr.run_with_wait(
	    "formal", "verilog_formal", "mod", 0, false, ctx,
	    [](agentlib::background_task_handle &, std::string &out, std::string &sum) {
		    out = "r3";
		    sum = "ok";
		    return true;
	    },
	    agentlib::task_concurrency_hint::sequential());
	auto info3 = mgr.get_task_info(r3.task_id);
	assert(info3.has_value() && info3->status == agentlib::background_task_status::queued);

	gate.store(true, std::memory_order_release);
	assert(mgr.wait_for_task(r3.task_id, 5).has_value());
	mgr.clear_for_test();
}

static void test_wait_any_via_manage_task()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(4);

	agentlib::tool_context ctx;
	std::atomic<bool> slow_release{false};

	auto slow = mgr.run_with_wait(
	    "sim", "verilog_simulate", "slow_tb", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    while (!slow_release.load(std::memory_order_acquire) && !h.is_cancelled()) {
			    std::this_thread::sleep_for(10ms);
		    }
		    out = "slow_done";
		    sum = "ok";
		    return true;
	    });
	auto fast = mgr.run_with_wait(
	    "vlint", "verilog_compile", "fast_mod", 0, false, ctx,
	    [](agentlib::background_task_handle &, std::string &out, std::string &sum) {
		    std::this_thread::sleep_for(50ms);
		    out = "fast_done";
		    sum = "ok";
		    return true;
	    });

	tools::manage_task_validator mt_val;
	std::string err;
	nlohmann::json wa_args = {{"action", "wait_any"}, {"wait_sec", 5}};
	assert(mt_val.validate_args(wa_args, ctx, err));
	std::string wa_out = mt_val.create_tool(wa_args)->execute(ctx);
	assert(wa_out.find(fast.task_id) != std::string::npos);
	assert(wa_out.find("fast_done") != std::string::npos);
	assert(wa_out.find("Outstanding Tasks") != std::string::npos);
	assert(wa_out.find(slow.task_id) != std::string::npos);

	slow_release.store(true, std::memory_order_release);
	assert(mgr.wait_for_task(slow.task_id, 5).has_value());
	mgr.clear_for_test();
}

static void test_wait_any_drains_already_completed_and_caps_table()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(4);

	agentlib::tool_context ctx;
	std::atomic<bool> slow_release{false};
	std::atomic<bool> fast_done_flag{false};

	auto slow = mgr.run_with_wait(
	    "pnr", "verilog_pnr_timing", "slow_pnr", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    while (!slow_release.load(std::memory_order_acquire) && !h.is_cancelled()) {
			    std::this_thread::sleep_for(10ms);
		    }
		    out = "pnr_done";
		    sum = "ok";
		    return true;
	    });
	auto fast = mgr.run_with_wait(
	    "vlint", "verilog_compile", "fast_done_before_wait", 0, false, ctx,
	    [&](agentlib::background_task_handle &, std::string &out, std::string &sum) {
		    out = "fast_already_finished";
		    sum = "ok";
		    fast_done_flag.store(true, std::memory_order_release);
		    return true;
	    });

	// Wait until fast is guaranteed completed BEFORE calling wait_any
	for (int i = 0; i < 200 && !fast_done_flag.load(std::memory_order_acquire); ++i) {
		std::this_thread::sleep_for(5ms);
	}
	std::this_thread::sleep_for(20ms);

	// wait_any must immediately drain the already-completed fast task instead of blocking on slow
	std::string res_out;
	auto t0 = std::chrono::steady_clock::now();
	auto got = mgr.wait_for_any_task(5, &res_out);
	auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                      std::chrono::steady_clock::now() - t0)
	                      .count();
	assert(got.has_value());
	assert(got->task_id == fast.task_id);
	assert(res_out == "fast_already_finished");
	assert(elapsed_ms < 1000);

	// Second wait_any with wait_sec=0 must NOT re-deliver the already-drained fast task
	auto got2 = mgr.wait_for_any_task(0, &res_out);
	assert(!got2.has_value());

	slow_release.store(true, std::memory_order_release);
	assert(mgr.wait_for_task(slow.task_id, 5).has_value());

	// Launch 15 fast completed tasks and verify default table caps completed history at 10
	for (int i = 0; i < 15; ++i) {
		auto r = mgr.run_with_wait(
		    "sim", "verilog_simulate", std::format("tb_{}", i), 5, false, ctx,
		    [](agentlib::background_task_handle &, std::string &out, std::string &sum) {
			    out = "ok";
			    sum = "ok";
			    return true;
		    });
		assert(r.completed);
	}
	std::string idx = mgr.format_index_markdown();
	assert(idx.find("earlier completed task(s) omitted") != std::string::npos);
	assert(idx.find("tb_14") != std::string::npos);
	assert(idx.find("tb_0") == std::string::npos);

	mgr.clear_for_test();
}

static void test_dynamic_worker_slot_pool_sharing_and_expansion()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(4);

	agentlib::tool_context ctx;
	std::atomic<size_t> active_slots{0};
	std::atomic<size_t> peak_active_slots{0};
	std::atomic<size_t> t2_peak_slots{0};
	std::atomic<size_t> t2_active_slots{0};
	std::atomic<bool> t1_release{false};
	std::atomic<bool> t1_started{false};

	auto update_peak = [](std::atomic<size_t> &peak, size_t v) {
		size_t cur = peak.load(std::memory_order_relaxed);
		while (v > cur && !peak.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
		}
	};

	// Launch dynamic task 1 holding 3 worker slots initially
	auto r1 = mgr.run_with_wait(
	    "formal", "verilog_formal", "mod_a", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    std::vector<std::thread> pool;
		    for (int i = 0; i < 3; ++i) {
			    pool.emplace_back([&]() {
				    auto slot = mgr.acquire_worker_slot(h);
				    assert(slot.acquired());
				    size_t now = active_slots.fetch_add(1, std::memory_order_acq_rel) + 1;
				    update_peak(peak_active_slots, now);
				    t1_started.store(true, std::memory_order_release);
				    while (!t1_release.load(std::memory_order_acquire) && !h.is_cancelled()) {
					    std::this_thread::sleep_for(5ms);
				    }
				    active_slots.fetch_sub(1, std::memory_order_acq_rel);
			    });
		    }
		    for (auto &th : pool) {
			    th.join();
		    }
		    out = "r1_done";
		    sum = "ok";
		    return true;
	    },
	    agentlib::task_concurrency_hint::dynamic());

	for (int i = 0; i < 100 && !t1_started.load(std::memory_order_acquire); ++i) {
		std::this_thread::sleep_for(5ms);
	}

	// Launch dynamic task 2 while task 1 is running: task 2 must start immediately (not queued)
	// and expand to use all 4 slots once task 1 finishes.
	auto r2 = mgr.run_with_wait(
	    "formal", "verilog_formal", "mod_b", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    std::vector<std::thread> pool;
		    for (int i = 0; i < 4; ++i) {
			    pool.emplace_back([&]() {
				    auto slot = mgr.acquire_worker_slot(h);
				    assert(slot.acquired());
				    size_t now = active_slots.fetch_add(1, std::memory_order_acq_rel) + 1;
				    update_peak(peak_active_slots, now);
				    size_t t2_now = t2_active_slots.fetch_add(1, std::memory_order_acq_rel) + 1;
				    update_peak(t2_peak_slots, t2_now);
				    std::this_thread::sleep_for(40ms);
				    t2_active_slots.fetch_sub(1, std::memory_order_acq_rel);
				    active_slots.fetch_sub(1, std::memory_order_acq_rel);
			    });
		    }
		    for (auto &th : pool) {
			    th.join();
		    }
		    out = "r2_done";
		    sum = "ok";
		    return true;
	    },
	    agentlib::task_concurrency_hint::dynamic());

	auto info2 = mgr.get_task_info(r2.task_id);
	assert(info2.has_value() && info2->status == agentlib::background_task_status::running);

	// Release task 1 so task 2 can expand into all 4 slots
	std::this_thread::sleep_for(20ms);
	t1_release.store(true, std::memory_order_release);

	assert(mgr.wait_for_task(r1.task_id, 5).has_value());
	assert(mgr.wait_for_task(r2.task_id, 5).has_value());
	assert(peak_active_slots.load() <= 4);
	assert(t2_peak_slots.load() >= 2); // Proves task 2 was NOT permanently stuck at 1 worker

	mgr.clear_for_test();
}

static void test_live_log_ring_buffer_and_manage_task_log()
{
	auto &mgr = agentlib::background_task_manager::get_instance();
	mgr.clear_for_test();
	mgr.set_soft_concurrency_limit_for_test(2);

	agentlib::tool_context ctx;
	std::atomic<bool> logged{false};
	std::atomic<bool> release{false};

	auto res = mgr.run_with_wait(
	    "formal", "verilog_formal", "x87_core", 0, false, ctx,
	    [&](agentlib::background_task_handle &h, std::string &out, std::string &sum) {
		    h.set_stage("x87_core [bmc]: assertions step 5/20");
		    for (int i = 1; i <= 250; ++i) {
			    h.append_log_line(std::format("SBY step line {}", i));
		    }
		    logged.store(true, std::memory_order_release);
		    while (!release.load(std::memory_order_acquire) && !h.is_cancelled()) {
			    std::this_thread::sleep_for(5ms);
		    }
		    out = "PASS";
		    sum = "done";
		    return true;
	    });
	assert(!res.completed);

	while (!logged.load(std::memory_order_acquire)) {
		std::this_thread::sleep_for(5ms);
	}

	uint64_t total_lines = 0;
	auto tail10 = mgr.tail_task_log(res.task_id, 10, &total_lines);
	assert(tail10.has_value());
	assert(total_lines == 250);
	assert(tail10->size() == 10);
	assert((*tail10)[0] == "SBY step line 241");
	assert((*tail10)[9] == "SBY step line 250");

	tools::manage_task_validator val;
	std::string err;
	nlohmann::json log_args = {{"action", "tail"}, {"task_id", res.task_id}, {"tail_lines", 3}};
	assert(val.validate_args(log_args, ctx, err));
	std::string log_md = val.create_tool(log_args)->execute(ctx);
	assert(log_md.find("showing last 3 of 250 streamed line(s)") != std::string::npos);
	assert(log_md.find("SBY step line 248") != std::string::npos);
	assert(log_md.find("SBY step line 250") != std::string::npos);
	assert(log_md.find("SBY step line 247") == std::string::npos);

	release.store(true, std::memory_order_release);
	assert(mgr.wait_for_task(res.task_id, 5).has_value());
	mgr.clear_for_test();
}

int main()
{
	test_watchdog::setup_watchdog(30);

	assert(agentlib::background_task_manager::detect_soft_concurrency_limit() >= 1);
	test_fast_path_sync_and_cli();
	test_async_progress_vfs_and_manage_task();
	test_gradual_pacing_single_fifo_early_start();
	test_cancel_via_manage_task();
	test_cli_inline_progress_callback();
	test_weighted_parallel_slot_budget();
	test_wait_any_via_manage_task();
	test_wait_any_drains_already_completed_and_caps_table();
	test_dynamic_worker_slot_pool_sharing_and_expansion();
	test_live_log_ring_buffer_and_manage_task_log();

	std::cout << "PASS: test_background_task_manager\n";
	return 0;
}
