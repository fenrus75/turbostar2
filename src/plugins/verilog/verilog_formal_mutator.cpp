#include "plugins/verilog/verilog_formal_mutator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctre.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <unordered_map>

#include "fs_utils.h"
#include "mapped_file.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_module_scanner.h"

namespace fs = std::filesystem;

namespace verilog
{

namespace
{

struct scoped_temp_dir {
	fs::path path;
	~scoped_temp_dir()
	{
		if (!path.empty()) {
			std::error_code ec;
			fs::remove_all(path, ec);
		}
	}
};

// RAII guard for a worker slot — uses the per-call semaphore if provided, otherwise borrows
// dynamically from background_task_manager's process-wide worker-slot pool so concurrent
// background tasks share all host cores and expand immediately when a sibling finishes.
struct scoped_worker_slot {
	std::counting_semaphore<> *sem{nullptr};
	agentlib::background_task_manager::scoped_worker_slot global_slot;
	bool acquired{false};

	scoped_worker_slot(std::counting_semaphore<> *s, agentlib::background_task_handle &handle) : sem(s)
	{
		if (sem) {
			while (!handle.is_cancelled()) {
				if (sem->try_acquire_for(std::chrono::milliseconds(50))) {
					acquired = true;
					return;
				}
			}
			return;
		}
		global_slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
		acquired = global_slot.acquired();
	}

	~scoped_worker_slot()
	{
		if (sem && acquired) {
			sem->release();
		}
	}

	scoped_worker_slot(const scoped_worker_slot &) = delete;
	scoped_worker_slot &operator=(const scoped_worker_slot &) = delete;
};

std::string trim_sv_str(std::string_view sv)
{
	while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
		sv.remove_suffix(1);
	}
	return std::string(sv);
}

// Split a Yosys mutate command line into whitespace-delimited tokens (respecting single/double quotes).
std::vector<std::string> tokenize_mutate_line(std::string_view line)
{
	std::vector<std::string> tokens;
	size_t i = 0;
	while (i < line.size()) {
		while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) {
			++i;
		}
		if (i >= line.size()) {
			break;
		}
		std::string tok;
		if (line[i] == '"' || line[i] == '\'') {
			char q = line[i++];
			while (i < line.size() && line[i] != q) {
				tok.push_back(line[i++]);
			}
			if (i < line.size()) {
				++i;
			}
		} else {
			while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
				tok.push_back(line[i++]);
			}
		}
		if (!tok.empty()) {
			tokens.push_back(std::move(tok));
		}
	}
	return tokens;
}

// Parse a Yosys `-src` tag such as `/abs/path/alu.sv:9.13-9.35` or `src/alu.sv:42`.
bool parse_src_tag(std::string_view tag, std::string_view project_root, std::string &out_file, int &out_line)
{
	size_t colon = tag.rfind(':');
	if (colon == std::string_view::npos || colon == 0 || colon + 1 >= tag.size()) {
		return false;
	}
	std::string_view path_part = tag.substr(0, colon);
	std::string_view loc_part = tag.substr(colon + 1);

	int line_num = 0;
	size_t digits = 0;
	while (digits < loc_part.size() && loc_part[digits] >= '0' && loc_part[digits] <= '9') {
		line_num = line_num * 10 + (loc_part[digits] - '0');
		++digits;
	}
	if (digits == 0 || line_num <= 0) {
		return false;
	}

	std::string file_str(path_part);
	if (!project_root.empty()) {
		std::error_code ec;
		fs::path rel = fs::relative(fs::path(file_str), fs::path(project_root), ec);
		if (!ec && !rel.empty() && !rel.generic_string().starts_with("..")) {
			file_str = rel.generic_string();
		}
	}

	out_file = std::move(file_str);
	out_line = line_num;
	return true;
}

std::string read_rtl_snippet(const std::string &source_file, int line_num, const std::string &project_root)
{
	if (source_file.empty() || line_num <= 0) {
		return "";
	}
	std::error_code ec;
	fs::path resolved(source_file);
	if (!resolved.is_absolute() && !project_root.empty()) {
		resolved = fs::path(project_root) / resolved;
	}
	if (!fs::is_regular_file(resolved, ec)) {
		return "";
	}
	std::string err;
	auto mf = mapped_file::get_cached(resolved.string(), err, /*populate=*/false);
	if (!mf) {
		return "";
	}
	const auto lines = mf->lines();
	if (static_cast<size_t>(line_num) > lines.size()) {
		return "";
	}
	const int start_ln = std::max(1, line_num - 1);
	const int end_ln = std::min(static_cast<int>(lines.size()), line_num + 1);
	std::ostringstream oss;
	for (int ln = start_ln; ln <= end_ln; ++ln) {
		oss << std::format("{} {:>4}: {}\n",
		                   (ln == line_num ? "-->" : "   "),
		                   ln,
		                   lines[static_cast<size_t>(ln) - 1]);
	}
	return oss.str();
}

std::string build_path_prefix(const mutation_run_config &cfg)
{
	std::string prefix;
	auto prepend_dir = [&](const std::string &bin) {
		if (bin.empty()) {
			return;
		}
		fs::path dir = fs::path(bin).parent_path();
		if (!dir.empty()) {
			if (!prefix.empty()) {
				prefix += ":";
			}
			prefix += dir.string();
		}
	};
	prepend_dir(cfg.sby_bin);
	prepend_dir(cfg.yosys_bin);
	prepend_dir(cfg.verilator_bin);
	if (const char *env_path = std::getenv("PATH"); env_path != nullptr && *env_path != '\0') {
		if (!prefix.empty()) {
			prefix += ":";
		}
		prefix += env_path;
	}
	return prefix;
}

bool sby_log_has_fail(std::string_view out, std::string_view task_name)
{
	std::string needle = std::format("_{}] DONE (FAIL", task_name);
	return out.find(needle) != std::string_view::npos;
}

bool sim_output_failed(std::string_view out)
{
	const bool nonzero_exit =
	    (out.find("Process exited with code") != std::string_view::npos) &&
	    (out.find("Process exited with code 0\n") == std::string_view::npos) &&
	    !out.ends_with("Process exited with code 0");
	return nonzero_exit ||
	       (out.find("Command timed out") != std::string_view::npos) ||
	       (out.find("FAIL") != std::string_view::npos) ||
	       (out.find("%Error") != std::string_view::npos) ||
	       (out.find("Assertion failed") != std::string_view::npos);
}

// Stage RTL + formal files by basename in `stage_dir` (matching SBY's `[files]` layout) and
// return a map from staged basename -> project-relative path for clean source reporting.
std::map<std::string, std::string> stage_files_by_basename(std::span<const std::string> files,
                                                           std::string_view project_root,
                                                           const fs::path &stage_dir,
                                                           std::string &out_file_args)
{
	std::error_code ec;
	fs::create_directories(stage_dir, ec);
	std::map<std::string, std::string> base_to_rel;
	out_file_args.clear();
	std::set<std::string> seen_canon;
	size_t collision_idx = 0;
	for (const auto &src : files) {
		fs::path canon = fs::weakly_canonical(src, ec);
		if (ec) {
			canon = fs::path(src);
			ec.clear();
		}
		if (!seen_canon.insert(canon.string()).second) {
			continue; // Skip duplicate identical source file
		}
		std::string base = canon.filename().string();
		// Sanitize staged symlink filename so it never requires quoting in `read_slang` or `read_verilog`
		// (read_slang treats literal surrounding double quotes as part of the filename).
		for (char &ch : base) {
			unsigned char uc = static_cast<unsigned char>(ch);
			if (!std::isalnum(uc) && ch != '_' && ch != '.' && ch != '-') {
				ch = '_';
			}
		}
		// Disambiguate distinct files sharing a basename (e.g. rtl/a/defs.sv vs rtl/b/defs.sv)
		if (base_to_rel.contains(base)) {
			base = std::format("{}_{}", ++collision_idx, base);
		}
		fs::path link_path = stage_dir / base;
		if (!fs::exists(link_path, ec)) {
			fs::create_symlink(canon, link_path, ec);
			if (ec) {
				ec.clear();
				fs::copy_file(canon, link_path, fs::copy_options::overwrite_existing, ec);
			}
			ec.clear();
		}
		out_file_args += " " + base;

		std::string rel_str = canon.string();
		if (!project_root.empty()) {
			fs::path rel = fs::relative(canon, fs::path(project_root), ec);
			if (!ec && !rel.empty() && !rel.generic_string().starts_with("..")) {
				rel_str = rel.generic_string();
			}
			ec.clear();
		}
		base_to_rel[base] = std::move(rel_str);
	}
	return base_to_rel;
}

// Extract a concise Yosys cell kind (e.g. `$eq`, `$procmux`, `$procdff`, `$add`) from a cell name
// such as `$/proj/alu.sv:10$eq$5` or `$procmux$40`.
std::string extract_cell_type(std::string_view cell_name)
{
	if (cell_name.empty()) {
		return "";
	}
	// Yosys names cells either `$<kind>$<id>` (e.g. `$procmux$40`) or `$<file>:<line>$<kind>$<id>`
	size_t last_dollar = cell_name.rfind('$');
	if (last_dollar != std::string_view::npos && last_dollar > 0) {
		size_t prev_dollar = cell_name.rfind('$', last_dollar - 1);
		if (prev_dollar != std::string_view::npos) {
			std::string_view kind = cell_name.substr(prev_dollar, last_dollar - prev_dollar);
			// Strip trailing `_CMP0` etc. if any, and ensure it looks like `$ident`
			if (kind.size() > 1 && kind.find('/') == std::string_view::npos &&
			    kind.find(':') == std::string_view::npos) {
				return std::string(kind);
			}
		}
	}
	return "";
}

std::string extract_first_matching_line(std::string_view text, std::string_view needle)
{
	size_t pos = text.find(needle);
	if (pos == std::string_view::npos) {
		return "";
	}
	size_t line_start = text.rfind('\n', pos);
	line_start = (line_start == std::string_view::npos) ? 0 : line_start + 1;
	size_t line_end = text.find('\n', pos);
	if (line_end == std::string_view::npos) {
		line_end = text.size();
	}
	return trim_sv_str(text.substr(line_start, line_end - line_start));
}

// Stage 1: Elaborate RTL + formal once into `work_dir/prepped.il` and generate up to `max_mutations`
// RTL-only candidates via `yosys mutate -list`. Reusing `prepped.il` in Stages 2, 3, and 4 guarantees
// 100% cell-ID identity and avoids re-running `read_slang` + `prep` on every mutant.
std::vector<mutation_candidate> generate_mutations(const mutation_run_config &cfg,
                                                   const fs::path &work_dir,
                                                   const std::string &path_prefix,
                                                   agentlib::background_task_handle &handle,
                                                   fs::path &out_prepped_il,
                                                   std::string &out_error)
{
	std::vector<mutation_candidate> result;
	fs::path stage_dir = work_dir / "src_stage";
	std::vector<std::string> all_sources = cfg.rtl_files;
	all_sources.insert(all_sources.end(), cfg.formal_files.begin(), cfg.formal_files.end());

	std::set<std::string> formal_basenames;
	for (const auto &ff : cfg.formal_files) {
		formal_basenames.insert(fs::path(ff).filename().string());
	}

	std::string file_args;
	auto base_to_rel = stage_files_by_basename(all_sources, cfg.project_root, stage_dir, file_args);
	// Stage any $readmemh/$readmemb data files referenced by RTL (e.g. ROM/RAM init files)
	verilog_module_scanner::stage_readmem_files(all_sources, stage_dir, cfg.project_root);

	out_prepped_il = work_dir / "prepped.il";
	fs::path mut_list_file = work_dir / "mutations.txt";
	fs::path gen_script = work_dir / "gen_mutations.ys";
	const auto inc_dirs = fpga_project_settings::collect_include_dirs(
	    cfg.project_root, fpga_project_settings::detect_sv_path(cfg.project_root), cfg.rtl_files);
	const std::string inc_flags = fpga_project_settings::format_yosys_include_flags(inc_dirs);

	{
		std::ofstream sf(gen_script, std::ios::binary | std::ios::trunc);
		if (!sf) {
			out_error = "Failed to write Yosys mutation generation script.";
			return result;
		}
		if (cfg.use_slang) {
			std::string param_args;
			for (const auto &[pk, pv] : cfg.parameters) {
				param_args += std::format(" -G {}={}", pk, pv);
			}
			sf << fpga_project_settings::yosys_slang_script_prefix(cfg.yosys_bin);
			sf << std::format("read_slang --single-unit --keep-hierarchy{}{} --top {} -DFORMAL{}\n", inc_flags, param_args, cfg.module_name, file_args);
		} else {
			sf << std::format("read_verilog -sv -formal{}{}\n", inc_flags, file_args);
			for (const auto &[pk, pv] : cfg.parameters) {
				sf << std::format("chparam -set {} {} {}\n", pk, pv, cfg.module_name);
			}
		}
		sf << std::format("prep -top {}\n", cfg.module_name);
		sf << std::format("write_rtlil {}\n", out_prepped_il.string());
		// Exclude bound formal property modules and independently verified child submodules
		// from mutation generation so 100% of the sample budget targets this module's own
		// logic, its submodule port/glue connections, and any unverified helper submodules.
		sf << "select *\n";
		const auto formal_mods = verilog_module_scanner::discover_modules_in_files(cfg.formal_files);
		for (const auto &fm : formal_mods) {
			sf << std::format("select -del {}\n", fm.module_name);
			sf << std::format("select -del {}$*\n", fm.module_name);
		}
		sf << "select -del *_props*\n";
		for (const auto &sub : cfg.skip_submodules) {
			if (!sub.empty() && sub != cfg.module_name &&
			    fpga_project_settings::is_valid_verilog_identifier(sub)) {
				sf << std::format("select -del {}\n", sub);
				sf << std::format("select -del {}$*\n", sub);
			}
		}
		// Request 2x max_mutations so any post-filtered lines still yield the full requested budget.
		const int req_count = std::max(cfg.max_mutations * 2, cfg.max_mutations + 16);
		sf << std::format("mutate -list {} -seed {} -o {}\n", req_count, cfg.seed, mut_list_file.string());
	}

	std::string yosys_exe = cfg.yosys_bin.empty() ? "yosys" : cfg.yosys_bin;
	std::string cmd = std::format("cd {} && PATH={} {} -q -s {} 2>&1",
	                              fs_utils::escape_shell_arg(stage_dir.string()),
	                              fs_utils::escape_shell_arg(path_prefix),
	                              fs_utils::escape_shell_arg(yosys_exe),
	                              fs_utils::escape_shell_arg(gen_script.string()));
	std::string out;
	{
		scoped_worker_slot slot(cfg.shared_worker_slots, handle);
		if (handle.is_cancelled()) {
			return result;
		}
		out = fs_utils::execute_command_sync(cmd, 60, [&handle]() { return handle.is_cancelled(); });
	}
	std::error_code ec;
	if (!fs::is_regular_file(mut_list_file, ec) || !fs::is_regular_file(out_prepped_il, ec)) {
		out_error = std::format("Yosys mutate -list failed for module '{}': {}", cfg.module_name, trim_sv_str(out));
		return result;
	}

	std::ifstream mf(mut_list_file);
	std::string line;
	int next_id = 1;
	while (std::getline(mf, line) && static_cast<int>(result.size()) < cfg.max_mutations) {
		auto cand = verilog_formal_mutator::parse_mutation_line(line, next_id, cfg.project_root);
		if (!cand) {
			continue;
		}
		// Skip any mutation inside bound formal property modules or independently verified submodules
		// (handles both plain names and read_slang --keep-hierarchy names like `div_mod$cpu.u_div`).
		std::string base_mod_name = cand->module_name;
		if (size_t dollar = base_mod_name.find('$'); dollar != std::string::npos) {
			base_mod_name = base_mod_name.substr(0, dollar);
		}
		if (base_mod_name.ends_with("_props") || cand->module_name.find("_props") != std::string::npos ||
		    cand->cell_name.find("u_props") != std::string::npos ||
		    (base_mod_name != cfg.module_name && cfg.skip_submodules.contains(base_mod_name))) {
			continue;
		}
		// Skip Yosys $mem_v2 internal clock/reset/async-enable tie-off ports: mutating RD_SRST,
		// RD_ARST, or RD_EN on a combinational read port violates Yosys kernel/mem.cc assertions
		// during Stage 3 `memory_map` (e.g. `Assert port.srst == State::S0 failed`).
		if (cand->port_name == "RD_SRST" || cand->port_name == "RD_ARST" ||
		    cand->port_name == "RD_EN" || cand->port_name == "RD_CLK" ||
		    cand->port_name == "WR_CLK") {
			continue;
		}
		std::string src_base = fs::path(cand->source_file).filename().string();
		if (formal_basenames.contains(src_base) || cand->source_file.find("_props.sv") != std::string::npos) {
			continue;
		}
		if (auto it = base_to_rel.find(src_base); it != base_to_rel.end()) {
			cand->source_file = it->second;
		}
		if (cand->source_file.empty() || cand->source_line <= 0) {
			continue;
		}
		result.push_back(std::move(*cand));
		++next_id;
	}
	return result;
}

// Stage 2: Run SBY (bmc + cover) on a single mutant using pre-elaborated `prepped.il`.
// Returns true if formal caught the mutant or hit an explicit SBY error.
bool run_formal_on_mutant(const mutation_run_config &cfg,
                          const mutation_candidate &cand,
                          const fs::path &prepped_il,
                          const fs::path &work_dir,
                          const std::string &path_prefix,
                          agentlib::background_task_handle &handle,
                          mutation_outcome &out_outcome)
{
	fs::path mdir = work_dir / std::format("f_{}", cand.id);
	std::error_code ec;
	fs::create_directories(mdir, ec);

	fs::path sby_file = mdir / "mut.sby";
	{
		std::ofstream sf(sby_file, std::ios::binary | std::ios::trunc);
		sf << "[tasks]\nbmc\ncover\n\n[options]\n";
		sf << std::format("bmc: mode bmc\nbmc: depth {}\n", cfg.formal_depth);
		sf << std::format("cover: mode cover\ncover: depth {}\n", cfg.formal_depth);
		sf << "\n[engines]\n";
		sf << std::format("smtbmc {}\n", cfg.solver);
		sf << "\n[script]\n";
		sf << "read_rtlil prepped.il\n";
		sf << cand.raw_command << "\n";
		sf << std::format("prep -top {}\n", cfg.module_name);
		sf << "\n[files]\n";
		sf << prepped_il.string() << "\n";
	}

	std::string cmd = std::format("cd {} && PATH={} {} -f mut.sby 2>&1",
	                              fs_utils::escape_shell_arg(mdir.string()),
	                              fs_utils::escape_shell_arg(path_prefix),
	                              fs_utils::escape_shell_arg(cfg.sby_bin));
	std::string out;
	{
		scoped_worker_slot slot(cfg.shared_worker_slots, handle);
		if (handle.is_cancelled()) {
			fs::remove_all(mdir, ec);
			return false;
		}
		auto t0 = std::chrono::steady_clock::now();
		out = fs_utils::execute_command_sync(
		    cmd, cfg.per_mutant_timeout_sec, [&handle]() { return handle.is_cancelled(); });
		auto t1 = std::chrono::steady_clock::now();
		out_outcome.elapsed_sec += std::chrono::duration<double>(t1 - t0).count();
	}

	if (verilog_formal_mutator::classify_formal_sby_output(out, "bmc+cover", cfg.per_mutant_timeout_sec,
	                                                       out_outcome.verdict, out_outcome.detail)) {
		fs::remove_all(mdir, ec);
		return true;
	}

	// K-induction (`prove`) fallback for BMC survivors: catches unbounded invariant violations
	// (such as state-space properties proven by k-induction beyond reset-based BMC depth) without
	// paying k-induction cost on the ~80% of mutants already killed by fast BMC.
	if (cfg.try_prove_on_survivors && !handle.is_cancelled()) {
		fs::path pdir = mdir / "prove";
		fs::create_directories(pdir, ec);
		fs::path prove_sby = pdir / "mut_prove.sby";
		{
			std::ofstream sf(prove_sby, std::ios::binary | std::ios::trunc);
			sf << "[tasks]\nprove\n\n[options]\n";
			sf << std::format("prove: mode prove\nprove: depth {}\n", cfg.formal_depth);
			sf << "\n[engines]\n";
			sf << std::format("smtbmc {}\n", cfg.solver);
			sf << "\n[script]\n";
			sf << "read_rtlil prepped.il\n";
			sf << cand.raw_command << "\n";
			sf << std::format("prep -top {}\n", cfg.module_name);
			sf << "\n[files]\n";
			sf << prepped_il.string() << "\n";
		}
		const int prove_timeout = std::clamp(cfg.per_mutant_timeout_sec, 15, 45);
		std::string prove_cmd = std::format("cd {} && PATH={} {} -f mut_prove.sby 2>&1",
		                                    fs_utils::escape_shell_arg(pdir.string()),
		                                    fs_utils::escape_shell_arg(path_prefix),
		                                    fs_utils::escape_shell_arg(cfg.sby_bin));
		std::string prove_out;
		{
			scoped_worker_slot slot(cfg.shared_worker_slots, handle);
			if (!handle.is_cancelled()) {
				auto t0 = std::chrono::steady_clock::now();
				prove_out = fs_utils::execute_command_sync(
				    prove_cmd, prove_timeout, [&handle]() { return handle.is_cancelled(); });
				auto t1 = std::chrono::steady_clock::now();
				out_outcome.elapsed_sec += std::chrono::duration<double>(t1 - t0).count();
			}
		}
		if (sby_log_has_fail(prove_out, "prove")) {
			out_outcome.verdict = mutation_verdict::formal_caught_assert;
			out_outcome.detail = extract_first_matching_line(prove_out, "Assert failed");
			if (out_outcome.detail.empty()) {
				out_outcome.detail = "Formal k-induction (prove) assertion failed on mutant";
			}
			fs::remove_all(mdir, ec);
			return true;
		}
	}

	fs::remove_all(mdir, ec);
	return false;
}

// Read a VCD file while stripping the volatile `$date ... $end` header block
// so identical waveforms generated at different timestamps compare byte-for-byte equal.
std::string read_normalized_vcd_bytes(const fs::path &p)
{
	std::ifstream ifs(p, std::ios::binary);
	if (!ifs) {
		return "";
	}
	std::ostringstream oss;
	std::string line;
	bool in_date = false;
	while (std::getline(ifs, line)) {
		std::string trimmed = trim_sv_str(line);
		if (trimmed == "$date") {
			in_date = true;
			continue;
		}
		if (in_date) {
			if (trimmed == "$end") {
				in_date = false;
			}
			continue;
		}
		oss << line << "\n";
	}
	return oss.str();
}

fs::path find_first_vcd_in_dir(const fs::path &dir)
{
	std::error_code ec;
	for (const auto &entry : fs::recursive_directory_iterator(dir, ec)) {
		if (entry.is_regular_file(ec) && entry.path().extension() == ".vcd") {
			return entry.path();
		}
	}
	return {};
}

// Reconstruct unpacked array aliases (`wire [W-1:0] gpr [0:7]; assign gpr[0] = \gpr[0] ; ...`)
// inside each module block after Yosys `memory_map` flattens unpacked arrays into escaped scalar
// registers (`reg [15:0] \gpr[0] ;`), so hierarchical testbench probes like `dut.u_regfile.gpr[i]`
// keep compiling cleanly when a submodule containing unpacked arrays is mutated.
void synthesize_unpacked_array_aliases(std::string &verilog_src)
{
	struct array_info {
		std::string width_spec; // e.g. "[15:0] " or ""
		std::set<int> indices;
	};

	size_t mod_pos = 0;
	while ((mod_pos = verilog_src.find("module ", mod_pos)) != std::string::npos) {
		if (mod_pos > 0 && verilog_src[mod_pos - 1] != '\n') {
			mod_pos += 7;
			continue;
		}
		size_t end_pos = verilog_src.find("\nendmodule", mod_pos);
		if (end_pos == std::string::npos) {
			break;
		}
		std::string_view block = std::string_view(verilog_src).substr(mod_pos, end_pos - mod_pos);
		std::map<std::string, array_info> arrays;

		size_t lp = 0;
		while (lp < block.size()) {
			size_t nl = block.find('\n', lp);
			std::string_view line = (nl == std::string_view::npos) ? block.substr(lp) : block.substr(lp, nl - lp);
			lp = (nl == std::string_view::npos) ? block.size() : (nl + 1);
			if (auto m = ctre::match<R"(\s*(?:reg|wire)\s+(\[\d+:\d+\]\s+)?\\([A-Za-z_][A-Za-z0-9_]*)\[(\d+)\]\s*;\s*)">(line)) {
				std::string name = m.get<2>().to_string();
				int idx = 0;
				try {
					idx = std::stoi(m.get<3>().to_string());
				} catch (...) {
					continue;
				}
				if (idx < 0 || idx > 1024) {
					continue;
				}
				auto &info = arrays[name];
				if (info.width_spec.empty() && m.get<1>()) {
					info.width_spec = m.get<1>().to_string();
				}
				info.indices.insert(idx);
			}
		}

		std::ostringstream aliases;
		for (const auto &[name, info] : arrays) {
			if (info.indices.empty()) {
				continue;
			}
			// Skip if the module already declares a plain signal/port with the same name
			if (block.find(std::format(" {} ;", name)) != std::string_view::npos ||
			    block.find(std::format(" {};", name)) != std::string_view::npos ||
			    block.find(std::format(" {} [", name)) != std::string_view::npos) {
				continue;
			}
			const int min_idx = *info.indices.begin();
			const int max_idx = *info.indices.rbegin();
			aliases << std::format("  wire {}{} [{}:{}];\n", info.width_spec, name, min_idx, max_idx);
			for (int idx : info.indices) {
				aliases << std::format("  assign {}[{}] = \\{}[{}] ;\n", name, idx, name, idx);
			}
		}

		std::string alias_str = aliases.str();
		if (!alias_str.empty()) {
			verilog_src.insert(end_pos + 1, alias_str);
			mod_pos = end_pos + 1 + alias_str.size() + 9;
		} else {
			mod_pos = end_pos + 10;
		}
	}
}

// Stage 3: Compile-once Verilator simulation screening for a batch of formal survivors.
void run_sim_screening_on_survivors(const mutation_run_config &cfg,
                                    const std::vector<size_t> &survivor_indices,
                                    std::vector<mutation_outcome> &outcomes,
                                    const fs::path &prepped_il,
                                    const fs::path &work_dir,
                                    const std::string &path_prefix,
                                    agentlib::background_task_handle &handle,
                                    std::string &out_skip_reason)
{
	if (cfg.skip_sim || cfg.testbench_files.empty() || cfg.verilator_bin.empty() || survivor_indices.empty()) {
		return;
	}

	std::error_code ec;
	fs::path sim_dir = work_dir / std::format("sim_batch_{}", survivor_indices.front());
	fs::create_directories(sim_dir, ec);

	// 1. Build a single multiplexed mutated_<mod>.v from prepped.il using `mutate -ctrl mutsel 16 <k>`.
	//    Yosys automatically threads `mutsel` from mutated leaf submodules up through intermediate
	//    modules to `cfg.module_name`. Selecting `w:mutsel %m` (plus `cfg.module_name`) captures
	//    exactly the modules modified by `mutate -ctrl` without touching unrelated huge modules (like RAMs).
	const auto formal_mods = verilog_module_scanner::discover_modules_in_files(cfg.formal_files);
	fs::path mut_v = sim_dir / std::format("mutated_{}.v", cfg.module_name);
	fs::path ys_file = sim_dir / "make_mut_sim.ys";
	{
		std::ofstream sf(ys_file, std::ios::binary | std::ios::trunc);
		sf << std::format("read_rtlil {}\n", prepped_il.string());
		sf << "chformal -remove\n";
		for (const auto &fm : formal_mods) {
			sf << std::format("delete */t:{}\n", fm.module_name);
			sf << std::format("delete */t:{}$*\n", fm.module_name);
			sf << std::format("delete {}\n", fm.module_name);
			sf << std::format("delete {}$*\n", fm.module_name);
		}
		sf << "delete */t:*_props*\n";
		sf << "delete *_props*\n";
		for (size_t k = 0; k < survivor_indices.size(); ++k) {
			const auto &cand = outcomes[survivor_indices[k]].candidate;
			// Insert `-ctrl mutsel 16 <k+1>` right after `mutate `
			std::string cmd_with_ctrl = cand.raw_command;
			if (cmd_with_ctrl.starts_with("mutate ")) {
				cmd_with_ctrl = std::format("mutate -ctrl mutsel 16 {} {}", k + 1, cmd_with_ctrl.substr(7));
			}
			sf << cmd_with_ctrl << "\n";
		}
		// Select only `cfg.module_name` and modules that received a `mutsel` wire (mutated children
		// + intermediate bridges) so unmutated submodules keep their original RTL files (preserving
		// unpacked arrays like `dut.u_regfile.gpr[i]` and avoiding memory_map on huge RAMs).
		std::string select_line = std::format("select {} w:mutsel %m", cfg.module_name);
		sf << select_line << "\n";
		sf << "memory_map\n";
		sf << "techmap t:$bwmux t:$bmux t:$demux t:$lut t:$sop t:$alu t:$fa t:$lcu t:$macc\n";
		sf << select_line << "\n";
		sf << "opt_clean\n";
		sf << std::format("write_verilog -noattr -selected {}\n", mut_v.string());
	}

	std::string yosys_exe = cfg.yosys_bin.empty() ? "yosys" : cfg.yosys_bin;
	std::string ys_cmd = std::format("PATH={} {} -q -s {} 2>&1",
	                                 fs_utils::escape_shell_arg(path_prefix),
	                                 fs_utils::escape_shell_arg(yosys_exe),
	                                 fs_utils::escape_shell_arg(ys_file.string()));
	std::string ys_out;
	{
		scoped_worker_slot slot(cfg.shared_worker_slots, handle);
		if (handle.is_cancelled()) {
			fs::remove_all(sim_dir, ec);
			return;
		}
		ys_out = fs_utils::execute_command_sync(ys_cmd, 60, [&handle]() { return handle.is_cancelled(); });
	}
	if (!fs::is_regular_file(mut_v, ec)) {
		std::string first_err = extract_first_matching_line(ys_out, "ERROR:");
		if (first_err.empty()) {
			first_err = extract_first_matching_line(ys_out, "timed out");
		}
		if (first_err.size() > 200) {
			first_err.resize(200);
		}
		out_skip_reason = first_err.empty()
		                      ? "Yosys write_verilog for multiplexed simulation mutant failed"
		                      : std::format("Yosys write_verilog for multiplexed simulation mutant failed ({})", first_err);
		fs::remove_all(sim_dir, ec);
		return;
	}

	// 2. Rewrite `mutsel` from module port into internal `$value$plusargs("MUTSEL=%d", mutsel)` reg
	//    on the top mutated module (`cfg.module_name`) ONLY — child and intermediate modules keep
	//    their `mutsel` input port driven cleanly by their parent instantiation.
	std::string patched_v;
	{
		std::ifstream ifs(mut_v, std::ios::binary);
		if (ifs) {
			patched_v.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
		}
	}
	patched_v = verilog_formal_mutator::rewrite_mutsel_port_to_plusargs(patched_v, cfg.module_name, "mutsel", 16);

	// 2b. Re-inject declared `parameter` names as untyped stubs on the elaborated mutant module header
	//     so parameterized testbench instantiations (e.g. `cpu_decode #(.RESET_MODE_32(1'b0)) dut`)
	//     compile cleanly against `mut.v` without Verilator `PINNOTFOUND` errors.
	std::map<std::string, std::string> effective_params;
	{
		std::vector<std::string> dut_params;
		std::set<std::string> seen_params;
		auto add_param = [&](const std::string &p) {
			if (!p.empty() && fpga_project_settings::is_valid_verilog_identifier(p) && seen_params.insert(p).second) {
				dut_params.push_back(p);
			}
		};
		for (const auto &rtl_path : cfg.rtl_files) {
			std::ifstream rfs(rtl_path, std::ios::binary);
			if (!rfs) {
				continue;
			}
			std::string rsrc((std::istreambuf_iterator<char>(rfs)), std::istreambuf_iterator<char>());
			for (const auto &p : verilog_formal_mutator::extract_module_parameter_names(rsrc, cfg.module_name)) {
				add_param(p);
			}
			if (!dut_params.empty()) {
				effective_params = verilog_formal_mutator::extract_module_parameter_defaults(rsrc, cfg.module_name);
				break;
			}
		}
		for (const auto &[pk, pv] : cfg.parameters) {
			add_param(pk);
			effective_params[pk] = pv;
		}
		if (!dut_params.empty()) {
			patched_v = verilog_formal_mutator::inject_module_parameters(patched_v, cfg.module_name, dut_params);
		}
	}

	// Discover every module actually emitted into `mut_v` (including escaped `read_slang --keep-hierarchy`
	// names like `\div_mod$cpu.u_div`), and rewrite references to UNMUTATED escaped submodule types
	// (`\regfile_mod$cpu.u_regfile ` -> `regfile_mod `) back to their original RTL module names so
	// Verilator links them against their untouched `.sv` sources.
	std::set<std::string> emitted_mods;
	{
		size_t scan = 0;
		while ((scan = patched_v.find("module ", scan)) != std::string::npos) {
			if (scan == 0 || patched_v[scan - 1] == '\n') {
				size_t ns = scan + 7;
				while (ns < patched_v.size() && patched_v[ns] == ' ') ++ns;
				size_t ne = ns;
				while (ne < patched_v.size() && patched_v[ne] != '(' && patched_v[ne] != ' ' &&
				       patched_v[ne] != '\n' && patched_v[ne] != '\r') {
					++ne;
				}
				if (ne > ns) {
					std::string m = patched_v.substr(ns, ne - ns);
					if (!m.empty() && m.front() == '\\') {
						m.erase(0, 1);
					}
					emitted_mods.insert(std::move(m));
				}
			}
			scan += 7;
		}
	}
	emitted_mods.insert(cfg.module_name);

	auto rtl_discovered = verilog_module_scanner::discover_modules_in_files(cfg.rtl_files);
	std::set<std::string> known_rtl_mods;
	std::set<std::string> replaced_def_files;
	for (const auto &d : rtl_discovered) {
		known_rtl_mods.insert(d.module_name);
		if (emitted_mods.contains(d.module_name)) {
			replaced_def_files.insert(fs::weakly_canonical(d.source_file, ec).string());
			ec.clear();
		}
	}

	// Rewrite `\<rtl_mod>$<hier_path> ` -> `<rtl_mod> ` when `<rtl_mod>$<hier_path>` is not in `emitted_mods`
	{
		size_t pos = 0;
		while ((pos = patched_v.find('\\', pos)) != std::string::npos) {
			size_t end = pos + 1;
			while (end < patched_v.size() && patched_v[end] != ' ' && patched_v[end] != '\t' &&
			       patched_v[end] != '\n' && patched_v[end] != '\r' && patched_v[end] != '(' &&
			       patched_v[end] != ';') {
				++end;
			}
			std::string_view esc = std::string_view(patched_v).substr(pos + 1, end - (pos + 1));
			size_t dollar = esc.find('$');
			if (dollar != std::string_view::npos && dollar > 0) {
				std::string base(esc.substr(0, dollar));
				std::string full(esc);
				if (known_rtl_mods.contains(base) && !emitted_mods.contains(full)) {
					patched_v.replace(pos, end - pos, base);
					pos += base.size();
					continue;
				}
			}
			pos = end;
		}
	}

	synthesize_unpacked_array_aliases(patched_v);

	{
		std::ofstream ofs(mut_v, std::ios::binary | std::ios::trunc);
		ofs << patched_v;
	}

	// 3. Filter testbenches by parameter compatibility; if every primary (e.g. quick-level) TB
	//    is skipped due to a DUT parameter override mismatch (such as multi-parameterization benches),
	//    fall back to other associated testbenches for this module that match the elaborated netlist.
	auto filter_compatible_tbs = [&](std::span<const std::string> raw_tbs) -> std::vector<std::string> {
		if (effective_params.empty()) {
			return std::vector<std::string>(raw_tbs.begin(), raw_tbs.end());
		}
		std::vector<std::string> compat;
		for (const auto &tb_path : raw_tbs) {
			std::error_code tec;
			fs::path tb_canon = fs::weakly_canonical(tb_path, tec);
			const fs::path tb_resolved = tec ? fs::path(tb_path) : tb_canon;
			std::ifstream tfs(tb_resolved, std::ios::binary);
			if (tfs) {
				std::string tb_src((std::istreambuf_iterator<char>(tfs)), std::istreambuf_iterator<char>());
				std::string mismatch = verilog_formal_mutator::check_tb_parameter_mismatch(
				    tb_src, cfg.module_name, effective_params);
				if (!mismatch.empty()) {
					if (!out_skip_reason.empty()) {
						out_skip_reason += "; ";
					}
					out_skip_reason += std::format("Skipped {}: {}",
					                               tb_resolved.filename().string(), mismatch);
					continue;
				}
			}
			compat.push_back(tb_path);
		}
		return compat;
	};

	std::vector<std::string> candidate_tbs = filter_compatible_tbs(cfg.testbench_files);
	if (candidate_tbs.empty() && !cfg.fallback_testbench_files.empty()) {
		candidate_tbs = filter_compatible_tbs(cfg.fallback_testbench_files);
	}
	if (candidate_tbs.empty()) {
		fs::remove_all(sim_dir, ec);
		return;
	}

	//    Order compatible testbenches by historical mutant catch count; when a historical top-killer TB
	//    exists, run it first (fanning out mutants across workers) so we often kill most/all survivors
	//    with a single Verilator compile before fanning out remaining testbenches in parallel.
	bool has_historical_top = false;
	const std::vector<std::string> ordered_tbs = verilog_formal_mutator::prioritize_testbenches(
	    cfg.project_root, cfg.module_name, candidate_tbs, has_historical_top);

	const size_t sim_budget = std::max<size_t>(
	    1, (cfg.max_inner_workers > 0)
	           ? static_cast<size_t>(cfg.max_inner_workers)
	           : std::max<size_t>(static_cast<size_t>(handle.allocated_workers()),
	                              agentlib::background_task_manager::get_instance().worker_slot_budget()));

	std::mutex outcome_mu;
	std::map<std::string, int> run_tb_catches;
	std::atomic<size_t> remaining_uncaught{0};
	for (size_t idx : survivor_indices) {
		if (outcomes[idx].verdict == mutation_verdict::pending) {
			remaining_uncaught.fetch_add(1);
		}
	}
	std::atomic<size_t> tbs_done{0};

	auto screen_one_tb = [&](size_t tb_idx, bool fanout_inner) {
		if (handle.is_cancelled() || remaining_uncaught.load() == 0) {
			return;
		}
		std::error_code lec;
		fs::path tb_dir = sim_dir / std::format("tb_{}", tb_idx);
		fs::path obj_dir = tb_dir / "obj_dir";
		fs::create_directories(tb_dir, lec);

		std::string compile_files;
		for (const auto &src : cfg.rtl_files) {
			fs::path canon = fs::weakly_canonical(src, lec);
			lec.clear();
			if (replaced_def_files.contains(canon.string())) {
				continue; // Replaced by mut_v
			}
			compile_files += " " + fs_utils::escape_shell_arg(canon.string());
		}
		compile_files += " " + fs_utils::escape_shell_arg(mut_v.string());
		fs::path tb_canon = fs::weakly_canonical(ordered_tbs[tb_idx], lec);
		const fs::path tb_resolved = lec ? fs::path(ordered_tbs[tb_idx]) : tb_canon;
		lec.clear();
		compile_files += " " + fs_utils::escape_shell_arg(tb_resolved.string());

		std::string inc_flags;
		if (!cfg.project_root.empty()) {
			inc_flags += " -I" + fs_utils::escape_shell_arg(cfg.project_root);
		}
		fs::path tb_parent = tb_resolved.parent_path();
		if (!tb_parent.empty()) {
			inc_flags += " -I" + fs_utils::escape_shell_arg(tb_parent.string());
		}
		// Add RTL source directories (both DUT hierarchy and all project RTL dirs) via -y and -I so
		// testbenches that instantiate sibling/auxiliary modules outside the DUT hierarchy (e.g.
		// `iq_agu` -> `src/fabric/msg_pipe1.sv` or `dipswitch`) resolve them automatically.
		std::set<std::string> rtl_dirs;
		auto add_search_dir = [&](const fs::path &dir) {
			if (!dir.empty() && rtl_dirs.insert(dir.string()).second) {
				inc_flags += " -y " + fs_utils::escape_shell_arg(dir.string());
				inc_flags += " -I" + fs_utils::escape_shell_arg(dir.string());
			}
		};
		for (const auto &src : cfg.rtl_files) {
			fs::path dir = fs::weakly_canonical(src, lec).parent_path();
			lec.clear();
			add_search_dir(dir);
		}
		for (const auto &d : cfg.rtl_search_dirs) {
			fs::path dir = fs::weakly_canonical(d, lec);
			if (lec) {
				dir = fs::path(d);
				lec.clear();
			}
			add_search_dir(dir);
		}

		const std::string clang_bin = fs_utils::find_executable("clang++");
		auto build_mut_vcmd = [&](bool use_clang) -> std::string {
			std::string compiler_flags;
			if (use_clang) {
				compiler_flags = std::format(
				    "--compiler clang -MAKEFLAGS OPT_FAST=-O2 -MAKEFLAGS OPT_GLOBAL=-O2 "
				    "-MAKEFLAGS {} -MAKEFLAGS {} -CFLAGS {}",
				    fs_utils::escape_shell_arg("CXX=" + clang_bin),
				    fs_utils::escape_shell_arg("LINK=" + clang_bin),
				    fs_utils::escape_shell_arg("-march=native -std=c++20"));
			} else {
				compiler_flags = "-MAKEFLAGS OPT_FAST=-O2 -MAKEFLAGS OPT_GLOBAL=-O2 -CFLAGS -march=native";
			}
			return std::format(
			    "cd {} && PATH={} {} --binary --sv --timing --assert --trace -Wno-fatal -Wno-WIDTH -Wno-UNOPTFLAT -Wno-ENUMVALUE{} "
			    "{} --Mdir {} -o Vmut_tb {} 2>&1",
			    fs_utils::escape_shell_arg(tb_dir.string()),
			    fs_utils::escape_shell_arg(path_prefix),
			    fs_utils::escape_shell_arg(cfg.verilator_bin),
			    inc_flags,
			    compiler_flags,
			    fs_utils::escape_shell_arg(obj_dir.string()),
			    compile_files);
		};
		fs::path sim_bin = obj_dir / "Vmut_tb";
		const bool tried_clang = !clang_bin.empty();
		std::string vout;
		{
			scoped_worker_slot slot(cfg.shared_worker_slots, handle);
			if (handle.is_cancelled() || remaining_uncaught.load() == 0) {
				fs::remove_all(tb_dir, lec);
				return;
			}
			vout = fs_utils::execute_command_sync(
			    build_mut_vcmd(tried_clang), 90, [&handle]() { return handle.is_cancelled(); });
			if (tried_clang && !fs::is_regular_file(sim_bin, lec) && !handle.is_cancelled() &&
			    fs::is_regular_file(obj_dir / "Vmut_tb.mk", lec)) {
				fs::remove_all(obj_dir, lec);
				lec.clear();
				vout = fs_utils::execute_command_sync(
				    build_mut_vcmd(false), 90, [&handle]() { return handle.is_cancelled(); });
			}
		}
		if (!fs::is_regular_file(sim_bin, lec)) {
			std::lock_guard<std::mutex> lk(outcome_mu);
			if (out_skip_reason.empty()) {
				std::string first_err = extract_first_matching_line(vout, "%Error");
				std::string sim_prefix = sim_dir.string() + "/";
				if (size_t p = first_err.find(sim_prefix); p != std::string::npos) {
					first_err.erase(p, sim_prefix.size());
				}
				if (first_err.size() > 240) {
					first_err.resize(240);
				}
				if (!first_err.empty()) {
					out_skip_reason = std::format("Verilator compile skipped for '{}' ({})",
					                              fs::path(ordered_tbs[tb_idx]).filename().string(),
					                              first_err);
				} else {
					out_skip_reason = std::format("Verilator compile skipped for '{}' (port/parameter mismatch with write_verilog)",
					                              fs::path(ordered_tbs[tb_idx]).filename().string());
				}
			}
			fs::remove_all(tb_dir, lec);
			return;
		}

		// Run golden (+MUTSEL=0) and verify baseline passes before trusting mutant failures
		fs::path gold_run_dir = tb_dir / "run_0";
		fs::create_directories(gold_run_dir / "wave", lec);
		std::vector<std::string> tb_readmem_src{tb_resolved.string()};
		verilog_module_scanner::stage_readmem_files(tb_readmem_src, gold_run_dir, cfg.project_root);
		fs::path sim_bin_abs = fs::absolute(sim_bin, lec);
		lec.clear();
		std::string gold_cmd = std::format("cd {} && {} +MUTSEL=0 2>&1",
		                                   fs_utils::escape_shell_arg(gold_run_dir.string()),
		                                   fs_utils::escape_shell_arg(sim_bin_abs.string()));
		std::string gold_raw;
		{
			scoped_worker_slot slot(cfg.shared_worker_slots, handle);
			if (handle.is_cancelled() || remaining_uncaught.load() == 0) {
				fs::remove_all(tb_dir, lec);
				return;
			}
			gold_raw = fs_utils::execute_command_sync(gold_cmd, 30, [&handle]() { return handle.is_cancelled(); });
		}
		if (sim_output_failed(gold_raw)) {
			std::lock_guard<std::mutex> lk(outcome_mu);
			if (out_skip_reason.empty()) {
				std::string first_err = trim_sv_str(gold_raw);
				if (size_t nl = first_err.find('\n'); nl != std::string::npos) {
					first_err = first_err.substr(0, nl);
				}
				if (first_err.size() > 120) {
					first_err.resize(120);
				}
				out_skip_reason = std::format("Golden +MUTSEL=0 failed for '{}' ({}) — skipping TB screening",
				                              fs::path(ordered_tbs[tb_idx]).filename().string(),
				                              first_err);
			}
			fs::remove_all(tb_dir, lec);
			return;
		}
		std::string gold_norm = verilog_formal_mutator::normalize_sim_stdout(gold_raw);
		fs::path gold_vcd_path = find_first_vcd_in_dir(gold_run_dir);
		std::string gold_vcd_bytes = gold_vcd_path.empty() ? "" : read_normalized_vcd_bytes(gold_vcd_path);
		std::string tb_name = fs::path(ordered_tbs[tb_idx]).filename().string();

		auto run_one_mutant = [&](size_t k) {
			size_t out_idx = survivor_indices[k];
			{
				std::lock_guard<std::mutex> lk(outcome_mu);
				if (outcomes[out_idx].verdict != mutation_verdict::pending) {
					return; // Already caught by another testbench
				}
			}
			fs::path rdir = tb_dir / std::format("run_{}", k + 1);
			std::error_code rec;
			fs::create_directories(rdir / "wave", rec);
			verilog_module_scanner::stage_readmem_files(tb_readmem_src, rdir, cfg.project_root);
			std::string rcmd = std::format("cd {} && {} +MUTSEL={} 2>&1",
			                               fs_utils::escape_shell_arg(rdir.string()),
			                               fs_utils::escape_shell_arg(sim_bin_abs.string()),
			                               k + 1);
			std::string rout;
			double dt = 0.0;
			{
				scoped_worker_slot slot(cfg.shared_worker_slots, handle);
				if (handle.is_cancelled()) {
					fs::remove_all(rdir, rec);
					return;
				}
				auto t0 = std::chrono::steady_clock::now();
				rout = fs_utils::execute_command_sync(
				    rcmd, 20, [&handle]() { return handle.is_cancelled(); });
				auto t1 = std::chrono::steady_clock::now();
				dt = std::chrono::duration<double>(t1 - t0).count();
			}

			const bool sim_failed = sim_output_failed(rout);
			mutation_verdict new_verdict = mutation_verdict::pending;
			std::string new_detail;

			if (sim_failed) {
				new_verdict = mutation_verdict::sim_caught_assert;
				new_detail = std::format("Caught by testbench `{}` assertion/failure", tb_name);
			} else {
				bool diff_found = false;
				std::string diff_kind;
				if (!gold_vcd_bytes.empty()) {
					fs::path mvcd = find_first_vcd_in_dir(rdir);
					if (!mvcd.empty() && read_normalized_vcd_bytes(mvcd) != gold_vcd_bytes) {
						diff_found = true;
						diff_kind = "VCD waveform diverged";
					}
				}
				if (!diff_found) {
					std::string mnorm = verilog_formal_mutator::normalize_sim_stdout(rout);
					if (mnorm != gold_norm) {
						diff_found = true;
						diff_kind = "printed stdout diverged";
					}
				}
				if (diff_found) {
					new_verdict = mutation_verdict::sim_caught_diff;
					new_detail =
					    std::format("Testbench `{}` passed, but {} (weak oracle + formal gap)", tb_name, diff_kind);
				}
			}

			{
				std::lock_guard<std::mutex> lk(outcome_mu);
				outcomes[out_idx].elapsed_sec += dt;
				if (new_verdict != mutation_verdict::pending &&
				    outcomes[out_idx].verdict == mutation_verdict::pending) {
					outcomes[out_idx].verdict = new_verdict;
					outcomes[out_idx].detail = std::move(new_detail);
					++run_tb_catches[tb_name];
					if (remaining_uncaught.load() > 0) {
						remaining_uncaught.fetch_sub(1);
					}
				}
			}
			fs::remove_all(rdir, rec);
		};

		if (fanout_inner) {
			std::atomic<size_t> next_k{0};
			const size_t n_workers = std::max<size_t>(1, std::min(sim_budget, survivor_indices.size()));
			std::vector<std::thread> workers;
			workers.reserve(n_workers);
			for (size_t w = 0; w < n_workers; ++w) {
				workers.emplace_back([&]() {
					while (!handle.is_cancelled() && remaining_uncaught.load() > 0) {
						size_t k = next_k.fetch_add(1);
						if (k >= survivor_indices.size()) {
							break;
						}
						run_one_mutant(k);
					}
				});
			}
			for (auto &t : workers) {
				if (t.joinable()) {
					t.join();
				}
			}
		} else {
			for (size_t k = 0; k < survivor_indices.size(); ++k) {
				if (handle.is_cancelled() || remaining_uncaught.load() == 0) {
					break;
				}
				run_one_mutant(k);
			}
		}

		fs::remove_all(tb_dir, lec);
		size_t done = tbs_done.fetch_add(1) + 1;
		if (!cfg.quiet_progress && ordered_tbs.size() > 1) {
			handle.set_stage(std::format("Sim screening {} (TB {}/{}, {} left)",
			                             cfg.module_name, done, ordered_tbs.size(),
			                             remaining_uncaught.load()));
		}
	};

	if (ordered_tbs.size() <= 1 || sim_budget <= 1) {
		for (size_t tb_idx = 0; tb_idx < ordered_tbs.size(); ++tb_idx) {
			if (handle.is_cancelled() || remaining_uncaught.load() == 0) {
				break;
			}
			screen_one_tb(tb_idx, /*fanout_inner=*/true);
		}
	} else {
		size_t start_tb_idx = 0;
		// Run the #1 historical killer testbench first (non-parallel across TBs, fanning out its
		// mutant runs across workers) so we avoid compiling dozens of other TBs when it catches all.
		if (has_historical_top && !handle.is_cancelled() && remaining_uncaught.load() > 0) {
			screen_one_tb(0, /*fanout_inner=*/true);
			start_tb_idx = 1;
		}
		if (start_tb_idx < ordered_tbs.size() && !handle.is_cancelled() && remaining_uncaught.load() > 0) {
			std::atomic<size_t> next_tb{start_tb_idx};
			const size_t rem_tbs = ordered_tbs.size() - start_tb_idx;
			const size_t tb_threads = std::min(rem_tbs, sim_budget);
			std::vector<std::thread> tb_pool;
			tb_pool.reserve(tb_threads);
			for (size_t w = 0; w < tb_threads; ++w) {
				tb_pool.emplace_back([&]() {
					while (!handle.is_cancelled() && remaining_uncaught.load() > 0) {
						size_t tb_idx = next_tb.fetch_add(1);
						if (tb_idx >= ordered_tbs.size()) {
							break;
						}
						screen_one_tb(tb_idx, /*fanout_inner=*/false);
					}
				});
			}
			for (auto &t : tb_pool) {
				if (t.joinable()) {
					t.join();
				}
			}
		}
	}

	if (!run_tb_catches.empty()) {
		verilog_formal_mutator::record_testbench_catches(cfg.project_root, cfg.module_name, run_tb_catches);
	}

	fs::remove_all(sim_dir, ec);
}

// Stage 4: Lazy bounded formal equivalence miter on a single remaining survivor using prepped.il.
void run_equivalence_check_on_survivor(const mutation_run_config &cfg,
                                       const fs::path &prepped_il,
                                       const fs::path &work_dir,
                                       const std::string &path_prefix,
                                       agentlib::background_task_handle &handle,
                                       mutation_outcome &outcome)
{
	fs::path eq_dir = work_dir / std::format("eq_{}", outcome.candidate.id);
	std::error_code ec;
	fs::create_directories(eq_dir, ec);

	const int eq_depth = std::max(1, cfg.formal_depth);
	fs::path sby_file = eq_dir / "eq.sby";
	{
		std::ofstream sf(sby_file, std::ios::binary | std::ios::trunc);
		sf << "[options]\nmode bmc\n";
		sf << std::format("depth {}\n", eq_depth);
		sf << "\n[engines]\n";
		sf << std::format("smtbmc {}\n", cfg.solver);
		sf << "\n[script]\n";
		sf << "read_rtlil prepped.il\n";
		// Strip assert/cover/live/fair cells but preserve $assume cells (cycle-0 reset and
		// legal input environment assumptions from formal/<mod>_props.sv) so mutants that only
		// diverge on unreachable states (e.g. unused enum default: branches) or assume-excluded
		// input combinations are accurately filtered as equivalent.
		sf << "chformal -assert -remove\n";
		sf << "chformal -cover -remove\n";
		sf << "chformal -live -remove\n";
		sf << "chformal -fair -remove\n";
		// Tie uninitialized FF initial states to 0 before copying so gold and mutated copies
		// start in identical power-on state at step 0 (otherwise smtbmc assigns different
		// arbitrary step-0 register values to gold vs. gate and fails even on identical modules).
		sf << "setundef -init -zero\n";
		// Save unmutated hierarchy, flatten gold BEFORE mutating so child submodule mutations
		// only affect the gate copy (not a shallow-copied gold that shares child definitions!).
		sf << "design -save pre_mut\n";
		sf << std::format("hierarchy -top {}\n", cfg.module_name);
		sf << "flatten\n";
		sf << std::format("rename {} {}_gold\n", cfg.module_name, cfg.module_name);
		sf << "design -stash gold_only\n";
		sf << "design -load pre_mut\n";
		sf << outcome.candidate.raw_command << "\n";
		sf << std::format("hierarchy -top {}\n", cfg.module_name);
		sf << "flatten\n";
		sf << std::format("design -copy-from gold_only -as {}_gold {}_gold\n", cfg.module_name, cfg.module_name);
		sf << std::format("miter -equiv -flatten -make_assert -make_outputs {}_gold {} miter\n",
		                  cfg.module_name, cfg.module_name);
		sf << "hierarchy -top miter\n";
		sf << "prep -top miter\n";
		sf << "\n[files]\n";
		sf << prepped_il.string() << "\n";
	}

	std::string cmd = std::format("cd {} && PATH={} {} -f eq.sby 2>&1",
	                              fs_utils::escape_shell_arg(eq_dir.string()),
	                              fs_utils::escape_shell_arg(path_prefix),
	                              fs_utils::escape_shell_arg(cfg.sby_bin));
	std::string out;
	{
		scoped_worker_slot slot(cfg.shared_worker_slots, handle);
		if (handle.is_cancelled()) {
			fs::remove_all(eq_dir, ec);
			return;
		}
		auto t0 = std::chrono::steady_clock::now();
		out = fs_utils::execute_command_sync(
		    cmd, cfg.eq_timeout_sec, [&handle]() { return handle.is_cancelled(); });
		auto t1 = std::chrono::steady_clock::now();
		outcome.elapsed_sec += std::chrono::duration<double>(t1 - t0).count();
	}

	if (out.find("DONE (PASS") != std::string::npos) {
		outcome.verdict = mutation_verdict::equivalent;
		outcome.detail = "Proven output-equivalent to golden RTL (dead/masked logic)";
	} else if (out.find("DONE (FAIL") != std::string::npos) {
		outcome.verdict = mutation_verdict::uncovered;
		outcome.detail = "Confirmed non-equivalent: changes observable module output while all formal assertions pass";
	} else {
		outcome.verdict = mutation_verdict::uncovered_inconclusive;
		outcome.detail = "Survived formal & sim; equivalence miter timed out or was inconclusive";
	}

	fs::remove_all(eq_dir, ec);
}

int verdict_priority(mutation_verdict v) noexcept
{
	switch (v) {
	case mutation_verdict::uncovered:
		return 0; // Top priority: confirmed non-equivalent, uncaught by formal AND sim
	case mutation_verdict::uncovered_inconclusive:
		return 1;
	case mutation_verdict::sim_caught_diff:
		return 2; // Formal gap + weak TB oracle
	case mutation_verdict::sim_caught_assert:
		return 3; // Formal gap, caught by TB assertion
	case mutation_verdict::uncovered_timeout:
		return 4; // Formal timed out (inconclusive; ranked below confirmed gaps)
	default:
		return 99;
	}
}

/*
 * timing_cache_mutex() protects g_timing_cache (in-memory per-project/module EMA of seconds/mutant)
 * and serializes reads/writes to <project_tmp>/verilog_mutation_timing.json.
 * Locking Rules:
 * - Held briefly during cache lookup/update and JSON file load/save; never held during subprocess runs.
 */
std::mutex &timing_cache_mutex()
{
	static std::mutex mtx;
	return mtx;
}

std::unordered_map<std::string, double> &timing_cache_map()
{
	static std::unordered_map<std::string, double> cache;
	return cache;
}

std::unordered_map<std::string, std::map<std::string, int>> &tb_catch_cache_map()
{
	static std::unordered_map<std::string, std::map<std::string, int>> cache;
	return cache;
}

std::string make_timing_key(std::string_view project_root, std::string_view module_name)
{
	return std::format("{}::{}", project_root, module_name);
}

fs::path timing_store_path()
{
	return fs::path(fs_utils::get_project_tmp_dir()) / "verilog_mutation_timing.json";
}

void load_timing_store_locked(std::string_view project_root)
{
	std::error_code ec;
	fs::path p = timing_store_path();
	if (!fs::is_regular_file(p, ec)) {
		return;
	}
	try {
		std::ifstream ifs(p);
		if (!ifs) {
			return;
		}
		nlohmann::json j = nlohmann::json::parse(ifs);
		if (!j.is_object()) {
			return;
		}
		auto &cache = timing_cache_map();
		auto &tb_cache = tb_catch_cache_map();
		for (const auto &[k, v] : j.items()) {
			if (k == "__tb_catches" && v.is_object()) {
				for (const auto &[mod_k, mod_v] : v.items()) {
					if (!mod_v.is_object()) {
						continue;
					}
					std::string full_key = make_timing_key(project_root, mod_k);
					auto &mod_map = tb_cache[full_key];
					for (const auto &[tb_name, cnt_v] : mod_v.items()) {
						if (cnt_v.is_number_integer() && cnt_v.get<int>() > 0 && !mod_map.contains(tb_name)) {
							mod_map[tb_name] = cnt_v.get<int>();
						}
					}
				}
			} else if (v.is_number() && v.get<double>() > 0.0) {
				std::string full_key = make_timing_key(project_root, k);
				if (!cache.contains(full_key)) {
					cache[full_key] = v.get<double>();
				}
			}
		}
	} catch (...) {
	}
}

void save_timing_store_locked(std::string_view project_root)
{
	std::error_code ec;
	fs::path p = timing_store_path();
	fs::create_directories(p.parent_path(), ec);

	nlohmann::json j = nlohmann::json::object();
	if (fs::is_regular_file(p, ec)) {
		try {
			std::ifstream ifs(p);
			nlohmann::json existing = nlohmann::json::parse(ifs);
			if (existing.is_object()) {
				j = std::move(existing);
			}
		} catch (...) {
		}
	}

	std::string prefix = std::format("{}::", project_root);
	for (const auto &[k, v] : timing_cache_map()) {
		if (k.starts_with(prefix) && v > 0.0) {
			j[k.substr(prefix.size())] = v;
		}
	}
	nlohmann::json &tb_root = j["__tb_catches"];
	if (!tb_root.is_object()) {
		tb_root = nlohmann::json::object();
	}
	for (const auto &[k, mod_map] : tb_catch_cache_map()) {
		if (k.starts_with(prefix) && !mod_map.empty()) {
			std::string mod_name = k.substr(prefix.size());
			nlohmann::json &mod_obj = tb_root[mod_name];
			if (!mod_obj.is_object()) {
				mod_obj = nlohmann::json::object();
			}
			for (const auto &[tb_name, cnt] : mod_map) {
				if (cnt > 0) {
					mod_obj[tb_name] = cnt;
				}
			}
		}
	}
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	if (ofs) {
		ofs << j.dump(2) << "\n";
	}
}

} // namespace

std::string mutation_candidate::dedup_key() const
{
	if (!wire_name.empty()) {
		return std::format("{}:{}:{}", source_file, source_line, wire_name);
	}
	return std::format("{}:{}", source_file, source_line);
}

std::string mutation_candidate::human_summary() const
{
	std::string cell_kind = extract_cell_type(cell_name);
	std::string target;
	if (!wire_name.empty()) {
		target = cell_kind.empty()
		             ? std::format("`{}[{}]`", wire_name, wire_bit)
		             : std::format("`{}[{}]` (`{}`)", wire_name, wire_bit, cell_kind);
	} else if (!port_name.empty()) {
		target = cell_kind.empty()
		             ? std::format("port `{}[{}]`", port_name, port_bit)
		             : std::format("`{}` port `{}[{}]`", cell_kind, port_name, port_bit);
	} else {
		target = std::format("`{}`", cell_kind.empty() ? cell_name : cell_kind);
	}

	std::string mode_desc = mode;
	if (mode == "inv") {
		mode_desc = "invert";
	} else if (mode == "const0") {
		mode_desc = "stuck-at-0";
	} else if (mode == "const1") {
		mode_desc = "stuck-at-1";
	} else if (mode == "cnot0") {
		mode_desc = "conditional-invert (0)";
	} else if (mode == "cnot1") {
		mode_desc = "conditional-invert (1)";
	}
	return std::format("{} on {}", mode_desc, target);
}

double module_mutation_report::formal_coverage_pct() const noexcept
{
	if (!has_formal_props) {
		return 0.0;
	}
	const int denom = non_equivalent_count();
	if (denom <= 0) {
		return 100.0;
	}
	return 100.0 * static_cast<double>(formal_caught_count()) / static_cast<double>(denom);
}

double module_mutation_report::combined_coverage_pct() const noexcept
{
	if (!has_formal_props && total_evaluated == 0) {
		return 0.0;
	}
	const int denom = non_equivalent_count();
	if (denom <= 0) {
		return 100.0;
	}
	return 100.0 * static_cast<double>(formal_caught_count() + sim_caught_count()) / static_cast<double>(denom);
}

std::vector<mutation_outcome> module_mutation_report::top_deduplicated_gaps(size_t max_findings) const
{
	std::vector<mutation_outcome> candidates;
	for (const auto &o : outcomes) {
		if (verdict_priority(o.verdict) < 99) {
			candidates.push_back(o);
		}
	}
	std::stable_sort(candidates.begin(), candidates.end(), [](const mutation_outcome &a, const mutation_outcome &b) {
		return verdict_priority(a.verdict) < verdict_priority(b.verdict);
	});

	std::vector<mutation_outcome> result;
	std::set<std::string> seen_keys;
	for (const auto &o : candidates) {
		std::string key = o.candidate.dedup_key();
		if (seen_keys.insert(key).second) {
			result.push_back(o);
			if (max_findings > 0 && result.size() >= max_findings) {
				break;
			}
		}
	}
	return result;
}

std::optional<mutation_candidate> verilog_formal_mutator::parse_mutation_line(std::string_view line,
                                                                              int id,
                                                                              std::string_view project_root)
{
	std::string trimmed = trim_sv_str(line);
	if (!trimmed.starts_with("mutate ")) {
		return std::nullopt;
	}

	auto tokens = tokenize_mutate_line(trimmed);
	if (tokens.size() < 3 || tokens[0] != "mutate") {
		return std::nullopt;
	}

	mutation_candidate cand;
	cand.id = id;
	cand.raw_command = trimmed;

	std::string last_src;
	for (size_t i = 1; i + 1 < tokens.size(); ++i) {
		const std::string &flag = tokens[i];
		const std::string &val = tokens[i + 1];
		if (flag == "-mode") {
			cand.mode = val;
			++i;
		} else if (flag == "-module") {
			cand.module_name = val;
			++i;
		} else if (flag == "-cell") {
			cand.cell_name = val;
			++i;
		} else if (flag == "-port") {
			cand.port_name = val;
			++i;
		} else if (flag == "-portbit") {
			try {
				cand.port_bit = std::stoi(val);
			} catch (...) {
			}
			++i;
		} else if (flag == "-wire") {
			cand.wire_name = val;
			++i;
		} else if (flag == "-wirebit") {
			try {
				cand.wire_bit = std::stoi(val);
			} catch (...) {
			}
			++i;
		} else if (flag == "-src") {
			// Always overwrite so we capture the LAST `-src` (expression site, not port declaration)
			last_src = val;
			++i;
		}
	}

	if (cand.mode.empty() || cand.module_name.empty()) {
		return std::nullopt;
	}

	if (!last_src.empty()) {
		parse_src_tag(last_src, project_root, cand.source_file, cand.source_line);
	}
	return cand;
}

std::string verilog_formal_mutator::rewrite_mutsel_port_to_plusargs(std::string_view verilog_src,
                                                                    std::string_view module_name,
                                                                    std::string_view ctrl_name,
                                                                    int ctrl_width)
{
	std::string out(verilog_src);
	if (module_name.empty() || ctrl_name.empty()) {
		return out;
	}

	// 1. Locate `module [\\]<module_name>\s*(` and strip `ctrl_name` from its port list
	//    whitespace-insensitively (handling multi-line wrapped port lists).
	size_t hdr_pos = std::string::npos;
	size_t open_paren = std::string::npos;
	{
		size_t scan = 0;
		while (scan < out.size()) {
			size_t mpos = out.find("module", scan);
			if (mpos == std::string::npos) {
				break;
			}
			bool word_start = (mpos == 0 || (!std::isalnum(static_cast<unsigned char>(out[mpos - 1])) && out[mpos - 1] != '_'));
			size_t p = mpos + 6;
			if (!word_start || p >= out.size() || !std::isspace(static_cast<unsigned char>(out[p]))) {
				scan = mpos + 6;
				continue;
			}
			while (p < out.size() && std::isspace(static_cast<unsigned char>(out[p]))) {
				++p;
			}
			if (p < out.size() && out[p] == '\\') {
				++p;
			}
			if (out.compare(p, module_name.size(), module_name) == 0) {
				size_t after_name = p + module_name.size();
				size_t q = after_name;
				while (q < out.size() && std::isspace(static_cast<unsigned char>(out[q]))) {
					++q;
				}
				if (q < out.size() && out[q] == '(') {
					hdr_pos = mpos;
					open_paren = q;
					break;
				}
			}
			scan = mpos + 6;
		}
	}
	if (hdr_pos == std::string::npos || open_paren == std::string::npos) {
		// Target module not found in this file — do not fall back to index 0 and corrupt another module.
		return out;
	}

	size_t close_paren = out.find(");", open_paren);
	if (close_paren != std::string::npos) {
		std::string_view ports_sv(out.data() + open_paren + 1, close_paren - (open_paren + 1));
		std::vector<std::string> kept_ports;
		size_t p = 0;
		while (p < ports_sv.size()) {
			size_t comma = ports_sv.find(',', p);
			std::string_view item = (comma == std::string_view::npos) ? ports_sv.substr(p) : ports_sv.substr(p, comma - p);
			std::string trimmed = trim_sv_str(item);
			if (!trimmed.empty() && trimmed != ctrl_name) {
				kept_ports.push_back(std::move(trimmed));
			}
			if (comma == std::string_view::npos) {
				break;
			}
			p = comma + 1;
		}
		std::string rebuilt_ports;
		for (size_t i = 0; i < kept_ports.size(); ++i) {
			if (i > 0) {
				rebuilt_ports += ", ";
			}
			rebuilt_ports += kept_ports[i];
		}
		out.replace(open_paren + 1, close_paren - (open_paren + 1), rebuilt_ports);
	}

	// 2. Replace `input [W-1:0] <ctrl_name>;` (+ optional `wire [W-1:0] <ctrl_name>;`) with internal plusargs reg
	std::string range_str = (ctrl_width > 1) ? std::format("[{}:0] ", ctrl_width - 1) : "";
	std::string input_decl = std::format("  input {}{};", range_str, ctrl_name);
	std::string wire_decl = std::format("  wire {}{};", range_str, ctrl_name);
	std::string replacement = std::format(
	    "  reg {}{};\n"
	    "  initial begin\n"
	    "    {} = 0;\n"
	    "    void'($value$plusargs(\"MUTSEL=%d\", {}));\n"
	    "  end",
	    range_str, ctrl_name, ctrl_name, ctrl_name);

	size_t search_start = hdr_pos;
	size_t mod_end = out.find("endmodule", search_start);
	size_t in_pos = out.find(input_decl, search_start);
	if (in_pos != std::string::npos && (mod_end == std::string::npos || in_pos < mod_end)) {
		size_t replace_len = input_decl.size();
		size_t after_in = in_pos + replace_len;
		if (after_in < out.size() && out[after_in] == '\n') {
			size_t next_line_start = after_in + 1;
			if (out.compare(next_line_start, wire_decl.size(), wire_decl) == 0) {
				replace_len = (next_line_start + wire_decl.size()) - in_pos;
			}
		}
		out.replace(in_pos, replace_len, replacement);
	}
	// Disable Verilator tracing inside the mutated netlist itself so neither `mutsel` nor
	// Yosys's internal mutation-mux helper wires pollute VCD diffs (testbench signals
	// connected to DUT ports remain fully traced). Avoid double-wrapping when called for
	// multiple modules in the same file.
	if (out.find("/* verilator tracing_off */") != std::string::npos) {
		return out;
	}
	return std::format("/* verilator tracing_off */\n{}\n/* verilator tracing_on */\n", out);
}

std::vector<std::string> verilog_formal_mutator::extract_module_parameter_names(std::string_view rtl_src,
                                                                                std::string_view module_name)
{
	std::vector<std::string> params;
	if (rtl_src.empty() || module_name.empty()) {
		return params;
	}

	// 1. Strip // and /* */ comments into spaces so comment tokens never confuse parsing.
	std::string clean;
	clean.reserve(rtl_src.size());
	for (size_t i = 0; i < rtl_src.size(); ++i) {
		if (i + 1 < rtl_src.size() && rtl_src[i] == '/' && rtl_src[i + 1] == '/') {
			while (i < rtl_src.size() && rtl_src[i] != '\n') {
				++i;
			}
			if (i < rtl_src.size()) {
				clean.push_back('\n');
			}
		} else if (i + 1 < rtl_src.size() && rtl_src[i] == '/' && rtl_src[i + 1] == '*') {
			i += 2;
			while (i + 1 < rtl_src.size() && !(rtl_src[i] == '*' && rtl_src[i + 1] == '/')) {
				if (rtl_src[i] == '\n') {
					clean.push_back('\n');
				}
				++i;
			}
			++i;
			clean.push_back(' ');
		} else {
			clean.push_back(rtl_src[i]);
		}
	}

	auto is_ident_char = [](char c) noexcept -> bool {
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	};

	// 2. Locate `module <module_name> #(`
	size_t open_paren = std::string::npos;
	size_t scan = 0;
	while (scan < clean.size()) {
		size_t mpos = clean.find("module", scan);
		if (mpos == std::string::npos) {
			break;
		}
		bool word_start = (mpos == 0 || !is_ident_char(clean[mpos - 1]));
		size_t p = mpos + 6;
		if (!word_start || p >= clean.size() || !std::isspace(static_cast<unsigned char>(clean[p]))) {
			scan = mpos + 6;
			continue;
		}
		while (p < clean.size() && std::isspace(static_cast<unsigned char>(clean[p]))) {
			++p;
		}
		if (clean.compare(p, module_name.size(), module_name) == 0 &&
		    (p + module_name.size() >= clean.size() || !is_ident_char(clean[p + module_name.size()]))) {
			size_t q = p + module_name.size();
			while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
				++q;
			}
			// Skip zero or more SystemVerilog package import clauses before `#(...)`, e.g.:
			//   module lsq_8 import fenrus86_pkg::*; #(parameter int NUM_WB = 3) (...);
			while (q + 6 <= clean.size() && clean.compare(q, 6, "import") == 0 &&
			       (q + 6 == clean.size() || !is_ident_char(clean[q + 6]))) {
				size_t semi = clean.find(';', q + 6);
				if (semi == std::string::npos) {
					break;
				}
				q = semi + 1;
				while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
					++q;
				}
			}
			if (q < clean.size() && clean[q] == '#') {
				++q;
				while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
					++q;
				}
				if (q < clean.size() && clean[q] == '(') {
					open_paren = q;
					break;
				}
			}
		}
		scan = mpos + 6;
	}
	if (open_paren == std::string::npos) {
		return params;
	}

	// 3. Find matching ')' for the parameter list.
	int depth = 0;
	size_t close_paren = std::string::npos;
	for (size_t i = open_paren; i < clean.size(); ++i) {
		if (clean[i] == '(') {
			++depth;
		} else if (clean[i] == ')') {
			--depth;
			if (depth == 0) {
				close_paren = i;
				break;
			}
		}
	}
	if (close_paren == std::string::npos || close_paren <= open_paren + 1) {
		return params;
	}

	// 4. Split `#(...)` body on top-level commas and extract `parameter` names (skipping `localparam`).
	std::string_view body(clean.data() + open_paren + 1, close_paren - (open_paren + 1));
	std::set<std::string> seen;
	bool is_localparam = false;
	size_t item_start = 0;
	int p_depth = 0;
	int b_depth = 0;
	int c_depth = 0;

	auto process_item = [&](std::string_view raw_item) {
		std::string item = trim_sv_str(raw_item);
		if (item.empty()) {
			return;
		}
		auto starts_with_kw = [&](std::string_view kw) -> bool {
			return item.starts_with(kw) &&
			       (item.size() == kw.size() || !is_ident_char(item[kw.size()]));
		};
		if (starts_with_kw("localparam")) {
			is_localparam = true;
			return;
		}
		if (starts_with_kw("parameter")) {
			is_localparam = false;
		}
		if (is_localparam) {
			return;
		}

		// Take LHS before top-level '=' (if present)
		size_t eq_pos = std::string::npos;
		int ld = 0;
		for (size_t k = 0; k < item.size(); ++k) {
			if (item[k] == '(' || item[k] == '[' || item[k] == '{') {
				++ld;
			} else if (item[k] == ')' || item[k] == ']' || item[k] == '}') {
				--ld;
			} else if (item[k] == '=' && ld == 0) {
				eq_pos = k;
				break;
			}
		}
		std::string lhs = trim_sv_str((eq_pos == std::string::npos) ? std::string_view(item) : std::string_view(item).substr(0, eq_pos));
		// Strip trailing unpacked array dimensions like `FOO [0:3]`
		while (!lhs.empty() && lhs.back() == ']') {
			size_t lb = lhs.rfind('[');
			if (lb == std::string::npos) {
				break;
			}
			lhs = trim_sv_str(std::string_view(lhs).substr(0, lb));
		}
		// Extract trailing identifier
		size_t end_id = lhs.size();
		size_t start_id = end_id;
		while (start_id > 0 && is_ident_char(lhs[start_id - 1])) {
			--start_id;
		}
		if (end_id > start_id) {
			std::string pname = lhs.substr(start_id, end_id - start_id);
			if (pname != "parameter" && pname != "type" &&
			    fpga_project_settings::is_valid_verilog_identifier(pname) &&
			    seen.insert(pname).second) {
				params.push_back(std::move(pname));
			}
		}
	};

	for (size_t i = 0; i <= body.size(); ++i) {
		if (i < body.size()) {
			char ch = body[i];
			if (ch == '(') ++p_depth;
			else if (ch == ')') --p_depth;
			else if (ch == '[') ++b_depth;
			else if (ch == ']') --b_depth;
			else if (ch == '{') ++c_depth;
			else if (ch == '}') --c_depth;
		}
		if (i == body.size() || (body[i] == ',' && p_depth == 0 && b_depth == 0 && c_depth == 0)) {
			process_item(body.substr(item_start, i - item_start));
			item_start = i + 1;
		}
	}
	return params;
}

namespace
{

// Strip `//` and `/* ... */` comments from SystemVerilog source text (preserving string literals).
std::string strip_sv_comments(std::string_view src)
{
	std::string clean;
	clean.reserve(src.size());
	bool in_line_comment = false;
	bool in_block_comment = false;
	bool in_string = false;
	for (size_t i = 0; i < src.size(); ++i) {
		char c = src[i];
		char next = (i + 1 < src.size()) ? src[i + 1] : '\0';
		if (in_line_comment) {
			if (c == '\n') {
				in_line_comment = false;
				clean.push_back('\n');
			}
			continue;
		}
		if (in_block_comment) {
			if (c == '*' && next == '/') {
				in_block_comment = false;
				++i;
			}
			continue;
		}
		if (in_string) {
			clean.push_back(c);
			if (c == '\\' && i + 1 < src.size()) {
				clean.push_back(src[++i]);
			} else if (c == '"') {
				in_string = false;
			}
			continue;
		}
		if (c == '/' && next == '/') {
			in_line_comment = true;
			++i;
			continue;
		}
		if (c == '/' && next == '*') {
			in_block_comment = true;
			++i;
			continue;
		}
		if (c == '"') {
			in_string = true;
			clean.push_back(c);
			continue;
		}
		clean.push_back(c);
	}
	return clean;
}

// Parse simple Verilog integer literals (`8`, `32'd8`, `4'h8`, `4'b1000`, `1'b0`, `-4`, `16'sd5`)
// into int64_t so equivalent representations compare equal. Returns std::nullopt for non-literal
// expressions (e.g. `WIDTH / 2`, `pkg::FOO`).
std::optional<int64_t> parse_verilog_int_literal(std::string_view raw)
{
	std::string s = trim_sv_str(raw);
	// Unwrap outer parentheses e.g. `(8)`
	while (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
		int d = 0;
		bool wraps = true;
		for (size_t i = 0; i + 1 < s.size(); ++i) {
			if (s[i] == '(') ++d;
			else if (s[i] == ')') {
				--d;
				if (d == 0) {
					wraps = false;
					break;
				}
			}
		}
		if (!wraps) {
			break;
		}
		s = trim_sv_str(std::string_view(s).substr(1, s.size() - 2));
	}
	if (s.empty()) {
		return std::nullopt;
	}
	// Strip numeric separator underscores
	std::string no_us;
	no_us.reserve(s.size());
	for (char c : s) {
		if (c != '_') {
			no_us.push_back(c);
		}
	}
	if (no_us.empty()) {
		return std::nullopt;
	}

	// Sized literal: `[N]'[sS]?[dDhHbBoO]<digits>`
	if (size_t tick = no_us.find('\''); tick != std::string::npos) {
		for (size_t i = 0; i < tick; ++i) {
			if (!std::isdigit(static_cast<unsigned char>(no_us[i]))) {
				return std::nullopt;
			}
		}
		size_t pos = tick + 1;
		if (pos < no_us.size() && (no_us[pos] == 's' || no_us[pos] == 'S')) {
			++pos;
		}
		if (pos >= no_us.size()) {
			return std::nullopt;
		}
		int base = 0;
		char bch = static_cast<char>(std::tolower(static_cast<unsigned char>(no_us[pos])));
		if (bch == 'd') base = 10;
		else if (bch == 'h') base = 16;
		else if (bch == 'b') base = 2;
		else if (bch == 'o') base = 8;
		else return std::nullopt;
		++pos;
		if (pos >= no_us.size()) {
			return std::nullopt;
		}
		int64_t val = 0;
		for (; pos < no_us.size(); ++pos) {
			char d = static_cast<char>(std::tolower(static_cast<unsigned char>(no_us[pos])));
			int digit = -1;
			if (d >= '0' && d <= '9') digit = d - '0';
			else if (d >= 'a' && d <= 'f') digit = 10 + (d - 'a');
			if (digit < 0 || digit >= base) {
				return std::nullopt;
			}
			val = val * base + digit;
		}
		return val;
	}

	// Plain signed decimal integer
	bool neg = false;
	size_t pos = 0;
	if (no_us[0] == '-') {
		neg = true;
		pos = 1;
	} else if (no_us[0] == '+') {
		pos = 1;
	}
	if (pos >= no_us.size()) {
		return std::nullopt;
	}
	int64_t val = 0;
	for (; pos < no_us.size(); ++pos) {
		if (!std::isdigit(static_cast<unsigned char>(no_us[pos]))) {
			return std::nullopt;
		}
		val = val * 10 + (no_us[pos] - '0');
	}
	return neg ? -val : val;
}

} // namespace

std::map<std::string, std::string> verilog_formal_mutator::extract_module_parameter_defaults(
    std::string_view rtl_src,
    std::string_view module_name)
{
	std::map<std::string, std::string> defaults;
	if (rtl_src.empty() || module_name.empty()) {
		return defaults;
	}
	std::string clean = strip_sv_comments(rtl_src);
	auto is_ident_char = [](char c) noexcept -> bool {
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	};

	size_t open_paren = std::string::npos;
	size_t scan = 0;
	while (scan < clean.size()) {
		size_t mpos = clean.find("module", scan);
		if (mpos == std::string::npos) {
			break;
		}
		bool word_start = (mpos == 0 || !is_ident_char(clean[mpos - 1]));
		size_t p = mpos + 6;
		if (!word_start || p >= clean.size() || !std::isspace(static_cast<unsigned char>(clean[p]))) {
			scan = mpos + 6;
			continue;
		}
		while (p < clean.size() && std::isspace(static_cast<unsigned char>(clean[p]))) {
			++p;
		}
		if (clean.compare(p, module_name.size(), module_name) == 0 &&
		    (p + module_name.size() >= clean.size() || !is_ident_char(clean[p + module_name.size()]))) {
			size_t q = p + module_name.size();
			while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
				++q;
			}
			while (q + 6 <= clean.size() && clean.compare(q, 6, "import") == 0 &&
			       (q + 6 == clean.size() || !is_ident_char(clean[q + 6]))) {
				size_t semi = clean.find(';', q + 6);
				if (semi == std::string::npos) {
					break;
				}
				q = semi + 1;
				while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
					++q;
				}
			}
			if (q < clean.size() && clean[q] == '#') {
				++q;
				while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
					++q;
				}
				if (q < clean.size() && clean[q] == '(') {
					open_paren = q;
					break;
				}
			}
		}
		scan = mpos + 6;
	}
	if (open_paren == std::string::npos) {
		return defaults;
	}

	int depth = 0;
	size_t close_paren = std::string::npos;
	for (size_t i = open_paren; i < clean.size(); ++i) {
		if (clean[i] == '(') ++depth;
		else if (clean[i] == ')') {
			--depth;
			if (depth == 0) {
				close_paren = i;
				break;
			}
		}
	}
	if (close_paren == std::string::npos || close_paren <= open_paren + 1) {
		return defaults;
	}

	std::string_view body(clean.data() + open_paren + 1, close_paren - (open_paren + 1));
	bool is_localparam = false;
	size_t item_start = 0;
	int p_depth = 0;
	int b_depth = 0;
	int c_depth = 0;

	auto process_item = [&](std::string_view raw_item) {
		std::string item = trim_sv_str(raw_item);
		if (item.empty()) {
			return;
		}
		auto starts_with_kw = [&](std::string_view kw) -> bool {
			return item.starts_with(kw) &&
			       (item.size() == kw.size() || !is_ident_char(item[kw.size()]));
		};
		if (starts_with_kw("localparam")) {
			is_localparam = true;
			return;
		}
		if (starts_with_kw("parameter")) {
			is_localparam = false;
		}
		if (is_localparam) {
			return;
		}
		size_t eq_pos = std::string::npos;
		int ld = 0;
		for (size_t k = 0; k < item.size(); ++k) {
			if (item[k] == '(' || item[k] == '[' || item[k] == '{') ++ld;
			else if (item[k] == ')' || item[k] == ']' || item[k] == '}') --ld;
			else if (item[k] == '=' && ld == 0) {
				eq_pos = k;
				break;
			}
		}
		if (eq_pos == std::string::npos) {
			return;
		}
		std::string lhs = trim_sv_str(std::string_view(item).substr(0, eq_pos));
		std::string rhs = trim_sv_str(std::string_view(item).substr(eq_pos + 1));
		while (!lhs.empty() && lhs.back() == ']') {
			size_t lb = lhs.rfind('[');
			if (lb == std::string::npos) break;
			lhs = trim_sv_str(std::string_view(lhs).substr(0, lb));
		}
		size_t end_id = lhs.size();
		size_t start_id = end_id;
		while (start_id > 0 && is_ident_char(lhs[start_id - 1])) {
			--start_id;
		}
		if (end_id > start_id) {
			std::string pname = lhs.substr(start_id, end_id - start_id);
			if (pname != "parameter" && pname != "type" &&
			    fpga_project_settings::is_valid_verilog_identifier(pname) && !rhs.empty()) {
				defaults.emplace(std::move(pname), std::move(rhs));
			}
		}
	};

	for (size_t i = 0; i <= body.size(); ++i) {
		if (i < body.size()) {
			char ch = body[i];
			if (ch == '(') ++p_depth;
			else if (ch == ')') --p_depth;
			else if (ch == '[') ++b_depth;
			else if (ch == ']') --b_depth;
			else if (ch == '{') ++c_depth;
			else if (ch == '}') --c_depth;
		}
		if (i == body.size() || (body[i] == ',' && p_depth == 0 && b_depth == 0 && c_depth == 0)) {
			process_item(body.substr(item_start, i - item_start));
			item_start = i + 1;
		}
	}
	return defaults;
}

std::string verilog_formal_mutator::check_tb_parameter_mismatch(
    std::string_view tb_src,
    std::string_view module_name,
    const std::map<std::string, std::string> &effective_params)
{
	if (tb_src.empty() || module_name.empty() || effective_params.empty()) {
		return "";
	}
	std::string clean = strip_sv_comments(tb_src);
	auto is_ident_char = [](char c) noexcept -> bool {
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	};

	// Collect simple TB-local `localparam` / `parameter` integer constants so overrides like
	// `localparam int N = 8; dut #(.RING_LINES(N)) u_dut (...)` resolve cleanly.
	std::map<std::string, int64_t> tb_consts;
	{
		size_t pos = 0;
		while (pos < clean.size()) {
			size_t nl = clean.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? std::string_view(clean).substr(pos)
			                                                       : std::string_view(clean).substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? clean.size() : (nl + 1);
			if (auto m = ctre::search<R"((?:localparam|parameter)\b[^;=]*\b([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([^;,]+))">(line)) {
				std::string cname = m.get<1>().to_string();
				if (auto iv = parse_verilog_int_literal(m.get<2>().to_view())) {
					tb_consts[cname] = *iv;
				}
			}
		}
	}

	// Find `<module_name> #(...)` instantiations (excluding `module <module_name> #(...)` declarations)
	size_t scan = 0;
	while (scan < clean.size()) {
		size_t pos = clean.find(module_name, scan);
		if (pos == std::string::npos) {
			break;
		}
		scan = pos + module_name.size();
		bool word_start = (pos == 0 || !is_ident_char(clean[pos - 1]));
		bool word_end = (scan >= clean.size() || !is_ident_char(clean[scan]));
		if (!word_start || !word_end) {
			continue;
		}
		// Skip module declarations (`module <module_name> #(...)`)
		size_t prev = pos;
		while (prev > 0 && std::isspace(static_cast<unsigned char>(clean[prev - 1]))) {
			--prev;
		}
		if (prev >= 6 && clean.compare(prev - 6, 6, "module") == 0 &&
		    (prev == 6 || !is_ident_char(clean[prev - 7]))) {
			continue;
		}

		size_t q = scan;
		while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
			++q;
		}
		if (q >= clean.size() || clean[q] != '#') {
			continue;
		}
		++q;
		while (q < clean.size() && std::isspace(static_cast<unsigned char>(clean[q]))) {
			++q;
		}
		if (q >= clean.size() || clean[q] != '(') {
			continue;
		}
		int depth = 0;
		size_t close_p = std::string::npos;
		for (size_t i = q; i < clean.size(); ++i) {
			if (clean[i] == '(') ++depth;
			else if (clean[i] == ')') {
				--depth;
				if (depth == 0) {
					close_p = i;
					break;
				}
			}
		}
		if (close_p == std::string::npos) {
			continue;
		}

		// Parse `.PARAM(expr)` overrides inside `#(...)`
		std::string_view override_body(clean.data() + q + 1, close_p - (q + 1));
		size_t p = 0;
		while (p < override_body.size()) {
			size_t dot = override_body.find('.', p);
			if (dot == std::string_view::npos) {
				break;
			}
			size_t id_s = dot + 1;
			while (id_s < override_body.size() && std::isspace(static_cast<unsigned char>(override_body[id_s]))) {
				++id_s;
			}
			size_t id_e = id_s;
			while (id_e < override_body.size() && is_ident_char(override_body[id_e])) {
				++id_e;
			}
			size_t lp = id_e;
			while (lp < override_body.size() && std::isspace(static_cast<unsigned char>(override_body[lp]))) {
				++lp;
			}
			if (id_e == id_s || lp >= override_body.size() || override_body[lp] != '(') {
				p = dot + 1;
				continue;
			}
			int ed = 0;
			size_t rp = std::string_view::npos;
			for (size_t k = lp; k < override_body.size(); ++k) {
				if (override_body[k] == '(') ++ed;
				else if (override_body[k] == ')') {
					--ed;
					if (ed == 0) {
						rp = k;
						break;
					}
				}
			}
			if (rp == std::string_view::npos) {
				break;
			}
			std::string pname(override_body.substr(id_s, id_e - id_s));
			std::string tb_expr = trim_sv_str(override_body.substr(lp + 1, rp - (lp + 1)));
			p = rp + 1;

			auto it = effective_params.find(pname);
			if (it == effective_params.end() || tb_expr.empty()) {
				continue;
			}

			// Resolve both sides to integer literals when possible; only flag concrete mismatches.
			auto tb_int = parse_verilog_int_literal(tb_expr);
			if (!tb_int.has_value()) {
				if (auto cit = tb_consts.find(tb_expr); cit != tb_consts.end()) {
					tb_int = cit->second;
				}
			}
			auto eff_int = parse_verilog_int_literal(it->second);
			if (tb_int.has_value() && eff_int.has_value() && *tb_int != *eff_int) {
				return std::format(
				    "TB overrides {}={} (mutated netlist elaborated with {}={}; re-run with Parameters={{\"{}\": \"{}\"}})",
				    pname, *tb_int, pname, *eff_int, pname, *tb_int);
			}
		}
	}
	return "";
}

std::string verilog_formal_mutator::inject_module_parameters(std::string_view verilog_src,
                                                             std::string_view module_name,
                                                             std::span<const std::string> param_names)
{
	std::string out(verilog_src);
	if (module_name.empty() || param_names.empty()) {
		return out;
	}

	auto is_ident_char = [](char c) noexcept -> bool {
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	};

	size_t scan = 0;
	while (scan < out.size()) {
		size_t mpos = out.find("module", scan);
		if (mpos == std::string::npos) {
			break;
		}
		bool word_start = (mpos == 0 || !is_ident_char(out[mpos - 1]));
		size_t p = mpos + 6;
		if (!word_start || p >= out.size() || !std::isspace(static_cast<unsigned char>(out[p]))) {
			scan = mpos + 6;
			continue;
		}
		while (p < out.size() && std::isspace(static_cast<unsigned char>(out[p]))) {
			++p;
		}
		if (p < out.size() && out[p] == '\\') {
			++p;
		}
		if (out.compare(p, module_name.size(), module_name) == 0) {
			size_t after_name = p + module_name.size();
			if (after_name < out.size() && is_ident_char(out[after_name])) {
				scan = mpos + 6;
				continue;
			}
			size_t q = after_name;
			while (q < out.size() && std::isspace(static_cast<unsigned char>(out[q]))) {
				++q;
			}
			// Only inject if the module header goes directly to '(' (not already '#(').
			if (q < out.size() && out[q] == '(') {
				std::string param_block = " #(";
				bool first = true;
				for (const auto &pn : param_names) {
					if (!fpga_project_settings::is_valid_verilog_identifier(pn)) {
						continue;
					}
					if (!first) {
						param_block += ", ";
					}
					first = false;
					param_block += std::format("parameter {} = 0", pn);
				}
				param_block += ") ";
				if (!first) {
					out.replace(after_name, q - after_name, param_block);
				}
				return out;
			}
		}
		scan = mpos + 6;
	}
	return out;
}

bool verilog_formal_mutator::classify_formal_sby_output(std::string_view out,
                                                        std::string_view task_label,
                                                        int timeout_sec,
                                                        mutation_verdict &out_verdict,
                                                        std::string &out_detail)
{
	// Check BMC / k-induction prove failure first (assert triggered = caught!)
	if (sby_log_has_fail(out, "bmc") || sby_log_has_fail(out, "prove")) {
		out_verdict = mutation_verdict::formal_caught_assert;
		out_detail = extract_first_matching_line(out, "Assert failed");
		if (out_detail.empty()) {
			out_detail = sby_log_has_fail(out, "prove")
			                 ? "Formal k-induction (prove) assertion failed on mutant"
			                 : "Formal BMC assertion failed on mutant";
		}
		return true;
	}
	// Check Cover failure (coverpoint became unreachable = caught!)
	if (sby_log_has_fail(out, "cover")) {
		out_verdict = mutation_verdict::formal_caught_cover;
		out_detail = extract_first_matching_line(out, "Unreached cover statement");
		if (out_detail.empty()) {
			out_detail = "Formal coverpoint became unreachable on mutant";
		}
		return true;
	}
	// Explicit SBY / command timeout: mark as formal timeout (inconclusive) rather than letting
	// Stage 4 equivalence miter misclassify a CPU-starved timeout as `confirmed non-equiv`.
	if (out.find("Command timed out") != std::string_view::npos ||
	    out.find("DONE (TIMEOUT") != std::string_view::npos) {
		out_verdict = mutation_verdict::uncovered_timeout;
		out_detail = std::format("Formal {} timed out after {}s (inconclusive)", task_label, timeout_sec);
		return true;
	}
	// Never silently misclassify an SBY execution error as a formal survivor!
	if (out.find("DONE (ERROR") != std::string_view::npos || out.find("ERROR: Cell") != std::string_view::npos) {
		out_verdict = mutation_verdict::error;
		out_detail = extract_first_matching_line(out, "ERROR:");
		if (out_detail.empty()) {
			out_detail = "SBY encountered an error applying or verifying this mutant";
		}
		return true;
	}
	return false;
}

std::string verilog_formal_mutator::normalize_sim_stdout(std::string_view raw_stdout)
{
	std::ostringstream oss;
	size_t pos = 0;
	while (pos < raw_stdout.size()) {
		size_t nl = raw_stdout.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos)
		                            ? raw_stdout.substr(pos)
		                            : raw_stdout.substr(pos, nl - pos);
		// Strip volatile simulator preamble / timestamp / VCD path / exit-code lines
		if (line.find("$finish") == std::string_view::npos &&
		    line.find("VCD info:") == std::string_view::npos &&
		    line.find("dumpfile") == std::string_view::npos &&
		    line.find("CPU time") == std::string_view::npos &&
		    line.find("walltime") == std::string_view::npos &&
		    line.find("Verilator:") == std::string_view::npos &&
		    line.find("Process exited with code") == std::string_view::npos) {
			oss << line << "\n";
		}
		if (nl == std::string_view::npos) {
			break;
		}
		pos = nl + 1;
	}
	return oss.str();
}

std::string_view verilog_formal_mutator::verdict_label(mutation_verdict v) noexcept
{
	switch (v) {
	case mutation_verdict::formal_caught_assert:
		return "FORMAL (assert)";
	case mutation_verdict::formal_caught_cover:
		return "FORMAL (cover)";
	case mutation_verdict::sim_caught_assert:
		return "SIM (assert) [formal gap]";
	case mutation_verdict::sim_caught_diff:
		return "SIM (output diff) [formal gap + weak oracle]";
	case mutation_verdict::uncovered:
		return "UNCOVERED (confirmed non-equiv)";
	case mutation_verdict::uncovered_inconclusive:
		return "UNCOVERED (eq inconclusive)";
	case mutation_verdict::uncovered_timeout:
		return "UNCOVERED (formal timeout)";
	case mutation_verdict::equivalent:
		return "EQUIVALENT";
	case mutation_verdict::pending:
		return "PENDING";
	case mutation_verdict::error:
	default:
		return "ERROR";
	}
}

int verilog_formal_mutator::compute_adaptive_mutation_budget(double avg_sec_per_mutant,
                                                             int workers,
                                                             double target_wall_sec,
                                                             int min_muts,
                                                             int max_muts) noexcept
{
	const int lo = std::max(1, min_muts);
	const int hi = std::max(lo, max_muts);
	const int w = std::max(1, workers);
	if (avg_sec_per_mutant <= 0.001 || target_wall_sec <= 0.0) {
		return hi;
	}
	const double est = (target_wall_sec * static_cast<double>(w)) / avg_sec_per_mutant;
	const int rounded = static_cast<int>(std::floor(est));
	return std::clamp(rounded, lo, hi);
}

std::optional<double> verilog_formal_mutator::get_cached_sec_per_mutant(std::string_view project_root,
                                                                        std::string_view module_name)
{
	std::lock_guard<std::mutex> lock(timing_cache_mutex());
	load_timing_store_locked(project_root);
	auto &cache = timing_cache_map();
	if (auto it = cache.find(make_timing_key(project_root, module_name)); it != cache.end()) {
		return it->second;
	}
	return std::nullopt;
}

void verilog_formal_mutator::record_sec_per_mutant(std::string_view project_root,
                                                   std::string_view module_name,
                                                   double observed_sec_per_mutant)
{
	if (observed_sec_per_mutant <= 0.0) {
		return;
	}
	std::lock_guard<std::mutex> lock(timing_cache_mutex());
	load_timing_store_locked(project_root);
	auto &cache = timing_cache_map();
	std::string key = make_timing_key(project_root, module_name);
	if (auto it = cache.find(key); it != cache.end() && it->second > 0.0) {
		// Exponential moving average favoring recent runs while smoothing load spikes
		it->second = 0.6 * observed_sec_per_mutant + 0.4 * it->second;
	} else {
		cache[key] = observed_sec_per_mutant;
	}
	save_timing_store_locked(project_root);
}

std::vector<std::string> verilog_formal_mutator::prioritize_testbenches(
    std::string_view project_root,
    std::string_view module_name,
    std::span<const std::string> testbench_files,
    bool &out_has_historical_top)
{
	out_has_historical_top = false;
	std::vector<std::string> ordered(testbench_files.begin(), testbench_files.end());
	if (ordered.size() <= 1) {
		return ordered;
	}

	std::map<std::string, int> counts;
	{
		std::lock_guard<std::mutex> lock(timing_cache_mutex());
		load_timing_store_locked(project_root);
		auto &tb_cache = tb_catch_cache_map();
		if (auto it = tb_cache.find(make_timing_key(project_root, module_name)); it != tb_cache.end()) {
			counts = it->second;
		}
	}
	if (counts.empty()) {
		return ordered;
	}

	auto score_of = [&](const std::string &tb_path) -> int {
		std::string base = fs::path(tb_path).filename().string();
		auto it = counts.find(base);
		return (it != counts.end()) ? it->second : 0;
	};
	std::stable_sort(ordered.begin(), ordered.end(), [&](const std::string &a, const std::string &b) {
		return score_of(a) > score_of(b);
	});
	out_has_historical_top = (score_of(ordered.front()) > 0);
	return ordered;
}

void verilog_formal_mutator::record_testbench_catches(std::string_view project_root,
                                                      std::string_view module_name,
                                                      const std::map<std::string, int> &tb_catch_counts)
{
	if (tb_catch_counts.empty()) {
		return;
	}
	std::lock_guard<std::mutex> lock(timing_cache_mutex());
	load_timing_store_locked(project_root);
	auto &mod_map = tb_catch_cache_map()[make_timing_key(project_root, module_name)];
	for (const auto &[tb_name, cnt] : tb_catch_counts) {
		if (cnt > 0) {
			mod_map[tb_name] += cnt;
		}
	}
	save_timing_store_locked(project_root);
}

void verilog_formal_mutator::clear_timing_cache_for_test()
{
	std::lock_guard<std::mutex> lock(timing_cache_mutex());
	timing_cache_map().clear();
	tb_catch_cache_map().clear();
	std::error_code ec;
	fs::remove(timing_store_path(), ec);
}

module_mutation_report verilog_formal_mutator::run_module(const mutation_run_config &cfg,
                                                          agentlib::background_task_handle &handle)
{
	auto start_tp = std::chrono::steady_clock::now();
	module_mutation_report report;
	report.module_name = cfg.module_name;
	report.formal_depth = cfg.formal_depth;
	report.per_mutant_timeout_sec = cfg.per_mutant_timeout_sec;
	report.used_prove_fallback = cfg.try_prove_on_survivors;

	report.has_formal_props = !cfg.formal_files.empty();
	const bool can_run_sim = !cfg.skip_sim && !cfg.testbench_files.empty() && !cfg.verilator_bin.empty();
	if (!report.has_formal_props && !can_run_sim) {
		report.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
		return report;
	}

	std::error_code ec;
	fs::path tmp_base = fs::absolute(fs::path(fs_utils::get_project_tmp_dir()) / "sby_mutate", ec);
	ec.clear();
	fs::create_directories(tmp_base, ec);
	static std::atomic<uint64_t> work_seq{0};
	auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
	uint64_t seq = work_seq.fetch_add(1);
	scoped_temp_dir work_guard{tmp_base / std::format("{}_{}_{}_{}", cfg.module_name, ::getpid(), stamp, seq)};
	fs::create_directories(work_guard.path, ec);

	std::string path_prefix = build_path_prefix(cfg);
	const size_t dynamic_budget = std::max<size_t>(
	    1, std::max<size_t>(static_cast<size_t>(handle.allocated_workers()),
	                        agentlib::background_task_manager::get_instance().worker_slot_budget()));
	const size_t workers = (cfg.max_inner_workers > 0)
	                           ? static_cast<size_t>(cfg.max_inner_workers)
	                           : dynamic_budget;

	// Resolve adaptive mutation budget from cached per-module timing (or cold-start pilot batch)
	mutation_run_config effective_cfg = cfg;
	bool need_cold_pilot = false;
	if (cfg.adaptive_budget && !cfg.gaps_mode) {
		if (auto cached_sec = get_cached_sec_per_mutant(cfg.project_root, cfg.module_name)) {
			effective_cfg.max_mutations = compute_adaptive_mutation_budget(
			    *cached_sec, static_cast<int>(workers), cfg.target_wall_sec,
			    cfg.min_mutations, cfg.max_adaptive_mutations);
		} else {
			// Cold-start: generate up to max_adaptive_mutations, then size after first pilot batch
			effective_cfg.max_mutations = std::max(cfg.max_mutations, cfg.max_adaptive_mutations);
			need_cold_pilot = true;
		}
	}

	// Stage 1: Elaborate once into prepped.il and generate mutations
	if (!cfg.quiet_progress) {
		handle.set_stage(std::format("Generating mutations for {}", cfg.module_name));
	}
	fs::path prepped_il;
	std::string gen_err;
	auto candidates = generate_mutations(effective_cfg, work_guard.path, path_prefix, handle, prepped_il, gen_err);
	if (!gen_err.empty()) {
		report.error_message = gen_err;
		report.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
		return report;
	}

	report.total_generated = static_cast<int>(candidates.size());
	if (candidates.empty()) {
		report.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
		return report;
	}

	size_t target_eval_count = candidates.size();
	std::set<std::string> found_gap_keys;
	size_t cursor = 0;

	while (cursor < target_eval_count && !handle.is_cancelled()) {
		size_t batch_size = target_eval_count - cursor;
		if (cfg.gaps_mode) {
			batch_size = std::max<size_t>(workers * 2, 4);
		} else if (need_cold_pilot && cursor == 0) {
			batch_size = std::min<size_t>(std::max<size_t>(workers, 2), 4);
		}
		const size_t batch_end = std::min(target_eval_count, cursor + batch_size);
		const size_t batch_offset = report.outcomes.size();
		for (size_t i = cursor; i < batch_end; ++i) {
			mutation_outcome mo;
			mo.candidate = candidates[i];
			mo.verdict = mutation_verdict::pending;
			report.outcomes.push_back(std::move(mo));
		}

		// Stage 2: Parallel formal screening (sby bmc + cover) on this batch (skipped in sim-only mode)
		const size_t bcount = batch_end - cursor;
		if (report.has_formal_props) {
			std::atomic<size_t> next_i{0};
			const size_t n_threads = std::min(workers, bcount);
			std::atomic<size_t> done_in_batch{0};
			std::vector<std::thread> pool;
			pool.reserve(n_threads);

			for (size_t w = 0; w < n_threads; ++w) {
				pool.emplace_back([&]() {
					while (!handle.is_cancelled()) {
						size_t local_i = next_i.fetch_add(1);
						if (local_i >= bcount) {
							break;
						}
						size_t idx = batch_offset + local_i;
						run_formal_on_mutant(effective_cfg, report.outcomes[idx].candidate, prepped_il, work_guard.path,
						                     path_prefix, handle, report.outcomes[idx]);
						size_t done = done_in_batch.fetch_add(1) + 1;
						if (!cfg.quiet_progress) {
							handle.set_progress(static_cast<int64_t>(cursor + done),
							                    static_cast<int64_t>(target_eval_count),
							                    std::format("Formal screening {} ({}/{})",
							                                cfg.module_name, cursor + done, target_eval_count));
						}
					}
				});
			}
			for (auto &t : pool) {
				if (t.joinable()) {
					t.join();
				}
			}
		}

		// Collect Stage-2 formal survivors in this batch (only genuinely pending, never errors)
		std::vector<size_t> formal_survivors;
		for (size_t idx = batch_offset; idx < report.outcomes.size(); ++idx) {
			if (report.outcomes[idx].verdict == mutation_verdict::pending) {
				formal_survivors.push_back(idx);
			}
		}

		// Stage 3: Compile-once Verilator simulation screening on formal survivors
		if (!formal_survivors.empty() && !handle.is_cancelled()) {
			if (!cfg.quiet_progress) {
				handle.set_stage(std::format("Sim screening {} formal survivors for {}",
				                             formal_survivors.size(), cfg.module_name));
			}
			run_sim_screening_on_survivors(effective_cfg, formal_survivors, report.outcomes, prepped_il,
			                               work_guard.path, path_prefix, handle, report.sim_skip_reason);
		}

		// Collect remaining survivors for Stage 4 (lazy equivalence miter)
		std::vector<size_t> eq_survivors;
		for (size_t idx : formal_survivors) {
			if (report.outcomes[idx].verdict == mutation_verdict::pending) {
				eq_survivors.push_back(idx);
			}
		}

		// Stage 4: Lazy equivalence check on remaining survivors ONLY (skip in sim-only mode to avoid
		// BMC timeouts on large top-level modules without formal harnesses)
		if (!eq_survivors.empty() && !handle.is_cancelled()) {
			if (!report.has_formal_props) {
				for (size_t idx : eq_survivors) {
					report.outcomes[idx].verdict = mutation_verdict::uncovered_inconclusive;
					report.outcomes[idx].detail = "Survived all testbenches (sim-only run; no formal *_props.sv)";
				}
			} else {
				if (!cfg.quiet_progress) {
					handle.set_stage(std::format("Equivalence filtering {} survivors for {}",
					                             eq_survivors.size(), cfg.module_name));
				}
				std::atomic<size_t> next_eq{0};
				const size_t eq_threads = std::min(workers, eq_survivors.size());
				std::vector<std::thread> eq_pool;
				eq_pool.reserve(eq_threads);
				for (size_t w = 0; w < eq_threads; ++w) {
					eq_pool.emplace_back([&]() {
						while (!handle.is_cancelled()) {
							size_t k = next_eq.fetch_add(1);
							if (k >= eq_survivors.size()) {
								break;
							}
							run_equivalence_check_on_survivor(effective_cfg, prepped_il, work_guard.path,
							                                  path_prefix, handle,
							                                  report.outcomes[eq_survivors[k]]);
						}
					});
				}
				for (auto &t : eq_pool) {
					if (t.joinable()) {
						t.join();
					}
				}
			}
		}

		// Tally counts & check early-stop condition for gaps_mode
		for (size_t idx = batch_offset; idx < report.outcomes.size(); ++idx) {
			const auto &o = report.outcomes[idx];
			++report.total_evaluated;
			switch (o.verdict) {
			case mutation_verdict::formal_caught_assert:
				++report.formal_caught_assert;
				break;
			case mutation_verdict::formal_caught_cover:
				++report.formal_caught_cover;
				break;
			case mutation_verdict::sim_caught_assert:
				++report.sim_caught_assert;
				found_gap_keys.insert(o.candidate.dedup_key());
				break;
			case mutation_verdict::sim_caught_diff:
				++report.sim_caught_diff;
				found_gap_keys.insert(o.candidate.dedup_key());
				break;
			case mutation_verdict::uncovered:
				++report.uncovered;
				found_gap_keys.insert(o.candidate.dedup_key());
				break;
			case mutation_verdict::uncovered_inconclusive:
				++report.uncovered_inconclusive;
				found_gap_keys.insert(o.candidate.dedup_key());
				break;
			case mutation_verdict::uncovered_timeout:
				++report.formal_timeouts;
				found_gap_keys.insert(o.candidate.dedup_key());
				break;
			case mutation_verdict::equivalent:
				++report.equivalent;
				break;
			case mutation_verdict::pending:
			case mutation_verdict::error:
				++report.errors;
				break;
			}
		}

		cursor = batch_end;

		// After cold-start pilot batch, dynamically resize remaining evaluation budget
		if (need_cold_pilot) {
			need_cold_pilot = false;
			double pilot_sum = 0.0;
			for (size_t idx = batch_offset; idx < report.outcomes.size(); ++idx) {
				pilot_sum += report.outcomes[idx].elapsed_sec;
			}
			const double pilot_avg = (bcount > 0) ? (pilot_sum / static_cast<double>(bcount)) : 0.0;
			const int adapted = compute_adaptive_mutation_budget(
			    pilot_avg, static_cast<int>(workers), cfg.target_wall_sec,
			    cfg.min_mutations, cfg.max_adaptive_mutations);
			target_eval_count = std::min(candidates.size(), static_cast<size_t>(adapted));
			report.total_generated = static_cast<int>(target_eval_count);
		}

		if (cfg.gaps_mode && cfg.max_findings > 0 &&
		    static_cast<int>(found_gap_keys.size()) >= cfg.max_findings) {
			report.early_stopped = (cursor < target_eval_count);
			break;
		}
	}

	report.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_tp).count();
	if (report.total_evaluated > 0) {
		double sum_mut_sec = 0.0;
		for (const auto &o : report.outcomes) {
			sum_mut_sec += o.elapsed_sec;
		}
		report.avg_sec_per_mutant = sum_mut_sec / static_cast<double>(report.total_evaluated);
		record_sec_per_mutant(cfg.project_root, cfg.module_name, report.avg_sec_per_mutant);
	}
	return report;
}

std::vector<module_mutation_report> verilog_formal_mutator::run_modules(
    std::span<const mutation_run_config> configs,
    agentlib::background_task_handle &handle)
{
	std::vector<module_mutation_report> reports;
	if (configs.empty()) {
		return reports;
	}
	if (configs.size() == 1) {
		reports.push_back(run_module(configs.front(), handle));
		return reports;
	}

	const size_t total_workers = std::max<size_t>(
	    1, std::max<size_t>(static_cast<size_t>(handle.allocated_workers()),
	                        agentlib::background_task_manager::get_instance().worker_slot_budget()));
	if (total_workers <= 1) {
		reports.reserve(configs.size());
		for (size_t i = 0; i < configs.size() && !handle.is_cancelled(); ++i) {
			handle.set_progress(static_cast<int64_t>(i), static_cast<int64_t>(configs.size()),
			                    std::format("Mutation testing {} ({}/{})",
			                                configs[i].module_name, i + 1, configs.size()));
			reports.push_back(run_module(configs[i], handle));
		}
		return reports;
	}

	// Run multiple module pipelines concurrently; all workers dynamically share
	// background_task_manager's process-wide worker-slot pool (capped at `total_workers`)
	// so concurrent tasks never oversubscribe and immediately expand into freed cores.
	const size_t n_mod_threads = std::min(configs.size(), total_workers);
	const size_t inner_cap = std::min<size_t>(
	    total_workers,
	    std::max<size_t>(2, (total_workers * 2 + n_mod_threads - 1) / n_mod_threads));

	std::vector<std::optional<module_mutation_report>> slot_reports(configs.size());
	std::atomic<size_t> next_mod{0};
	std::atomic<size_t> done_mods{0};

	handle.set_progress(0, static_cast<int64_t>(configs.size()),
	                    std::format("Mutation testing {} modules ({} workers)", configs.size(), total_workers));

	std::vector<std::thread> mod_pool;
	mod_pool.reserve(n_mod_threads);
	for (size_t t = 0; t < n_mod_threads; ++t) {
		mod_pool.emplace_back([&]() {
			while (!handle.is_cancelled()) {
				size_t mi = next_mod.fetch_add(1);
				if (mi >= configs.size()) {
					break;
				}
				mutation_run_config mcfg = configs[mi];
				mcfg.shared_worker_slots = nullptr; // Use process-wide dynamic worker-slot pool
				mcfg.max_inner_workers = static_cast<int>(inner_cap);
				mcfg.quiet_progress = true;
				slot_reports[mi] = run_module(mcfg, handle);
				size_t done = done_mods.fetch_add(1) + 1;
				handle.set_progress(static_cast<int64_t>(done), static_cast<int64_t>(configs.size()),
				                    std::format("Completed {} ({}/{})",
				                                configs[mi].module_name, done, configs.size()));
			}
		});
	}
	for (auto &th : mod_pool) {
		if (th.joinable()) {
			th.join();
		}
	}

	reports.reserve(configs.size());
	for (auto &slot : slot_reports) {
		if (slot.has_value()) {
			reports.push_back(std::move(*slot));
		}
	}
	return reports;
}

std::string verilog_formal_mutator::format_overview_markdown(std::span<const module_mutation_report> reports)
{
	std::ostringstream oss;
	oss << "## Formal Mutation Coverage Overview\n\n";
	oss << "| Module | Evaluated | Formal Caught | Sim Caught (Gap) | Uncovered | Equiv | Formal % | Combined % | Time |\n";
	oss << "| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |\n";

	for (const auto &r : reports) {
		if (!r.has_formal_props && r.total_evaluated == 0 && r.error_message.empty()) {
			oss << std::format("| `{}` | 0 | 0 | 0 | - | - | **0.0%** *(no `*_props.sv`)* | 0.0% | {:.1f}s |\n",
			                   r.module_name, r.elapsed_sec);
			continue;
		}
		if (!r.error_message.empty()) {
			oss << std::format("| `{}` | 0 | - | - | - | - | ERROR | ERROR | {:.1f}s |\n",
			                   r.module_name, r.elapsed_sec);
			continue;
		}
		std::string formal_col = r.has_formal_props
		                             ? std::format("**{:.1f}%**", r.formal_coverage_pct())
		                             : std::string("**0.0%** *(no `*_props.sv`)*");
		oss << std::format("| `{}` | {} | {} | {} | {} | {} | {} | {:.1f}% | {:.1f}s |\n",
		                   r.module_name,
		                   r.total_evaluated,
		                   r.formal_caught_count(),
		                   r.sim_caught_count(),
		                   r.uncovered_count(),
		                   r.equivalent,
		                   formal_col,
		                   r.combined_coverage_pct(),
		                   r.elapsed_sec);
	}
	oss << "\n*Run `verilog_formal(module=\"<mod>\", mode=\"gaps\")` for actionable blind spots with RTL snippets, "
	       "or `fs_read_lines(path=\"system://verilog/formal_mutation.md\")` for full per-mutant details.*\n";
	return oss.str();
}

std::string verilog_formal_mutator::format_gaps_markdown(const module_mutation_report &report,
                                                         const std::string &project_root,
                                                         size_t max_findings)
{
	std::ostringstream oss;
	oss << std::format("## Formal Mutation Gaps: `{}`\n\n", report.module_name);

	if (!report.has_formal_props && report.total_evaluated == 0) {
		oss << std::format("- **Formal Coverage**: `0.0%` — no bound `formal/{}_props.sv` found.\n", report.module_name);
		oss << std::format("- **Next Step**: Read `fs_read_lines(path=\"system://verilog/formal_template_props.sv\")`, "
		                   "create `formal/{}_props.sv`, and re-run `verilog_formal(module=\"{}\")`.\n",
		                   report.module_name, report.module_name);
		return oss.str();
	}
	if (!report.error_message.empty()) {
		oss << std::format("- **Error**: {}\n", report.error_message);
		return oss.str();
	}

	if (report.has_formal_props && report.formal_depth > 0) {
		oss << std::format("- **Config**: `mut_bmc` depth={}, timeout={}s{}\n",
		                   report.formal_depth,
		                   report.per_mutant_timeout_sec,
		                   report.used_prove_fallback ? " (+ `prove` fallback)" : "");
	}
	oss << std::format("- **Evaluated**: {} of {} generated mutations{} ({:.1f}s)\n",
	                   report.total_evaluated,
	                   report.total_generated,
	                   report.early_stopped ? " *(early-stopped after reaching target findings)*" : "",
	                   report.elapsed_sec);
	std::string timeout_note = (report.formal_timeouts > 0)
	                               ? std::format(" ({} formal timeout)", report.formal_timeouts)
	                               : std::string{};
	oss << std::format("- **Formal Caught**: {} ({} assert, {} cover) | **Sim Caught (Formal Gap)**: {} | "
	                   "**Uncovered**: {}{} | **Equivalent (Filtered)**: {}\n",
	                   report.formal_caught_count(),
	                   report.formal_caught_assert,
	                   report.formal_caught_cover,
	                   report.sim_caught_count(),
	                   report.uncovered_count(),
	                   timeout_note,
	                   report.equivalent);
	oss << std::format("- **Score**: Formal **{:.1f}%** | Combined **{:.1f}%**\n",
	                   report.formal_coverage_pct(),
	                   report.combined_coverage_pct());
	if (!report.sim_skip_reason.empty()) {
		oss << std::format("- **Note**: {}\n", report.sim_skip_reason);
	}

	auto gaps = report.top_deduplicated_gaps(max_findings);
	if (gaps.empty()) {
		oss << "\n**No uncovered non-equivalent mutations found!** All evaluated non-equivalent mutations were caught by formal properties.\n";
		return oss.str();
	}

	oss << std::format("\n### Top {} Actionable Verification Gaps\n\n", gaps.size());
	for (size_t i = 0; i < gaps.size(); ++i) {
		const auto &g = gaps[i];
		oss << std::format("{}. **`{}:{}`** — {} — `[{}]`\n",
		                   i + 1,
		                   g.candidate.source_file,
		                   g.candidate.source_line,
		                   g.candidate.human_summary(),
		                   verdict_label(g.verdict));
		if (!g.detail.empty()) {
			oss << std::format("   - {}\n", g.detail);
		}
		std::string snip = read_rtl_snippet(g.candidate.source_file, g.candidate.source_line, project_root);
		if (!snip.empty()) {
			oss << "   ```systemverilog\n";
			size_t pos = 0;
			while (pos < snip.size()) {
				size_t nl = snip.find('\n', pos);
				std::string_view l = (nl == std::string::npos) ? std::string_view(snip).substr(pos)
				                                               : std::string_view(snip).substr(pos, nl - pos);
				oss << "   " << l << "\n";
				if (nl == std::string::npos) {
					break;
				}
				pos = nl + 1;
			}
			oss << "   ```\n";
		}
	}
	return oss.str();
}

std::string verilog_formal_mutator::format_full_vfs_report(std::span<const module_mutation_report> reports,
                                                           const std::string &project_root)
{
	std::ostringstream oss;
	oss << format_overview_markdown(reports) << "\n";
	for (const auto &r : reports) {
		oss << format_gaps_markdown(r, project_root, /*max_findings=*/50) << "\n";
		if (!r.outcomes.empty()) {
			oss << std::format("### All Evaluated Mutants (`{}`, {})\n\n", r.module_name, r.outcomes.size());
			oss << "| # | Location | Mutation | Verdict | Time | Detail |\n";
			oss << "| :---: | :--- | :--- | :--- | :---: | :--- |\n";
			for (const auto &o : r.outcomes) {
				std::string loc = o.candidate.source_file.empty()
				                      ? "-"
				                      : std::format("{}:{}", o.candidate.source_file, o.candidate.source_line);
				std::string det = o.detail;
				for (char &c : det) {
					if (c == '\n' || c == '\r' || c == '|') {
						c = ' ';
					}
				}
				if (det.size() > 120) {
					det.resize(117);
					det += "...";
				}
				oss << std::format("| {} | `{}` | {} | `{}` | {:.2f}s | {} |\n",
				                   o.candidate.id,
				                   loc,
				                   o.candidate.human_summary(),
				                   verdict_label(o.verdict),
				                   o.elapsed_sec,
				                   det.empty() ? "-" : det);
			}
			oss << "\n";
		}
	}
	return oss.str();
}

} // namespace verilog
