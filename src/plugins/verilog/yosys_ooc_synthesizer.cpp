#include "plugins/verilog/yosys_ooc_synthesizer.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "fs_utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <queue>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace verilog {

namespace fs = std::filesystem;

namespace {

// Strict allowlist for Yosys elaborated module names (including read_slang specializations like
// `sub_param$top.u16` and read_verilog `$paramod\sub\W=32'010`). Blocks Yosys script separators,
// shell escapes, quotes, whitespace, control chars, and '..'.
bool is_safe_yosys_module_name(std::string_view name) noexcept
{
	if (name.empty() || name.size() > 512) {
		return false;
	}
	if (name.find("..") != std::string_view::npos) {
		return false;
	}
	for (unsigned char c : name) {
		const bool ok = std::isalnum(c) ||
		                std::string_view("_$.\\='[]-").find(static_cast<char>(c)) != std::string_view::npos;
		if (!ok) {
			return false;
		}
	}
	return true;
}

// Compute a 128-bit FNV-1a-style double hash (two independent 64-bit hashes with different seeds/primes)
// formatted as 32 lowercase hex characters. Zero external dependencies, deterministic across runs.
std::string hash_128_hex(std::string_view data)
{
	uint64_t h1 = 14695981039346656037ULL;
	uint64_t h2 = 0x9e3779b97f4a7c15ULL;
	for (unsigned char c : data) {
		h1 ^= c;
		h1 *= 1099511628211ULL;
		h2 ^= static_cast<uint64_t>(c) + 0x9e3779b97f4a7c15ULL + (h2 << 6) + (h2 >> 2);
		h2 *= 0xbf58476d1ce4e5b9ULL;
	}
	return std::format("{:016x}{:016x}", h1, h2);
}

// Check if Yosys output contains a fatal ERROR line.
bool yosys_output_has_error(std::string_view out)
{
	size_t pos = 0;
	while (pos < out.size()) {
		size_t nl = out.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos) ? out.substr(pos) : out.substr(pos, nl - pos);
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
			line.remove_prefix(1);
		}
		if (line.starts_with("ERROR:") || line.starts_with("ERROR ")) {
			return true;
		}
		if (nl == std::string_view::npos) {
			break;
		}
		pos = nl + 1;
	}
	return false;
}

std::string get_yosys_version_tag(std::string_view yosys_bin)
{
	static std::mutex ver_mutex;
	static std::map<std::string, std::string> ver_cache;
	std::string key(yosys_bin);
	{
		std::lock_guard<std::mutex> lock(ver_mutex);
		if (auto it = ver_cache.find(key); it != ver_cache.end()) {
			return it->second;
		}
	}
	std::string out = fs_utils::execute_command_sync(
	    fs_utils::format_command("{} -V 2>&1", key), /*timeout_seconds=*/3);
	// Take first non-empty line
	std::string tag = "yosys";
	size_t nl = out.find('\n');
	std::string_view first = (nl == std::string::npos) ? std::string_view(out) : std::string_view(out).substr(0, nl);
	while (!first.empty() && (first.back() == '\r' || first.back() == ' ')) {
		first.remove_suffix(1);
	}
	if (!first.empty()) {
		tag = std::string(first);
	}
	{
		std::lock_guard<std::mutex> lock(ver_mutex);
		ver_cache[key] = tag;
	}
	return tag;
}

// In-process single-flight registry keyed by canonical OOC cache path so concurrent tool calls
// (e.g. verilog_area_info + verilog_pnr_timing on the same module) coalesce instead of duplicating
// Yosys work or colliding on temporary output files.
struct ooc_inflight_entry {
	std::mutex mu;
	std::condition_variable cv;
	bool done{false};
	bool ok{false};
};

struct ooc_inflight_registry {
	std::mutex mu;
	std::unordered_map<std::string, std::shared_ptr<ooc_inflight_entry>> inflight;

	static ooc_inflight_registry &instance()
	{
		static ooc_inflight_registry reg;
		return reg;
	}
};

} // namespace

std::map<std::string, std::string> yosys_ooc_synthesizer::parse_rtlil_modules(std::string_view rtlil_text)
{
	std::map<std::string, std::string> modules;
	std::string pending_attrs;
	std::string current_name;
	std::string current_block;
	bool in_module = false;

	size_t pos = 0;
	while (pos < rtlil_text.size()) {
		size_t nl = rtlil_text.find('\n', pos);
		std::string_view raw_line =
		    (nl == std::string_view::npos) ? rtlil_text.substr(pos) : rtlil_text.substr(pos, nl - pos);
		std::string_view trimmed = raw_line;
		while (!trimmed.empty() && trimmed.back() == '\r') {
			trimmed.remove_suffix(1);
		}

		if (!in_module) {
			if (trimmed.starts_with("attribute ")) {
				pending_attrs.append(trimmed);
				pending_attrs.push_back('\n');
			} else if (trimmed.starts_with("module ")) {
				std::string_view name_sv = trimmed.substr(7);
				// Yosys 0.71+ emits `module $pub@1061  # \actual_name` when twines metadata is active.
				const size_t hash_pos = name_sv.find('#');
				if (hash_pos != std::string_view::npos) {
					std::string_view comment_name = name_sv.substr(hash_pos + 1);
					while (!comment_name.empty() && (comment_name.front() == ' ' || comment_name.front() == '\t')) {
						comment_name.remove_prefix(1);
					}
					while (!comment_name.empty() && (comment_name.back() == ' ' || comment_name.back() == '\t')) {
						comment_name.remove_suffix(1);
					}
					if (!comment_name.empty()) {
						name_sv = comment_name;
					} else {
						name_sv = name_sv.substr(0, hash_pos);
					}
				}
				while (!name_sv.empty() && (name_sv.front() == ' ' || name_sv.front() == '\t')) {
					name_sv.remove_prefix(1);
				}
				while (!name_sv.empty() && (name_sv.back() == ' ' || name_sv.back() == '\t')) {
					name_sv.remove_suffix(1);
				}
				if (!name_sv.empty() && name_sv.front() == '\\') {
					name_sv.remove_prefix(1);
				}
				current_name = std::string(name_sv);
				current_block = pending_attrs;
				current_block.append(trimmed);
				current_block.push_back('\n');
				pending_attrs.clear();
				in_module = true;
			} else if (!trimmed.empty() && !trimmed.starts_with("#")) {
				// Non-attribute top-level directive (e.g. `autoidx N`) resets pending attributes
				pending_attrs.clear();
			}
		} else {
			current_block.append(trimmed);
			current_block.push_back('\n');
			if (trimmed == "end") {
				if (!current_name.empty()) {
					modules[current_name] = std::move(current_block);
				}
				current_name.clear();
				current_block.clear();
				in_module = false;
			}
		}

		if (nl == std::string_view::npos) {
			break;
		}
		pos = nl + 1;
	}
	return modules;
}

std::string yosys_ooc_synthesizer::extract_module_slice(
    const std::map<std::string, std::string> &all_modules,
    const std::map<std::string, std::vector<std::string>> &module_children,
    std::string_view root_module)
{
	std::set<std::string> visited;
	std::queue<std::string> q;
	std::string root_str(root_module);
	if (!all_modules.contains(root_str)) {
		return "";
	}
	visited.insert(root_str);
	q.push(root_str);

	while (!q.empty()) {
		std::string cur = std::move(q.front());
		q.pop();
		if (auto it = module_children.find(cur); it != module_children.end()) {
			for (const auto &child : it->second) {
				if (all_modules.contains(child) && visited.insert(child).second) {
					q.push(child);
				}
			}
		}
	}

	std::string slice;
	// std::set iterates in deterministic lexicographical order for stable content hashing
	for (const auto &m : visited) {
		slice += all_modules.at(m);
		slice.push_back('\n');
	}
	return slice;
}

std::string yosys_ooc_synthesizer::hash_cache_key(std::string_view content)
{
	return hash_128_hex(content);
}

std::string yosys_ooc_synthesizer::format_display_name(std::string_view mod_name)
{
	// Turn read_slang specialization names like "cpu_decode$fenrus86_core.u_dec" into "cpu_decode (u_dec)"
	const size_t dollar = mod_name.find('$');
	if (dollar != std::string_view::npos && dollar > 0) {
		std::string_view base = mod_name.substr(0, dollar);
		std::string_view rest = mod_name.substr(dollar + 1);
		const size_t dot = rest.rfind('.');
		std::string_view inst = (dot != std::string_view::npos) ? rest.substr(dot + 1) : rest;
		if (!inst.empty() && inst.size() <= 32) {
			return std::format("{} ({})", base, inst);
		}
		return std::string(base);
	}
	return std::string(mod_name);
}

std::string yosys_ooc_synthesizer::format_progress_message(size_t done, size_t total, size_t cache_hits,
                                                           const std::set<std::string> &active_modules)
{
	std::string cache_note = cache_hits > 0 ? std::format(", {} cached", cache_hits) : "";
	if (active_modules.size() == 1) {
		return std::format("OOC synth {}/{}{} (waiting on: {})",
		                   done, total, cache_note, *active_modules.begin());
	}
	if (active_modules.size() > 1) {
		std::string list;
		size_t shown = 0;
		for (const auto &m : active_modules) {
			if (shown >= 2) {
				break;
			}
			if (!list.empty()) {
				list += ", ";
			}
			list += m;
			++shown;
		}
		const size_t extra = active_modules.size() - shown;
		if (extra > 0) {
			list += std::format(", +{} more", extra);
		}
		return std::format("OOC synth {}/{}{} (running: {})", done, total, cache_note, list);
	}
	return std::format("OOC synth {}/{}{}", done, total, cache_note);
}

bool yosys_ooc_synthesizer::synthesize(const yosys_ooc_options &opts, yosys_ooc_result &out_result)
{
	out_result = yosys_ooc_result{};

	if (opts.top_module.empty() || opts.out_json_path.empty() || opts.source_files.empty()) {
		return false;
	}
	// Verify target is a supported FPGA family before starting elaboration
	const std::string probe_synth = fpga_project_settings::build_yosys_fpga_synth_script({
	    .target = opts.target,
	    .top_module = opts.top_module,
	    .quoted_out_json = "",
	    .safe_yosys_args = opts.safe_yosys_args,
	    .quoted_liberty_file = opts.quoted_liberty_file,
	    .clock_period_ps = opts.clock_period_ps,
	    .no_flatten = false,
	    .no_abc9 = opts.no_abc9,
	    .run_check = false,
	});
	if (probe_synth.empty()) {
		return false;
	}

	// Fast static pre-check (<5 ms): pure leaf modules with zero submodules (e.g. large
	// combinational decoders) can never have >= 2 OOC children; skip Stage-0 elaboration
	// (`write_rtlil` + `write_json meta.json`) completely so they go straight to flat synthesis.
	if (!opts.source_files.empty()) {
		const auto hier = verilog_module_scanner::discover_submodule_hierarchy(opts.top_module, opts.source_files);
		if (hier.size() <= 1) {
			out_result.used_ooc = false;
			return false;
		}
	}

	std::string yosys_bin = !opts.yosys_bin.empty() ? std::string(opts.yosys_bin) : "yosys";
	std::string quoted_out_json;
	std::string qerr;
	if (!fpga_project_settings::quote_yosys_path(opts.out_json_path, quoted_out_json, qerr)) {
		out_result.error = std::format("Invalid output JSON path: {}", qerr);
		return false;
	}

	// Build quoted source file list
	std::string yosys_file_args;
	for (const auto &src : opts.source_files) {
		std::string quoted_src;
		if (!fpga_project_settings::quote_yosys_path(src, quoted_src, qerr)) {
			out_result.error = std::format("Invalid source path for Yosys: {}", qerr);
			return false;
		}
		yosys_file_args += " " + quoted_src;
	}

	// Create isolated temporary working directory for this OOC run.
	// Under systemd-run PrivateTmp=true, /tmp is isolated inside the sandbox, so avoid /tmp/*
	// and fall back to <project_root>/.turbostar_tmp which is always mounted writable.
	static std::atomic<uint64_t> run_seq{0};
	const uint64_t run_id = run_seq.fetch_add(1, std::memory_order_relaxed);
	std::error_code ec;
	fs::path base_tmp = fs_utils::get_project_tmp_dir();
	if (base_tmp.empty() || base_tmp.string().starts_with("/tmp/")) {
		std::string proj_root = fs_utils::get_project_dir();
		if (proj_root.empty()) {
			proj_root = ".";
		}
		base_tmp = fs::absolute(proj_root, ec) / ".turbostar_tmp";
	}
	fs::path work_dir = base_tmp / std::format("turbostar_ooc_{}_{}",
	                                           static_cast<long>(getpid()),
	                                           run_id);
	fs::create_directories(work_dir, ec);
	struct scoped_dir_cleanup {
		fs::path dir;
		~scoped_dir_cleanup()
		{
			if (!dir.empty()) {
				std::error_code rm_ec;
				fs::remove_all(dir, rm_ec);
			}
		}
	} cleanup{work_dir};

	fs::path cache_dir = opts.cache_dir.empty() ? (base_tmp / "ooc_cache") : fs::path(opts.cache_dir);
	fs::create_directories(cache_dir, ec);

	const fs::path elab_il = work_dir / "elab.il";
	const fs::path meta_json = work_dir / "meta.json";
	std::string quoted_elab_il, quoted_meta_json;
	if (!fpga_project_settings::quote_yosys_path(elab_il.string(), quoted_elab_il, qerr) ||
	    !fpga_project_settings::quote_yosys_path(meta_json.string(), quoted_meta_json, qerr)) {
		out_result.error = std::format("Invalid OOC temporary path: {}", qerr);
		return false;
	}

	// =========================================================================
	// Stage 0: Fast front-end elaboration + hierarchy (preserves all parameter
	// specializations as concrete RTLIL modules)
	// =========================================================================
	if (opts.on_progress) {
		opts.on_progress(0, 0, std::format("OOC elaborating hierarchy ({})", opts.top_module));
	}

	std::string slang_param_flags;
	std::string chparam_cmds;
	for (const auto &[pk, pv] : opts.parameters) {
		slang_param_flags += std::format(" -G {}={}", pk, pv);
		chparam_cmds += std::format("; chparam -set {} {} {}", pk, pv, opts.top_module);
	}

	const std::string_view xc7_pre_read = fpga_project_settings::yosys_xilinx_pre_read_cmd(opts.target);
	const std::string xc7_slang_flags = fpga_project_settings::yosys_xilinx_slang_flags(opts.target, yosys_bin);
	const std::string xc7_real_setparam =
	    opts.use_slang ? fpga_project_settings::yosys_xilinx_real_param_setparam_cmd(opts.target, opts.source_files)
	                   : std::string{};
	const std::string read_cmd =
	    opts.use_slang
	        ? std::format("{}read_slang --single-unit --keep-hierarchy{}{}{} --top {}{}",
	                      xc7_pre_read, opts.yosys_inc_flags, xc7_slang_flags, slang_param_flags, opts.top_module,
	                      yosys_file_args)
	        : std::format("read_verilog -sv{}{}{}", opts.yosys_inc_flags, yosys_file_args, chparam_cmds);
	// Write full RTLIL (including pre-loaded Xilinx -lib blackbox/whitebox cells) for Stage 1,
	// injecting XC7 `parameter real` values via `setparam` AFTER `hierarchy -check` (so `hierarchy`
	// does not reject parameters stripped from `cells_xtra_slang.v`), then drop blackbox/whitebox
	// library modules before `write_json` so simulation processes inside `cells_sim.v` whiteboxes
	// (e.g. FDCE) do not make `write_json` fail.
	const std::string elab_script = std::format(
	    "{}; hierarchy -check -top {}; {}write_rtlil {}; delete =A:blackbox; delete =A:whitebox; write_json {}",
	    read_cmd, opts.top_module, xc7_real_setparam, quoted_elab_il, quoted_meta_json);
	const std::string elab_cmd = std::format(
	    "{}{} -q -p {}",
	    fs_utils::escape_shell_arg(yosys_bin),
	    opts.use_slang ? fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
	    fs_utils::escape_shell_arg(elab_script));

	std::string elab_out = fs_utils::execute_command_sync(elab_cmd, opts.timeout_sec, opts.is_cancelled);
	out_result.combined_log += "=== OOC Stage 0: Hierarchy Elaboration ===\n" + elab_out + "\n";

	if (opts.is_cancelled && opts.is_cancelled()) {
		out_result.error = "Cancelled during OOC elaboration";
		return false;
	}
	if (!fs::exists(elab_il) || !fs::exists(meta_json) || yosys_output_has_error(elab_out)) {
		// Elaboration failed — let caller handle or surface error directly
		out_result.used_ooc = true;
		out_result.error = "Yosys OOC hierarchy elaboration failed";
		return false;
	}

	// Parse meta.json to discover module hierarchy and cell counts
	nlohmann::json meta;
	try {
		std::ifstream min(meta_json);
		min >> meta;
	} catch (const std::exception &) {
		return false; // Fall back to single-pass synthesis
	}
	if (!meta.contains("modules") || !meta["modules"].is_object()) {
		return false;
	}
	const auto &mods_json = meta["modules"];
	const std::string top_str(opts.top_module);
	if (!mods_json.contains(top_str) || !mods_json[top_str].is_object()) {
		return false;
	}

	// Build module -> direct child modules map and cell counts
	std::map<std::string, std::vector<std::string>> module_children;
	std::map<std::string, size_t> module_cell_counts;
	for (const auto &[mname, mobj] : mods_json.items()) {
		if (!mobj.is_object() || !mobj.contains("cells") || !mobj["cells"].is_object()) {
			module_cell_counts[mname] = 0;
			continue;
		}
		const auto &cells = mobj["cells"];
		module_cell_counts[mname] = cells.size();
		std::set<std::string> child_set;
		for (const auto &[cname, cobj] : cells.items()) {
			if (cobj.is_object() && cobj.contains("type") && cobj["type"].is_string()) {
				std::string ctype = cobj["type"].get<std::string>();
				if (ctype != mname && mods_json.contains(ctype)) {
					child_set.insert(std::move(ctype));
				}
			}
		}
		module_children[mname] = std::vector<std::string>(child_set.begin(), child_set.end());
	}

	// Identify eligible direct children of top_module for OOC synthesis
	std::vector<std::string> ooc_modules;
	if (auto it = module_children.find(top_str); it != module_children.end()) {
		for (const auto &child : it->second) {
			if (!is_safe_yosys_module_name(child)) {
				continue;
			}
			// Compute transitive cell count so wrapper submodules with large children qualify
			size_t total_cells = 0;
			std::set<std::string> seen;
			std::queue<std::string> q;
			seen.insert(child);
			q.push(child);
			while (!q.empty()) {
				std::string cur = std::move(q.front());
				q.pop();
				total_cells += module_cell_counts[cur];
				if (auto cit = module_children.find(cur); cit != module_children.end()) {
					for (const auto &gc : cit->second) {
						if (seen.insert(gc).second) {
							q.push(gc);
						}
					}
				}
			}
			if (total_cells >= opts.min_ooc_cells) {
				ooc_modules.push_back(child);
			}
		}
	}

	// If fewer than 2 non-trivial direct children exist, OOC overhead isn't worthwhile — fall back cleanly
	if (ooc_modules.size() < 2) {
		out_result.used_ooc = false;
		return false;
	}

	// Hash each OOC submodule using its canonical JSON representation (+ transitive descendants)
	// from meta.json. Unlike raw RTLIL, meta.json has zero volatile Yosys 0.71+ $pub@ twine IDs,
	// so editing an unrelated sibling module never invalidates this submodule's cache entry.
	const std::string yosys_ver = get_yosys_version_tag(yosys_bin);

	struct ooc_job {
		std::string mod_name;
		std::string display_name;
		fs::path cache_path;
		bool cache_hit{false};
	};

	std::vector<ooc_job> jobs;
	jobs.reserve(ooc_modules.size());
	size_t cache_hits = 0;
	for (const auto &m : ooc_modules) {
		std::set<std::string> subtree;
		std::queue<std::string> q;
		subtree.insert(m);
		q.push(m);
		while (!q.empty()) {
			std::string cur = std::move(q.front());
			q.pop();
			if (auto cit = module_children.find(cur); cit != module_children.end()) {
				for (const auto &gc : cit->second) {
					if (mods_json.contains(gc) && subtree.insert(gc).second) {
						q.push(gc);
					}
				}
			}
		}
		std::string key_material = std::format(
		    "v9|{}|{}|{}|{}|{}|{:.0f}|{}\n",
		    yosys_ver, opts.target, opts.safe_yosys_args, opts.no_abc9 ? "noabc9" : "abc9",
		    opts.quoted_liberty_file, opts.clock_period_ps, m);
		for (const auto &sm : subtree) {
			key_material += sm;
			key_material.push_back('=');
			key_material += mods_json[sm].dump();
			key_material.push_back('\n');
		}
		std::string hash = hash_cache_key(key_material);
		fs::path cpath = cache_dir / std::format("{}.il", hash);
		bool hit = fs::exists(cpath, ec) && fs::file_size(cpath, ec) > 0;
		if (hit) {
			++cache_hits;
		}
		jobs.push_back(ooc_job{
		    .mod_name = m,
		    .display_name = format_display_name(m),
		    .cache_path = std::move(cpath),
		    .cache_hit = hit,
		});
	}

	if (jobs.size() < 2) {
		out_result.used_ooc = false;
		return false;
	}

	out_result.used_ooc = true;
	out_result.total_submodules = jobs.size();
	out_result.cache_hits = cache_hits;

	// =========================================================================
	// Stage 1: Synthesize all cache-miss submodules in parallel
	// =========================================================================
	std::vector<size_t> miss_indices;
	for (size_t i = 0; i < jobs.size(); ++i) {
		if (!jobs[i].cache_hit) {
			miss_indices.push_back(i);
		}
	}

	std::atomic<size_t> actually_synthesized{0};
	std::atomic<size_t> coalesced_hits{0};

	if (!miss_indices.empty()) {
		const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
		const size_t n_workers = std::min(miss_indices.size(), hw);

		std::atomic<size_t> next_miss{0};
		std::atomic<bool> any_failed{false};
		std::mutex state_mutex;
		std::set<std::string> active_modules;
		size_t done_count = cache_hits;
		std::string failed_mod;
		std::string failed_err;
		std::vector<std::string> worker_logs(miss_indices.size());

		auto report_progress_locked = [&]() {
			if (opts.on_progress) {
				std::string msg = format_progress_message(
				    done_count, jobs.size(), cache_hits + coalesced_hits.load(std::memory_order_relaxed),
				    active_modules);
				opts.on_progress(static_cast<int64_t>(done_count), static_cast<int64_t>(jobs.size()), msg);
			}
		};

		auto worker_fn = [&]() {
			while (true) {
				if (any_failed.load(std::memory_order_acquire) ||
				    (opts.is_cancelled && opts.is_cancelled())) {
					break;
				}
				const size_t mi = next_miss.fetch_add(1, std::memory_order_relaxed);
				if (mi >= miss_indices.size()) {
					break;
				}
				const auto &job = jobs[miss_indices[mi]];
				{
					std::lock_guard<std::mutex> lock(state_mutex);
					active_modules.insert(job.display_name);
					report_progress_locked();
				}

				// Single-flight deduplication: if a concurrent OOC run in this process is already
				// synthesizing this exact cache key, wait for it instead of running duplicate Yosys.
				const std::string cache_key = job.cache_path.string();
				std::shared_ptr<ooc_inflight_entry> leader_entry;
				bool served_from_shared = false;
				std::string local_err;
				bool local_ok = false;
				std::string sub_out;

				while (!served_from_shared && !leader_entry) {
					std::shared_ptr<ooc_inflight_entry> wait_entry;
					{
						auto &reg = ooc_inflight_registry::instance();
						std::lock_guard<std::mutex> rlock(reg.mu);
						std::error_code cec;
						if (fs::exists(job.cache_path, cec) && fs::file_size(job.cache_path, cec) > 0) {
							served_from_shared = true;
							local_ok = true;
						} else if (auto it = reg.inflight.find(cache_key); it != reg.inflight.end()) {
							wait_entry = it->second;
						} else {
							leader_entry = std::make_shared<ooc_inflight_entry>();
							reg.inflight[cache_key] = leader_entry;
						}
					}
					if (wait_entry) {
						std::unique_lock<std::mutex> wlock(wait_entry->mu);
						while (!wait_entry->done) {
							if (any_failed.load(std::memory_order_acquire) ||
							    (opts.is_cancelled && opts.is_cancelled())) {
								local_err = std::format("Cancelled while waiting for shared OOC module '{}'",
								                        job.display_name);
								break;
							}
							wait_entry->cv.wait_for(wlock, std::chrono::milliseconds(200));
						}
						if (!local_err.empty()) {
							break;
						}
						if (wait_entry->ok) {
							std::error_code cec;
							if (fs::exists(job.cache_path, cec) && fs::file_size(job.cache_path, cec) > 0) {
								served_from_shared = true;
								local_ok = true;
							}
						}
						// If the leader failed, loop once to re-check/claim leadership ourselves.
					}
				}

				if (served_from_shared) {
					coalesced_hits.fetch_add(1, std::memory_order_relaxed);
				} else if (leader_entry) {
					// Ensure inflight entry is always released and waiters notified even on early exit
					struct scoped_inflight_release {
						std::string key;
						std::shared_ptr<ooc_inflight_entry> entry;
						bool *ok_ptr{nullptr};
						~scoped_inflight_release()
						{
							if (entry) {
								{
									std::lock_guard<std::mutex> elock(entry->mu);
									entry->ok = ok_ptr ? *ok_ptr : false;
									entry->done = true;
								}
								{
									auto &reg = ooc_inflight_registry::instance();
									std::lock_guard<std::mutex> rlock(reg.mu);
									auto it = reg.inflight.find(key);
									if (it != reg.inflight.end() && it->second == entry) {
										reg.inflight.erase(it);
									}
								}
								entry->cv.notify_all();
							}
						}
					} release_guard{cache_key, leader_entry, &local_ok};

					fs::path sub_tmp_out =
					    cache_dir / std::format("{}.{}.{}.{}.tmp", job.cache_path.filename().string(),
					                            static_cast<long>(getpid()), run_id, mi);

					std::string q_out, q_err;
					if (!fpga_project_settings::quote_yosys_path(sub_tmp_out.string(), q_out, q_err)) {
						local_err = q_err;
					} else {
						std::string sub_yosys_args(opts.safe_yosys_args);
						if (fpga_project_settings::is_xc7_target(opts.target)) {
							if (sub_yosys_args.find("-noiopad") == std::string::npos) {
								if (!sub_yosys_args.empty()) sub_yosys_args += " ";
								sub_yosys_args += "-noiopad";
							}
							if (sub_yosys_args.find("-noclkbuf") == std::string::npos) {
								if (!sub_yosys_args.empty()) sub_yosys_args += " ";
								sub_yosys_args += "-noclkbuf";
							}
						}
						const std::string sub_synth = fpga_project_settings::build_yosys_fpga_synth_script({
						    .target = opts.target,
						    .top_module = job.mod_name,
						    .quoted_out_json = "",
						    .safe_yosys_args = sub_yosys_args,
						    .quoted_liberty_file = opts.quoted_liberty_file,
						    .clock_period_ps = opts.clock_period_ps,
						    .no_flatten = false,
						    .no_abc9 = opts.no_abc9,
						    .run_check = false,
						});
						const std::string sub_script = std::format(
						    "read_rtlil {}; {}; select -module {}; setattr -mod -unset top; write_rtlil -selected {}",
						    quoted_elab_il, sub_synth, job.mod_name, q_out);
						const std::string sub_cmd = std::format(
						    "{} -q -p {}",
						    fs_utils::escape_shell_arg(yosys_bin),
						    fs_utils::escape_shell_arg(sub_script));

						sub_out = fs_utils::execute_command_sync(
						    sub_cmd, opts.timeout_sec, [&]() {
							    return any_failed.load(std::memory_order_acquire) ||
							           (opts.is_cancelled && opts.is_cancelled());
						    });

						std::error_code fec;
						if (fs::exists(sub_tmp_out, fec) && fs::file_size(sub_tmp_out, fec) > 0 &&
						    !yosys_output_has_error(sub_out)) {
							fs::rename(sub_tmp_out, job.cache_path, fec);
							if (!fec) {
								local_ok = true;
								actually_synthesized.fetch_add(1, std::memory_order_relaxed);
							} else {
								// Another process may have populated the same hash concurrently
								if (fs::exists(job.cache_path, fec) && fs::file_size(job.cache_path, fec) > 0) {
									fs::remove(sub_tmp_out, fec);
									local_ok = true;
								} else {
									local_err = std::format("Failed to commit OOC cache for {}: {}",
									                        job.display_name, fec.message());
								}
							}
						} else {
							fs::remove(sub_tmp_out, fec);
							local_err = std::format("OOC synthesis failed or timed out for module '{}'",
							                        job.display_name);
						}
					}
				}

				worker_logs[mi] = std::format("=== OOC Submodule: {} ===\n{}\n", job.display_name, sub_out);

				{
					std::lock_guard<std::mutex> lock(state_mutex);
					active_modules.erase(job.display_name);
					if (local_ok) {
						++done_count;
					} else {
						if (!any_failed.exchange(true, std::memory_order_acq_rel)) {
							failed_mod = job.display_name;
							failed_err = local_err;
						}
					}
					report_progress_locked();
				}
			}
		};

		if (n_workers <= 1) {
			worker_fn();
		} else {
			std::vector<std::thread> pool;
			pool.reserve(n_workers);
			for (size_t w = 0; w < n_workers; ++w) {
				pool.emplace_back(worker_fn);
			}
			for (auto &t : pool) {
				if (t.joinable()) {
					t.join();
				}
			}
		}

		for (const auto &wl : worker_logs) {
			if (!wl.empty()) {
				out_result.combined_log += wl;
			}
		}

		if (opts.is_cancelled && opts.is_cancelled()) {
			out_result.error = "Cancelled during OOC submodule synthesis";
			return false;
		}
		if (any_failed.load()) {
			out_result.failed_module = failed_mod;
			out_result.error = failed_err;
			return false;
		}
	}

	out_result.cache_hits = cache_hits + coalesced_hits.load(std::memory_order_relaxed);
	out_result.synthesized = actually_synthesized.load(std::memory_order_relaxed);

	// =========================================================================
	// Stage 2: Synthesize top-level glue with OOC submodules blackboxed, then
	// link mapped submodule RTLILs back in, flatten, opt_clean, and write_json
	// =========================================================================
	if (opts.on_progress) {
		opts.on_progress(
		    static_cast<int64_t>(jobs.size()),
		    static_cast<int64_t>(jobs.size()),
		    std::format("OOC synth: linking & flattening {} ({} submodules, {} cached)",
		                opts.top_module, jobs.size(), cache_hits));
	}

	std::string bb_cmds;
	std::string rd_cmds;
	for (const auto &job : jobs) {
		std::string q_cpath;
		if (!fpga_project_settings::quote_yosys_path(job.cache_path.string(), q_cpath, qerr)) {
			out_result.error = std::format("Invalid OOC cache path: {}", qerr);
			return false;
		}
		bb_cmds += std::format("blackbox {}; ", job.mod_name);
		// Use -overwrite instead of `delete <mod>` because synth_<target> may already prune
		// blackbox stubs, which otherwise emits benign "Selection did not match any module" warnings.
		rd_cmds += std::format("read_rtlil -overwrite {}; ", q_cpath);
	}

	const bool is_xc7 = fpga_project_settings::is_xc7_target(opts.target);
	const bool user_requested_noiopad = (opts.safe_yosys_args.find("-noiopad") != std::string::npos);
	std::string top_yosys_args(opts.safe_yosys_args);
	if (is_xc7 && !user_requested_noiopad) {
		// Defer Xilinx iopadmap until AFTER linking OOC submodules so Yosys sees IOBUF/IOBUFDS/OBUFDS
		// instantiated inside submodules (e.g. DDR3 PHY) and does not double-insert I/O pads.
		if (!top_yosys_args.empty()) top_yosys_args += " ";
		top_yosys_args += "-noiopad";
	}
	const std::string top_synth = fpga_project_settings::build_yosys_fpga_synth_script({
	    .target = opts.target,
	    .top_module = opts.top_module,
	    .quoted_out_json = "",
	    .safe_yosys_args = top_yosys_args,
	    .quoted_liberty_file = opts.quoted_liberty_file,
	    .clock_period_ps = opts.clock_period_ps,
	    .no_flatten = true,
	    .no_abc9 = opts.no_abc9,
	    .run_check = false,
	});

	const std::string post_link_iopad =
	    (is_xc7 && !user_requested_noiopad)
	        ? "iopadmap -bits -outpad OBUF I:O -inpad IBUF O:I -toutpad OBUFT ~T:I:O -tinoutpad IOBUF ~T:O:I:IO A:top; opt_clean; "
	        : "";
	const std::string link_script = std::format(
	    "read_rtlil {}; {}{}; {}hierarchy -top {}; flatten; opt_clean; {}{}write_json {}",
	    quoted_elab_il,
	    bb_cmds,
	    top_synth,
	    rd_cmds,
	    opts.top_module,
	    post_link_iopad,
	    opts.run_check ? "check; stat; " : "",
	    quoted_out_json);

	const std::string link_cmd = std::format(
	    "{} -p {}",
	    fs_utils::escape_shell_arg(yosys_bin),
	    fs_utils::escape_shell_arg(link_script));

	std::string link_out = fs_utils::execute_command_sync(link_cmd, opts.timeout_sec, opts.is_cancelled);
	out_result.combined_log += "=== OOC Stage 2: Top-Level Link & Flatten ===\n" + link_out + "\n";

	if (opts.is_cancelled && opts.is_cancelled()) {
		out_result.error = "Cancelled during OOC top-level link";
		return false;
	}
	if (!fs::exists(opts.out_json_path, ec) || yosys_output_has_error(link_out)) {
		out_result.error = "OOC top-level synthesis and linking failed";
		return false;
	}

	out_result.ok = true;
	return true;
}

} // namespace verilog
