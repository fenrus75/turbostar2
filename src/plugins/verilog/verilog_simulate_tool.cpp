#include "plugins/verilog/verilog_simulate_tool.h"
#include "plugins/verilog/verilog_coverage_report.h"
#include "plugins/verilog/verilog_design_vfs.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#include "fs_utils.h"
#include "mapped_file.h"
#include <cstring>
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/vcd_compare_tool.h"
#include "plugins/verilog/vcd_parser.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "plugins/verilog/vcd_protocol_analyzer.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include <ctre.hpp>
#include <nlohmann/json.hpp>

namespace tools
{

namespace fs = std::filesystem;

namespace
{

std::string make_tagged_vcd_path(std::string_view vcd_path, std::string_view tag)
{
	fs::path p(vcd_path);
	if (p.extension() == ".vcd") {
		fs::path tagged = p.parent_path() / std::format("{}.{}.vcd", p.stem().string(), tag);
		return tagged.generic_string();
	}
	return std::format("{}.{}.vcd", vcd_path, tag);
}

std::string make_collision_renamed_vcd_path(std::string_view raw_dump_rel, const fs::path &tb_path)
{
	fs::path raw_p(raw_dump_rel);
	std::string tb_stem = tb_path.stem().string();
	if (tb_stem.empty()) {
		tb_stem = "tb";
	}
	fs::path renamed = raw_p.parent_path() / std::format("{}.vcd", tb_stem);
	return renamed.generic_string();
}

std::string suggest_unique_dumpfile_path(std::string_view raw_dump_rel, const fs::path &tb_path)
{
	fs::path raw_p(raw_dump_rel);
	std::string stem = tb_path.stem().string();
	if (stem.starts_with("tb_") && stem.size() > 3) {
		stem = stem.substr(3);
	} else if (stem.ends_with("_tb") && stem.size() > 3) {
		stem = stem.substr(0, stem.size() - 3);
	}
	fs::path suggested = raw_p.parent_path() / std::format("dump_{}.vcd", stem.empty() ? "tb" : stem);
	return suggested.generic_string();
}

enum class testsuite_verdict {
	passed,
	completed_no_assertions,
	failed
};

testsuite_verdict classify_testsuite_output(std::string_view sim_out, bool timed_out, bool has_fatal)
{
	if (timed_out || has_fatal) {
		return testsuite_verdict::failed;
	}

	std::string lower;
	lower.reserve(sim_out.size());
	for (unsigned char c : sim_out) {
		lower.push_back(static_cast<char>(std::tolower(c)));
	}

	// Neutralize benign zero-count summaries such as "0 failed", "0 errors", "failed: 0", "errors=0"
	std::string cleaned;
	cleaned.reserve(lower.size());
	std::string_view rem = lower;
	static constexpr auto zero_fail_re = ctre::search<
		R"(\b(?:(?:0|no|without)\s+(?:fail\w*|error\w*|mismatch\w*)|(?:fail\w*|error\w*|mismatch\w*)\s*[:=]\s*0)\b)">;
	while (auto m = zero_fail_re(rem)) {
		cleaned.append(rem.data(), static_cast<size_t>(m.data() - rem.data()));
		cleaned.push_back(' ');
		rem.remove_prefix(static_cast<size_t>((m.data() - rem.data()) + m.size()));
	}
	cleaned.append(rem);

	// Require structured failure/error indicators rather than bare words like "error" in log messages
	// (e.g. "Testing bus error irq..."). Matches %Error/%Fatal, ERROR:/FAIL:/FAILED:/FAILURE:,
	// non-zero failure/error counts ("3 errors", "1 failed"), mismatch, fatal, or standalone FAIL/FAILED tokens.
	if (ctre::search<R"((?:%error|%fatal|\b(?:error|errors|fail|failed|failure|failures)\s*[:!(\[]|\b[1-9]\d*\s+(?:fail\w*|error\w*|mismatch\w*)\b|\b(?:failed|failure|failures|mismatch|mismatches|fatal)\b|(?:^|\n)\s*(?:fail|error)\b))">(cleaned)) {
		return testsuite_verdict::failed;
	}

	if (ctre::search<R"(\b(?:pass|passed|successfully)\b)">(cleaned)) {
		return testsuite_verdict::passed;
	}

	return testsuite_verdict::completed_no_assertions;
}

struct parsed_assertion_failure {
	bool has_timestamp{false};
	uint64_t timestamp{0};
	std::string file;
	int line{0};
	std::string instance;
	std::string detail;
};

std::vector<parsed_assertion_failure> parse_verilator_assertion_failures(std::string_view sim_out)
{
	std::vector<parsed_assertion_failure> failures;
	std::set<std::pair<std::string, int>> seen;

	size_t pos = 0;
	while (pos < sim_out.size() && failures.size() < 5) {
		size_t nl = sim_out.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos)
			? sim_out.substr(pos)
			: sim_out.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? sim_out.size() : (nl + 1);
		if (!line.empty() && line.back() == '\r') {
			line.remove_suffix(1);
		}
		if (line.find("%Error") == std::string_view::npos && line.find("%Fatal") == std::string_view::npos) {
			continue;
		}

		// Match: [725000] %Error: decode_props.sv:68: Assertion failed in stax_ldax_tb.dut.decode.u_decode_props...
		// or:    %Error: decode_props.sv:68: Assertion failed in ...
		if (auto m = ctre::search<R"(^(?:\[(\d+)\]\s+)?%(?:Error|Fatal):\s*([^:\s]+):(\d+):\s*(.+)$)">(line)) {
			parsed_assertion_failure f;
			if (m.get<1>()) {
				try {
					f.timestamp = std::stoull(m.get<1>().to_string());
					f.has_timestamp = true;
				} catch (...) {}
			}
			f.file = m.get<2>().to_string();
			try {
				f.line = std::stoi(m.get<3>().to_string());
			} catch (...) {
				continue;
			}
			f.detail = m.get<4>().to_string();
			if (auto im = ctre::search<R"(Assertion failed in\s+([^\s:]+))">(f.detail)) {
				f.instance = im.get<1>().to_string();
			}
			if (seen.insert({f.file, f.line}).second) {
				failures.push_back(std::move(f));
			}
		}
	}
	return failures;
}

std::string format_assertion_failure_context(
	std::span<const parsed_assertion_failure> failures,
	const fs::path &root_path,
	std::span<const std::string> all_sources,
	const std::optional<verilog::vcd_clock_info> &clk_info,
	std::string_view timescale)
{
	if (failures.empty()) {
		return "";
	}

	auto resolve_source = [&](std::string_view fname) -> fs::path {
		std::error_code ec;
		fs::path p(fname);
		if (p.is_absolute() && fs::is_regular_file(p, ec)) {
			return p;
		}
		fs::path rel_cand = root_path / p;
		if (fs::is_regular_file(rel_cand, ec)) {
			return rel_cand;
		}
		std::string base = p.filename().string();
		for (const auto &src : all_sources) {
			fs::path sp(src);
			if (sp.filename().string() == base && fs::is_regular_file(sp, ec)) {
				return sp;
			}
		}
		return {};
	};

	std::ostringstream out;
	out << "\n#### Assertion Failure Context\n";
	for (const auto &f : failures) {
		fs::path resolved = resolve_source(f.file);
		std::string display_file = f.file;
		std::string kind_label = "Assertion failed";
		std::string snippet;

		if (!resolved.empty()) {
			std::error_code ec;
			fs::path rel = fs::relative(resolved, root_path, ec);
			if (!ec && !rel.empty()) {
				display_file = rel.generic_string();
			}
			std::string err;
			auto mf = mapped_file::get_cached(resolved.string(), err, /*populate=*/false);
			if (mf && f.line > 0) {
				auto lines = mf->lines();
				if (static_cast<size_t>(f.line) <= lines.size()) {
					std::string_view fail_sv = lines[static_cast<size_t>(f.line) - 1];
					if (ctre::search<R"(\bassume\b)">(fail_sv)) {
						kind_label = "Formal `assume` failed";
					} else if (ctre::search<R"(\bassert\b)">(fail_sv)) {
						kind_label = "`assert` failed";
					}
					int s_ln = std::max(1, f.line - 2);
					int e_ln = std::min(static_cast<int>(lines.size()), f.line + 2);
					std::ostringstream snip;
					for (int ln = s_ln; ln <= e_ln; ++ln) {
						snip << std::format("{} {:>4}: {}\n",
						                    (ln == f.line ? "-->" : "   "),
						                    ln,
						                    lines[static_cast<size_t>(ln) - 1]);
					}
					snippet = snip.str();
				}
			}
		}

		std::string time_str;
		if (f.has_timestamp) {
			if (clk_info && clk_info->period > 0) {
				uint64_t tick = (f.timestamp >= clk_info->first_edge_time)
					? ((f.timestamp - clk_info->first_edge_time) / clk_info->period)
					: 0;
				time_str = std::format(" at **Tick {}** (`{} {}`)",
				                       tick, f.timestamp, timescale.empty() ? "ticks" : timescale);
			} else {
				time_str = std::format(" at time `{}`", f.timestamp);
			}
		}

		out << std::format("- **{}** at `{}:{}`{}{}\n",
		                   kind_label,
		                   display_file,
		                   f.line,
		                   f.instance.empty() ? "" : std::format(" in `{}`", f.instance),
		                   time_str);
		if (!snippet.empty()) {
			out << "```systemverilog\n" << snippet << "```\n";
		}
	}
	return out.str();
}

struct tb_run_plan {
	std::string tb_file;
	std::string display_tb;
	std::string level{"quick"};
	std::vector<std::string> matched_modules;
	std::string raw_dump_rel;
	std::string effective_dump_rel;
	bool has_collision{false};
	std::vector<std::string> colliding_tbs;
};

struct tb_run_outcome {
	std::string display_tb;
	std::string top_mod;
	std::string level;
	std::vector<std::string> matched_modules;
	std::string effective_dump_rel;
	bool has_collision{false};
	bool compile_failed{false};
	bool timed_out{false};
	bool has_fatal{false};
	bool suite_passed{false};
	bool suite_failed{false};
	bool completed_no_assertions{false};
	bool gate_skipped{false};
	std::string compare_status;
	std::string section_markdown;
	fs::path cov_dat_path;
};

struct tb_compile_result {
	std::string top_mod;
	std::vector<std::string> all_sources;
	fs::path mdir;
	fs::path sim_bin;
	bool compile_failed{false};
	bool cache_hit{false};
	bool joined_in_flight{false};
	std::string error_markdown;
};

struct gate_synth_artifacts {
	fs::path netlist_v;
	fs::path synth_json;
	std::vector<std::string> sim_rtl_sources;      // gate_netlist.v + all non-dut_mod RTL files (siblings + BRAMs)
	std::vector<std::string> always_include_files; // gate_netlist.v + preserved behavioral $mem_v2 .sv files
	std::string synth_model_label;
	std::string error;
};

// Synthesize `dut_mod` via Yosys into a Verilator-compatible LUT4/DFF (or generic AND/OR/XOR/MUX)
// Verilog netlist while preserving hierarchy and keeping large $mem_v2 BRAM modules behavioral.
gate_synth_artifacts synthesize_gate_netlist_for_toggles(
	const fs::path &root_path,
	const std::string &dut_mod,
	const std::vector<std::string> &rtl_files,
	const verilog::fpga_target_config &fpga_cfg,
	int timeout_sec,
	std::function<bool()> is_cancelled)
{
	gate_synth_artifacts art;
	std::string yosys_bin = fs_utils::find_executable("yosys");
	if (yosys_bin.empty()) {
		art.error = "yosys executable not found on PATH (required for gate_toggles=true)";
		return art;
	}

	fs::path gate_dir = fs::path(fs_utils::get_project_tmp_dir()) / std::format("gate_toggles_{}", dut_mod);
	std::error_code ec;
	fs::create_directories(gate_dir, ec);
	art.netlist_v = gate_dir / "gate_netlist.v";
	art.synth_json = gate_dir / "gate_synth.json";
	fs::remove(art.netlist_v, ec);
	fs::remove(art.synth_json, ec);

	const bool use_std_gates = (fpga_cfg.target == "generic");
	art.synth_model_label = use_std_gates ? "AND/OR/XOR/MUX gates" : "LUT4/DFF";
	std::string abc_pass = use_std_gates ? "abc -g AND,OR,XOR,MUX" : "abc -lut 4";

	// Build source file list for Yosys (inside -p script, which is shell-escaped as a whole;
	if (!verilog::fpga_project_settings::is_valid_verilog_identifier(dut_mod)) {
		art.error = std::format("Invalid Verilog module identifier '{}' for gate-level synthesis.", dut_mod);
		return art;
	}

	std::string src_args;
	for (const auto &f : rtl_files) {
		std::string quoted_f;
		std::string qerr;
		if (!verilog::fpga_project_settings::quote_yosys_path(f, quoted_f, qerr)) {
			art.error = std::format("Invalid RTL path for Yosys gate-level synthesis: {}", qerr);
			return art;
		}
		if (!src_args.empty()) src_args += " ";
		src_args += quoted_f;
	}

	std::string quoted_synth_json;
	std::string quoted_netlist_v;
	std::string qerr;
	if (!verilog::fpga_project_settings::quote_yosys_path(art.synth_json.string(), quoted_synth_json, qerr) ||
	    !verilog::fpga_project_settings::quote_yosys_path(art.netlist_v.string(), quoted_netlist_v, qerr)) {
		art.error = std::format("Invalid output path for Yosys gate-level synthesis: {}", qerr);
		return art;
	}

	// Probe whether yosys supports `read_slang` (built-in in Yosys 0.72+ or via loadable plugin)
	const auto slang_mode = verilog::fpga_project_settings::yosys_detect_slang_mode(yosys_bin);
	const bool has_slang = (slang_mode != verilog::yosys_slang_mode::none);
	const std::string_view slang_prefix =
	    (slang_mode == verilog::yosys_slang_mode::plugin) ? "plugin -i slang; " : "";

	std::string read_pass = has_slang
	                            ? std::format("{}read_slang --keep-hierarchy --top {} {}", slang_prefix, dut_mod, src_args)
	                            : std::format("read_verilog -sv {}", src_args);

	std::string script = std::format(
	    "{}; hierarchy -check -top {}; proc; opt; fsm; opt; memory -nomap; opt; wreduce; techmap; opt; {}; opt_clean; "
	    "write_json {}; delete t:$mem_v2 %m; write_verilog -noattr {}",
	    read_pass,
	    dut_mod,
	    abc_pass,
	    quoted_synth_json,
	    quoted_netlist_v);

	std::string y_cmd = std::format("cd {} && {} -q -p {} 2>&1",
	                                fs_utils::escape_shell_arg(root_path.string()),
	                                fs_utils::escape_shell_arg(yosys_bin),
	                                fs_utils::escape_shell_arg(script));
	std::string y_out = fs_utils::execute_command_sync(y_cmd, timeout_sec, std::move(is_cancelled));
	if (!fs::is_regular_file(art.netlist_v, ec) || !fs::is_regular_file(art.synth_json, ec)) {
		art.error = std::format("Yosys gate-level synthesis failed for `{}`:\n{}", dut_mod, y_out);
		return art;
	}

	// Find any modules deleted by `delete t:$mem_v2 %m` (large BRAMs/memories), rewrite their
	// `--keep-hierarchy` `\foo$hier ` references in gate_netlist.v back to `foo `, and include their original .sv files.
	std::vector<std::pair<std::string, std::string>> deleted_mem_mods; // (raw_mod_name, canonical_mod_name)
	{
		std::ifstream jin(art.synth_json, std::ios::binary);
		nlohmann::json j;
		if (jin.is_open()) {
			try {
				jin >> j;
			} catch (...) {}
		}
		if (j.is_object() && j.contains("modules") && j["modules"].is_object()) {
			for (const auto &[mname, mobj] : j["modules"].items()) {
				if (!mobj.is_object() || !mobj.contains("cells") || !mobj["cells"].is_object()) continue;
				bool has_mem = false;
				for (const auto &[_, cobj] : mobj["cells"].items()) {
					if (cobj.is_object() && cobj.value("type", "") == "$mem_v2") {
						has_mem = true;
						break;
					}
				}
				if (has_mem) {
					std::string canon = mname;
					if (!canon.empty() && canon.front() == '\\') canon.erase(0, 1);
					if (size_t pos = canon.find('$'); pos != std::string::npos) canon.resize(pos);
					deleted_mem_mods.emplace_back(mname, canon);
				}
			}
		}
	}

	art.sim_rtl_sources.push_back(art.netlist_v.string());
	art.always_include_files.push_back(art.netlist_v.string());

	// Post-process Yosys-generated gate_netlist.v:
	// 1. Prepend lint_off directives for Yosys LUT shift-expression codegen (`16'hxxxx >> {a,b,c,d}`)
	//    and unconnected submodule output pins (`PINMISSING`).
	// 2. Rewrite any deleted `$mem_v2` module `\mod$hier ` references back to `mod `.
	{
		std::ifstream vin(art.netlist_v, std::ios::binary);
		std::ostringstream vss;
		vss << vin.rdbuf();
		std::string vtext = vss.str();
		vin.close();

		std::set<std::string> needed_canon_mods;
		for (const auto &[raw_m, canon_m] : deleted_mem_mods) {
			needed_canon_mods.insert(canon_m);
			std::string escaped = (raw_m.starts_with('\\') ? raw_m : ("\\" + raw_m)) + " ";
			std::string repl = canon_m + " ";
			size_t pos = 0;
			while ((pos = vtext.find(escaped, pos)) != std::string::npos) {
				vtext.replace(pos, escaped.size(), repl);
				pos += repl.size();
			}
		}

		std::ofstream vout(art.netlist_v, std::ios::binary | std::ios::trunc);
		vout << "/* verilator lint_off WIDTHTRUNC */\n"
		     << "/* verilator lint_off WIDTHEXPAND */\n"
		     << "/* verilator lint_off UNUSED */\n"
		     << "/* verilator lint_off UNOPTFLAT */\n"
		     << "/* verilator lint_off IMPLICIT */\n"
		     << "/* verilator lint_off PINMISSING */\n"
		     << vtext;
		vout.close();

		// Include all non-dut_mod RTL files so both sibling modules instantiated by the testbench
		// (e.g. `dipswitch` alongside `cpu`) and preserved behavioral `$mem_v2` modules
		// (e.g. `regfile_mod`, `ram`) are available to Verilator without colliding with `dut_mod`.
		auto disc_mods = verilog::verilog_module_scanner::discover_modules_in_files(rtl_files);
		std::set<std::string> dut_files;
		std::set<std::string> mem_files;
		for (const auto &dm : disc_mods) {
			fs::path cf = fs::weakly_canonical(dm.source_file, ec);
			std::string cf_str = ec ? dm.source_file : cf.string();
			ec.clear();
			if (dm.module_name == dut_mod) {
				dut_files.insert(cf_str);
			}
			if (needed_canon_mods.contains(dm.module_name)) {
				mem_files.insert(cf_str);
			}
		}
		std::set<std::string> added_sim;
		std::set<std::string> added_always;
		for (const auto &f : rtl_files) {
			fs::path cf = fs::weakly_canonical(f, ec);
			std::string cf_str = ec ? f : cf.string();
			ec.clear();
			if (dut_files.contains(cf_str)) {
				continue;
			}
			if (added_sim.insert(cf_str).second) {
				art.sim_rtl_sources.push_back(f);
			}
			if (mem_files.contains(cf_str) && added_always.insert(cf_str).second) {
				art.always_include_files.push_back(f);
			}
		}
	}

	return art;
}

tb_compile_result compile_single_testbench(
	const fs::path &root_path,
	const std::string &project_root,
	const std::vector<std::string> &rtl_files,
	const std::vector<std::string> &formal_files,
	const tb_run_plan &plan,
	const std::string &override_top_mod,
	size_t plan_idx,
	size_t build_jobs,
	bool enable_coverage,
	const std::vector<std::string> &always_include_files = {},
	std::function<bool()> is_cancelled = {})
{
	tb_compile_result res;

	// 1. Discover top-level testbench module name if not specified
	std::string top_mod = override_top_mod;
	if (top_mod.empty()) {
		std::vector<std::string> single_tb = {plan.tb_file};
		auto tb_mods = verilog::verilog_module_scanner::discover_modules_in_files(single_tb);
		if (tb_mods.empty()) {
			res.compile_failed = true;
			res.error_markdown = std::format("Error: Could not find a `module <name>` declaration in testbench `{}`.", plan.display_tb);
			return res;
		}
		top_mod = tb_mods.front().module_name;
	}
	res.top_mod = top_mod;

	// 2. Scope RTL + formal files to this testbench's transitive hierarchy (with full-set fallback)
	verilog::sim_compile_request req;
	req.root_path = root_path;
	req.project_root = project_root;
	req.display_tb = plan.display_tb;
	req.top_mod = top_mod;
	req.all_sources = verilog::verilog_sim_build_cache::collect_tb_sources(plan.tb_file, rtl_files, formal_files);
	if (!always_include_files.empty()) {
		std::error_code ec;
		std::set<std::string> present;
		for (const auto &s : req.all_sources) {
			fs::path cs = fs::weakly_canonical(s, ec);
			present.insert(ec ? s : cs.string());
			ec.clear();
		}
		for (const auto &extra : always_include_files) {
			fs::path ce = fs::weakly_canonical(extra, ec);
			std::string ce_str = ec ? extra : ce.string();
			ec.clear();
			if (present.insert(ce_str).second) {
				req.all_sources.push_back(extra);
			}
		}
	}
	req.has_formal = !formal_files.empty();
	req.enable_coverage = enable_coverage;
	req.mdir = verilog::verilog_sim_build_cache::compute_mdir_path(
		root_path, plan.display_tb, top_mod, plan_idx, enable_coverage, req.has_formal);
	req.sim_bin = req.mdir / std::format("V{}", top_mod);
	req.build_jobs = build_jobs;

	// 3. Reuse cached binary, join an identical in-flight AOT pre-compile, or compile fresh
	verilog::sim_compile_result cached = verilog::verilog_sim_build_cache::get_instance().compile_or_join(req, std::move(is_cancelled));
	res.all_sources = std::move(cached.all_sources);
	res.mdir = std::move(cached.mdir);
	res.sim_bin = std::move(cached.sim_bin);
	res.compile_failed = cached.compile_failed;
	res.cache_hit = cached.cache_hit;
	res.joined_in_flight = cached.joined_in_flight;
	res.error_markdown = std::move(cached.error_markdown);
	return res;
}

tb_run_outcome run_compiled_testbench(
	agentlib::tool_context &ctx,
	const fs::path &root_path,
	const std::string &project_root,
	const std::vector<std::string> &/*rtl_files*/,
	const tb_run_plan &plan,
	const tb_compile_result &compiled,
	int timeout_sec,
	bool enable_coverage,
	std::span<const std::string> plusargs,
	std::function<bool()> is_cancelled)
{
	tb_run_outcome out;
	out.display_tb = plan.display_tb;
	out.top_mod = compiled.top_mod;
	out.level = plan.level;
	out.matched_modules = plan.matched_modules;
	out.effective_dump_rel = plan.effective_dump_rel;
	out.has_collision = plan.has_collision;

	if (compiled.compile_failed) {
		out.compile_failed = true;
		out.suite_failed = true;
		out.section_markdown = compiled.error_markdown;
		return out;
	}

	const std::string &top_mod = compiled.top_mod;
	const std::vector<std::string> &all_sources = compiled.all_sources;
	const fs::path &sim_bin = compiled.sim_bin;
	std::error_code ec;

	// 3. Stage any $readmemh / $readmemb initialization files into project_root
	std::vector<std::string> staged_files = verilog::verilog_module_scanner::stage_readmem_files(all_sources, root_path, root_path);

	// 4. Validate VCD output path(s) if the testbench declares a VCD dump
	bool expects_vcd = !plan.effective_dump_rel.empty();
	fs::path raw_vcd_full_path = expects_vcd ? (root_path / plan.raw_dump_rel) : fs::path();
	fs::path vcd_full_path = expects_vcd ? (root_path / plan.effective_dump_rel) : fs::path();

	if (expects_vcd) {
		std::string canonical_vcd;
		std::string vcd_access_err;
		if (!ctx.fs_security.validate_access(vcd_full_path.string(), agentlib::access_type::write, canonical_vcd, vcd_access_err)) {
			out.compile_failed = true;
			out.suite_failed = true;
			out.section_markdown = std::format("Error validating VCD output path `{}`: {}", plan.effective_dump_rel, vcd_access_err);
			return out;
		}
		if (vcd_full_path.has_parent_path()) {
			fs::create_directories(vcd_full_path.parent_path(), ec);
		}
		if (raw_vcd_full_path.has_parent_path()) {
			fs::create_directories(raw_vcd_full_path.parent_path(), ec);
		}
	}

	// 6. Preserve any existing waveform at effective_dump_rel as <stem>.previous.vcd before running
	const std::string &dump_rel = plan.effective_dump_rel;
	std::string prev_rel = expects_vcd ? make_tagged_vcd_path(dump_rel, "previous") : "";
	std::string lastpass_rel = expects_vcd ? make_tagged_vcd_path(dump_rel, "lastpass") : "";
	fs::path vcd_prev_full_path = expects_vcd ? (root_path / prev_rel) : fs::path();
	fs::path vcd_lastpass_full_path = expects_vcd ? (root_path / lastpass_rel) : fs::path();

	bool saved_previous = false;
	if (expects_vcd && fs::exists(vcd_full_path, ec) && fs::is_regular_file(vcd_full_path, ec)) {
		std::string canon_prev;
		std::string prev_err;
		if (ctx.fs_security.validate_access(vcd_prev_full_path.string(), agentlib::access_type::write, canon_prev, prev_err)) {
			fs::rename(vcd_full_path, vcd_prev_full_path, ec);
			if (ec) {
				ec.clear();
				fs::copy_file(vcd_full_path, vcd_prev_full_path, fs::copy_options::overwrite_existing, ec);
				if (!ec) {
					fs::remove(vcd_full_path, ec);
					ec.clear();
				}
			}
			saved_previous = !ec && fs::exists(vcd_prev_full_path, ec);
		}
	}

	// If raw_vcd_full_path != vcd_full_path (due to collision renaming) and raw_vcd_full_path exists on disk,
	// stash it temporarily so the simulation binary produces a clean raw file without clobbering unrelated files.
	fs::path raw_stash_path;
	bool stashed_raw = false;
	if (expects_vcd && plan.has_collision && raw_vcd_full_path != vcd_full_path && fs::exists(raw_vcd_full_path, ec)) {
		raw_stash_path = raw_vcd_full_path.string() + ".stash_tmp";
		fs::rename(raw_vcd_full_path, raw_stash_path, ec);
		stashed_raw = !ec;
		ec.clear();
	}

	// 7. Run the compiled simulation binary from project_root
	auto pre_sim_time = (expects_vcd && fs::exists(raw_vcd_full_path, ec))
		? std::optional<fs::file_time_type>(fs::last_write_time(raw_vcd_full_path, ec))
		: std::nullopt;

	fs::path cov_dat_file;
	std::string cov_arg;
	if (enable_coverage) {
		cov_dat_file = compiled.mdir / "coverage.dat";
		if (fs::exists(cov_dat_file, ec)) {
			fs::remove(cov_dat_file, ec);
			ec.clear();
		}
		cov_arg = " " + fs_utils::escape_shell_arg(std::format("+verilator+coverage+file+{}", cov_dat_file.string()));
	}

	std::string extra_plusargs;
	for (const auto &pa : plusargs) {
		extra_plusargs += " " + fs_utils::escape_shell_arg(pa);
	}

	std::string run_cmd = std::format(
		"cd {} && {}{}{} 2>&1",
		fs_utils::escape_shell_arg(project_root),
		fs_utils::escape_shell_arg(sim_bin.string()),
		cov_arg,
		extra_plusargs
	);
	std::string sim_out = fs_utils::execute_command_sync(run_cmd, timeout_sec, std::move(is_cancelled));
	if (enable_coverage && fs::is_regular_file(cov_dat_file, ec)) {
		out.cov_dat_path = cov_dat_file;
	}
	ec.clear();

	// If collision renaming is active, move newly generated raw_vcd_full_path -> vcd_full_path
	bool raw_exists = expects_vcd && fs::exists(raw_vcd_full_path, ec) && fs::is_regular_file(raw_vcd_full_path, ec);
	bool raw_updated = raw_exists && (!pre_sim_time.has_value() || fs::last_write_time(raw_vcd_full_path, ec) >= *pre_sim_time);
	if (expects_vcd && plan.has_collision && raw_vcd_full_path != vcd_full_path && raw_updated) {
		fs::rename(raw_vcd_full_path, vcd_full_path, ec);
		if (ec) {
			ec.clear();
			fs::copy_file(raw_vcd_full_path, vcd_full_path, fs::copy_options::overwrite_existing, ec);
			fs::remove(raw_vcd_full_path, ec);
			ec.clear();
		}
	}
	if (stashed_raw && fs::exists(raw_stash_path, ec)) {
		fs::rename(raw_stash_path, raw_vcd_full_path, ec);
		ec.clear();
	}

	out.timed_out = sim_out.find("Command timed out") != std::string::npos;
	out.has_fatal = sim_out.find("%Error") != std::string::npos || sim_out.find("%Fatal") != std::string::npos;
	auto verdict = classify_testsuite_output(sim_out, out.timed_out, out.has_fatal);
	out.suite_passed = (verdict == testsuite_verdict::passed);
	out.suite_failed = (verdict == testsuite_verdict::failed);
	out.completed_no_assertions = (verdict == testsuite_verdict::completed_no_assertions);

	std::string status_banner;
	if (out.timed_out) {
		status_banner = "TIMED OUT";
	} else if (out.has_fatal) {
		status_banner = "Completed with `%Error`/`%Fatal`";
	} else if (out.suite_failed) {
		status_banner = "FAIL (Assertion/Check Failed)";
	} else if (out.suite_passed) {
		status_banner = "PASS (SUCCESS)";
	} else {
		status_banner = "INFO (Completed cleanly, no PASS/FAIL assertions)";
	}

	std::ostringstream ss;
	ss << std::format("### Verilog Simulation: `{}` (`{}`)\n\n", plan.display_tb, top_mod);
	ss << std::format("- **Status**: {}\n", status_banner);
	if (!plan.matched_modules.empty()) {
		std::string mods_str;
		for (size_t i = 0; i < plan.matched_modules.size(); ++i) {
			if (i > 0) {
				mods_str += ", ";
			}
			mods_str += std::format("`{}`", plan.matched_modules[i]);
		}
		ss << std::format("- **Tested Module(s)**: {} (level: `{}`)\n", mods_str, plan.level);
	}
	const size_t compiled_rtl_count = compiled.all_sources.size() > 1 ? (compiled.all_sources.size() - 1) : 0;
	ss << std::format("- **RTL Files Compiled**: {} synthesizable file(s) + testbench `{}`\n",
	                  compiled_rtl_count, plan.display_tb);
	if (!staged_files.empty()) {
		std::string staged_list;
		for (size_t i = 0; i < staged_files.size(); ++i) {
			if (i > 0) {
				staged_list += ", ";
			}
			staged_list += std::format("`{}`", staged_files[i]);
		}
		ss << std::format("- **Staged `$readmem` Init Files**: {}\n", staged_list);
	}

	if (plan.has_collision) {
		std::string others;
		for (const auto &ctb : plan.colliding_tbs) {
			if (ctb == plan.display_tb) {
				continue;
			}
			if (!others.empty()) {
				others += ", ";
			}
			others += std::format("`{}`", ctb);
		}
		std::string suggested_vcd = suggest_unique_dumpfile_path(plan.raw_dump_rel, plan.display_tb);
		ss << std::format("\n> [!WARNING] **Waveform `$dumpfile` Collision**: Testbench `{}` writes to `{}`{}",
		                  plan.display_tb, plan.raw_dump_rel,
		                  others.empty() ? "" : std::format(" (collides with {})", others));
		ss << std::format(". Renamed generated waveform to `{}`.\n"
		                  "> **Recommended Fix**: Edit `{}` and rename `$dumpfile(\"{}\")` -> `$dumpfile(\"{}\")` so each testbench writes to a unique waveform file.\n",
		                  dump_rel, plan.display_tb, plan.raw_dump_rel, suggested_vcd);
	}

	while (!sim_out.empty() && (sim_out.back() == '\n' || sim_out.back() == '\r')) {
		sim_out.pop_back();
	}
	if (!sim_out.empty()) {
		ss << "\n#### Simulation Output\n```\n" << sim_out << "\n```\n";
	}

	auto parsed_failures = out.has_fatal ? parse_verilator_assertion_failures(sim_out)
					     : std::vector<parsed_assertion_failure>{};
	std::optional<verilog::vcd_clock_info> detected_clk;
	std::string detected_timescale;

	// 8. Parse and cache the generated VCD file, compare against .previous.vcd and prior .lastpass.vcd,
	//    update <stem>.lastpass.vcd on PASS, and emit next-step commands
	bool vcd_exists = expects_vcd && fs::exists(vcd_full_path, ec) && fs::is_regular_file(vcd_full_path, ec);
	bool vcd_updated = vcd_exists && (plan.has_collision ? raw_updated : (!pre_sim_time.has_value() || fs::last_write_time(vcd_full_path, ec) >= *pre_sim_time));

	bool had_prior_lastpass = expects_vcd && fs::exists(vcd_lastpass_full_path, ec) && fs::is_regular_file(vcd_lastpass_full_path, ec);
	auto files_byte_identical = [](const fs::path &a, const fs::path &b) -> bool {
		std::error_code sz_ec;
		const auto sz_a = fs::file_size(a, sz_ec);
		if (sz_ec) {
			return false;
		}
		const auto sz_b = fs::file_size(b, sz_ec);
		if (sz_ec || sz_a != sz_b) {
			return false;
		}
		if (sz_a == 0) {
			return true;
		}
		mapped_file mf_a;
		mapped_file mf_b;
		std::string err_a;
		std::string err_b;
		if (!mf_a.open(a.string(), err_a, /*populate=*/false) ||
		    !mf_b.open(b.string(), err_b, /*populate=*/false)) {
			return false;
		}
		if (mf_a.size() != mf_b.size()) {
			return false;
		}
		return mf_a.empty() || std::memcmp(mf_a.data(), mf_b.data(), mf_a.size()) == 0;
	};
	bool prev_differs_from_lastpass = saved_previous && had_prior_lastpass &&
	                                  !files_byte_identical(vcd_prev_full_path, vcd_lastpass_full_path);

	if (vcd_exists && vcd_updated) {
		std::string parse_err;
		auto parser_ptr = verilog::vcd_parser_cache::get_instance().get_or_parse(vcd_full_path.string(), parse_err);
		if (parser_ptr) {
			const auto &parser = *parser_ptr;
			uintmax_t fsize = fs::file_size(vcd_full_path, ec);

			const auto &signals = parser.get_signals();
			std::set<std::string> scopes;
			std::string suggested_scope = top_mod;
			for (const auto &sig : signals) {
				if (!sig.scope.empty()) {
					scopes.insert(sig.scope);
					if (sig.scope.starts_with(top_mod + ".") &&
					    sig.scope.find('.', top_mod.size() + 1) == std::string::npos) {
						suggested_scope = sig.scope;
					}
				}
			}

			// Compare against .previous.vcd and prior .lastpass.vcd BEFORE overwriting .lastpass.vcd on PASS.
			// Fast path: if the reference VCD is byte-identical to the new VCD, avoid parsing the
			// reference file or scanning cycles at all.
			vcd_compare_tool::quick_compare_summary prev_cmp;
			if (saved_previous) {
				if (files_byte_identical(vcd_prev_full_path, vcd_full_path)) {
					prev_cmp = vcd_compare_tool::make_identical_summary(parser, suggested_scope);
				} else {
					prev_cmp = vcd_compare_tool::quick_compare(vcd_prev_full_path.string(), vcd_full_path.string(), suggested_scope);
				}
			}
			vcd_compare_tool::quick_compare_summary lp_cmp;
			if (had_prior_lastpass) {
				if (saved_previous && !prev_differs_from_lastpass) {
					lp_cmp = prev_cmp;
				} else if (files_byte_identical(vcd_lastpass_full_path, vcd_full_path)) {
					lp_cmp = vcd_compare_tool::make_identical_summary(parser, suggested_scope);
				} else {
					lp_cmp = vcd_compare_tool::quick_compare(vcd_lastpass_full_path.string(), vcd_full_path.string(), suggested_scope);
				}
			}

			// Now update <stem>.lastpass.vcd if the current run passed
			bool saved_lastpass = false;
			if (out.suite_passed) {
				std::string canon_lp;
				std::string lp_err;
				if (ctx.fs_security.validate_access(vcd_lastpass_full_path.string(), agentlib::access_type::write, canon_lp, lp_err)) {
					fs::copy_file(vcd_full_path, vcd_lastpass_full_path, fs::copy_options::overwrite_existing, ec);
					saved_lastpass = !ec && fs::exists(vcd_lastpass_full_path, ec);
				}
			}
			bool lastpass_exists = had_prior_lastpass || saved_lastpass;

			ss << std::format("\n#### Generated VCD Summary (`{}`)\n", dump_rel);
			ss << std::format("- **Waveform File**: `{}` ({} bytes, loaded into LRU cache)\n", dump_rel, fsize);
			if (saved_lastpass) {
				ss << std::format("- **Passing Baseline Saved**: `{}`\n", lastpass_rel);
			}
			ss << std::format("- **Timescale & Duration**: `{}` | `{} to {} {}` (Duration: `{} {}`)\n",
			                  parser.get_timescale(),
			                  parser.get_start_time(),
			                  parser.get_end_time(),
			                  parser.get_timescale(),
			                  parser.get_end_time() - parser.get_start_time(),
			                  parser.get_timescale());

			auto clk_info = parser.detect_clock();
			detected_clk = clk_info;
			detected_timescale = parser.get_timescale();
			std::string clk_short_name;
			if (clk_info && clk_info->period > 0) {
				ss << std::format("- **Detected Clock**: `{}` ({} posedge cycles, period: {} {})\n",
				                  clk_info->signal_name,
				                  clk_info->posedge_count,
				                  clk_info->period,
				                  parser.get_timescale());
				size_t dot = clk_info->signal_name.rfind('.');
				clk_short_name = (dot != std::string::npos) ? clk_info->signal_name.substr(dot + 1) : clk_info->signal_name;
			}

			std::vector<std::string> sample_sigs;
			std::set<std::string> seen_short;
			for (const auto &sig : signals) {
				if (sig.scope == top_mod || sig.scope == suggested_scope) {
					if (sig.short_name == clk_short_name) {
						continue;
					}
					if (seen_short.insert(sig.short_name).second) {
						sample_sigs.push_back(sig.short_name);
						if (sample_sigs.size() >= 3) {
							break;
						}
					}
				}
			}
			if (sample_sigs.empty() && !signals.empty()) {
				sample_sigs.push_back(signals.front().short_name);
			}

			std::string sigs_arg = "[";
			std::string cli_sigs_arg;
			for (size_t i = 0; i < sample_sigs.size(); ++i) {
				if (i > 0) {
					sigs_arg += ", ";
					cli_sigs_arg += ",";
				}
				sigs_arg += std::format("\"{}\"", sample_sigs[i]);
				cli_sigs_arg += sample_sigs[i];
			}
			sigs_arg += "]";

			ss << std::format("- **Total Signals**: {} across {} hierarchy scope(s)\n",
			                  signals.size(), scopes.size());

			verilog::vcd_protocol_analyzer proto_analyzer;
			auto proto_report = proto_analyzer.analyze(parser);
			if (!proto_report.interfaces.empty()) {
				ss << std::format("- **Detected Protocols**: {}\n",
						  verilog::vcd_protocol_analyzer::format_interfaces_summary(proto_report));
			}

			auto format_cmp_bullet = [&](std::string_view label, std::string_view ref_rel, const vcd_compare_tool::quick_compare_summary &cmp) {
				if (!cmp.ok) {
					return;
				}
				if (cmp.identical) {
					ss << std::format("- **Comparison vs. {} (`{}`)**: **IDENTICAL** (0 differences across {} signal(s) and {} clock cycle(s))\n",
					                  label, ref_rel, cmp.common_signals, cmp.cycles_b);
				} else if (cmp.divergent_cycles > 0) {
					ss << std::format("- **Comparison vs. {} (`{}`)**: **DIVERGED** ({} signal(s) differ across {} of {} cycle(s); first difference at tick {})\n",
					                  label, ref_rel, cmp.divergent_signals, cmp.divergent_cycles,
					                  std::min(cmp.cycles_a, cmp.cycles_b), cmp.first_divergent_tick);
				} else {
					ss << std::format("- **Comparison vs. {} (`{}`)**: **LENGTH MISMATCH** ({} vs {} cycles)\n",
					                  label, ref_rel, cmp.cycles_a, cmp.cycles_b);
				}
			};

			if (saved_previous && prev_cmp.ok) {
				format_cmp_bullet("Previous", prev_rel, prev_cmp);
			}
			if (had_prior_lastpass && prev_differs_from_lastpass && lp_cmp.ok) {
				format_cmp_bullet("Last Passing", lastpass_rel, lp_cmp);
			}

			// Populate compact table compare_status
			auto short_cmp_tag = [](const vcd_compare_tool::quick_compare_summary &cmp, std::string_view target_name) -> std::string {
				if (cmp.identical) {
					return std::format("IDENTICAL to {}", target_name);
				}
				if (cmp.divergent_cycles > 0) {
					return std::format("DIVERGED at tick {} ({} sigs)", cmp.first_divergent_tick, cmp.divergent_signals);
				}
				return std::format("LENGTH MISMATCH ({} vs {} cycles)", cmp.cycles_a, cmp.cycles_b);
			};

			if (prev_differs_from_lastpass && prev_cmp.ok && lp_cmp.ok) {
				if (lp_cmp.identical) {
					if (prev_cmp.divergent_cycles > 0) {
						out.compare_status = std::format("IDENTICAL to lastpass (vs prev: DIVERGED at tick {})", prev_cmp.first_divergent_tick);
					} else {
						out.compare_status = "IDENTICAL to lastpass";
					}
				} else if (prev_cmp.identical) {
					out.compare_status = std::format("IDENTICAL to previous; vs lastpass: {}", short_cmp_tag(lp_cmp, "lastpass"));
				} else {
					out.compare_status = std::format("vs lastpass: {}; vs prev: {}",
					                                 short_cmp_tag(lp_cmp, "lastpass"),
					                                 short_cmp_tag(prev_cmp, "previous"));
				}
			} else if (saved_previous && prev_cmp.ok) {
				out.compare_status = short_cmp_tag(prev_cmp, "previous");
			}

			const bool is_cli = verilog::fpga_project_settings::is_cli_mode();
			if (proto_report.total_violations() > 0) {
				ss << "\n" << verilog::vcd_protocol_analyzer::format_violations_markdown(proto_report, dump_rel, is_cli);
			}
			ss << "\n#### Next Steps\n";
			if (is_cli) {
				ss << std::format("- Run `turbostar-verilog vcd-info {} --scope {}` to inspect signals and hierarchy.\n",
				                  dump_rel, suggested_scope);
				ss << std::format("- Run `turbostar-verilog vcd-wave {} -s {}` to see the waveforms.\n",
				                  dump_rel, cli_sigs_arg);
			} else {
				ss << std::format("- Use `vcd_file_info(path=\"{}\", scope=\"{}\")` to get more information.\n",
				                  dump_rel, suggested_scope);
				ss << std::format("- Use `vcd_wave(path=\"{}\", signals={})` to see the waveforms.\n",
				                  dump_rel, sigs_arg);
			}
			if (saved_previous) {
				if (prev_cmp.ok && prev_cmp.identical) {
					ss << std::format("- Previous result saved as `{}`: waveforms are **IDENTICAL** across all {} signal(s) ({} cycles) — no `{}` needed.\n",
					                  prev_rel, prev_cmp.common_signals, prev_cmp.cycles_b,
					                  is_cli ? "turbostar-verilog vcd-compare" : "vcd_compare");
				} else if (prev_cmp.ok && prev_cmp.divergent_cycles > 0) {
					if (is_cli) {
						ss << std::format("- Previous result saved as `{}` (diverged at tick {}, {} signal(s) differ). To compare the current result to this file, run `turbostar-verilog vcd-compare {} {} --scope {}`.\n",
						                  prev_rel, prev_cmp.first_divergent_tick, prev_cmp.divergent_signals, prev_rel, dump_rel, suggested_scope);
					} else {
						ss << std::format("- Previous result saved as `{}` (diverged at tick {}, {} signal(s) differ). To compare the current result to this file use `vcd_compare(path_a=\"{}\", path_b=\"{}\", scope=\"{}\")`.\n",
						                  prev_rel, prev_cmp.first_divergent_tick, prev_cmp.divergent_signals, prev_rel, dump_rel, suggested_scope);
					}
				} else {
					if (is_cli) {
						ss << std::format("- Previous result saved as `{}`. To compare the current result to this file, run `turbostar-verilog vcd-compare {} {} --scope {}`.\n",
						                  prev_rel, prev_rel, dump_rel, suggested_scope);
					} else {
						ss << std::format("- Previous result saved as `{}`. To compare the current result to this file use `vcd_compare(path_a=\"{}\", path_b=\"{}\", scope=\"{}\")`.\n",
						                  prev_rel, prev_rel, dump_rel, suggested_scope);
					}
				}
			}
			if (had_prior_lastpass && (!out.suite_passed || prev_differs_from_lastpass)) {
				if (lp_cmp.ok && lp_cmp.identical) {
					ss << std::format("- Prior passing baseline (`{}`) waveform is **IDENTICAL** to the current result ({} signal(s), {} cycles).\n",
					                  lastpass_rel, lp_cmp.common_signals, lp_cmp.cycles_b);
				} else if (lp_cmp.ok && lp_cmp.divergent_cycles > 0) {
					if (!out.suite_passed && lastpass_exists) {
						if (is_cli) {
							ss << std::format("- Compared to last passing run (`{}`): diverged at tick {} ({} signal(s) differ). To compare to the last passing run, run `turbostar-verilog vcd-compare {} {} --scope {}`.\n",
							                  lastpass_rel, lp_cmp.first_divergent_tick, lp_cmp.divergent_signals, lastpass_rel, dump_rel, suggested_scope);
						} else {
							ss << std::format("- Compared to last passing run (`{}`): diverged at tick {} ({} signal(s) differ). To compare to the last passing run, use `vcd_compare(path_a=\"{}\", path_b=\"{}\", scope=\"{}\")`.\n",
							                  lastpass_rel, lp_cmp.first_divergent_tick, lp_cmp.divergent_signals, lastpass_rel, dump_rel, suggested_scope);
						}
					} else {
						ss << std::format("- Prior passing baseline (`{}`) diverged from the current passing result at tick {} ({} signal(s) differ) before `{}` was updated.\n",
						                  lastpass_rel, lp_cmp.first_divergent_tick, lp_cmp.divergent_signals, lastpass_rel);
					}
				} else if (!out.suite_passed && lastpass_exists) {
					if (is_cli) {
						ss << std::format("- To compare to the last passing run, run `turbostar-verilog vcd-compare {} {} --scope {}`.\n",
						                  lastpass_rel, dump_rel, suggested_scope);
					} else {
						ss << std::format("- To compare to the last passing run, use `vcd_compare(path_a=\"{}\", path_b=\"{}\", scope=\"{}\")`.\n",
						                  lastpass_rel, dump_rel, suggested_scope);
					}
				}
			}
		} else {
			ss << std::format("\n> [!WARNING] VCD file `{}` was generated but could not be parsed: {}\n",
			                  dump_rel, parse_err);
		}
	} else if (expects_vcd) {
		ss << std::format("\n> [!NOTE] No VCD file was produced at `{}`. Ensure the testbench calls `$dumpfile(\"{}\"); $dumpvars(0, {});`.\n",
		                  dump_rel, plan.raw_dump_rel, top_mod);
	} else {
		ss << std::format("\n> [!NOTE] No VCD file was produced (testbench does not call `$dumpfile`/`$dumpvars`). To capture waveforms, add `$dumpfile(\"dump_{}.vcd\"); $dumpvars(0, {});`.\n",
		                  top_mod, top_mod);
	}

	if (out.has_fatal && !parsed_failures.empty()) {
		ss << format_assertion_failure_context(parsed_failures, root_path, compiled.all_sources, detected_clk, detected_timescale);
	}

	out.section_markdown = ss.str();
	return out;
}

} // namespace

verilog_simulate_tool::verilog_simulate_tool(verilog_simulate_args args)
	: agentlib::llm_tool_action("Simulating Verilog testbench"),
	  args_(std::move(args))
{
}

bool verilog_simulate_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_simulate_tool::execute(agentlib::tool_context &ctx)
{
	std::string target_label = !args_.requested_testbench.empty()
		? args_.requested_testbench
		: (!args_.requested_module.empty() ? std::format("module={}", args_.requested_module) : "project testbenches");
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
		"sim", "verilog_simulate", target_label, effective_wait, wait_is_default, ctx,
		[self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
			agentlib::tool_context worker_ctx;
			worker_ctx.fs_security = fs_sec;
			worker_ctx.is_cli_mode = is_cli;
			verilog_simulate_tool worker_tool(self_args);
			bool ok = true;
			out_result = worker_tool.execute_with_handle(worker_ctx, handle, ok, out_summary);
			return ok;
		},
		args_.requested_testbench.empty()
		    ? agentlib::task_concurrency_hint::dynamic()
		    : agentlib::task_concurrency_hint::sequential());

	if (!run_res.completed) {
		set_success(ctx, std::format("Background task {}", run_res.task_id));
		return run_res.status_text;
	}
	if (run_res.succeeded) {
		set_success(ctx);
	} else {
		set_failure(ctx);
	}
	return run_res.output;
}

std::string verilog_simulate_tool::execute_with_handle(agentlib::tool_context &ctx,
                                                       agentlib::background_task_handle &handle,
                                                       bool &out_ok,
                                                       std::string &out_summary)
{
	out_ok = false;
	if (fs_utils::find_executable("verilator").empty()) {
		set_failure(ctx, "verilator not found in PATH");
		return "Error: `verilator` was not found in system PATH. Install Verilator to run `verilog_simulate`.";
	}

	std::string project_root = ctx.fs_security.get_working_directory().string();
	if (project_root.empty()) {
		project_root = ".";
	}
	fs::path root_path(project_root);
	std::error_code ec;

	// Activate Layer 2 AOT background pre-compilation for subsequent edits in this session (non-CLI only)
	// and pause/cancel any stale AOT burst while this simulation executes.
	auto &build_cache = verilog::verilog_sim_build_cache::get_instance();
	verilog::verilog_sim_build_cache::scoped_simulate_guard sim_guard(build_cache);
	build_cache.record_simulation_session(project_root, args_.coverage, args_.include_formal);

	verilog::fpga_target_config cfg;
	std::string load_err;
	verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);

	fs::path scan_root = cfg.sv_path.empty()
		? (root_path / verilog::fpga_project_settings::detect_sv_path(project_root))
		: (root_path / cfg.sv_path);
	if (!fs::exists(scan_root, ec)) {
		scan_root = root_path;
	}
	std::vector<std::string> rtl_files = verilog::verilog_module_scanner::find_synthesizable_files(scan_root);
	std::vector<std::string> formal_files = args_.include_formal
		? verilog::verilog_module_scanner::find_formal_files(root_path)
		: std::vector<std::string>{};
	std::vector<std::string> discovered_tbs = verilog::verilog_module_scanner::find_testbench_files(root_path);

	auto to_rel_tb = [&](std::string_view p_str) -> std::string {
		fs::path p(p_str);
		if (!p.is_absolute()) {
			p = root_path / p;
		}
		fs::path canon = fs::weakly_canonical(p, ec);
		fs::path canon_root = fs::weakly_canonical(root_path, ec);
		fs::path rel = fs::relative(canon, canon_root, ec);
		if (!ec && !rel.empty() && !rel.generic_string().starts_with("..")) {
			return rel.generic_string();
		}
		return fs::path(p_str).generic_string();
	};

	// Load configured testbench entries from turbostar.json / project.json
	std::vector<verilog::testbench_entry> configured_entries;
	std::string tb_cfg_path;
	std::string tb_cfg_err;
	verilog::fpga_project_settings::load_testbenches(project_root, configured_entries, tb_cfg_path, tb_cfg_err);

	// Build unified catalog of testbenches (configured + auto-discovered on disk) and detect $dumpfile collisions
	struct catalog_tb {
		std::string full_path;
		std::string rel_path;
		std::vector<std::string> modules;
		std::string level{"quick"};
		std::string raw_dump_rel;
		bool explicitly_configured{false};
	};
	std::vector<catalog_tb> catalog;
	std::map<std::string, size_t> rel_to_idx;

	for (const auto &ce : configured_entries) {
		std::string rel = to_rel_tb(ce.testbench);
		fs::path full = root_path / rel;
		if (!fs::exists(full, ec) || !fs::is_regular_file(full, ec)) {
			continue;
		}
		catalog_tb item;
		item.full_path = full.string();
		item.rel_path = rel;
		item.modules = ce.modules;
		item.level = ce.level.empty() ? "quick" : ce.level;
		item.raw_dump_rel = verilog::verilog_module_scanner::extract_dumpfile_path(full);
		item.explicitly_configured = true;
		rel_to_idx[rel] = catalog.size();
		catalog.push_back(std::move(item));
	}

	for (const auto &dtb : discovered_tbs) {
		std::string rel = to_rel_tb(dtb);
		if (rel_to_idx.contains(rel)) {
			continue;
		}
		catalog_tb item;
		item.full_path = dtb;
		item.rel_path = rel;
		item.modules = verilog::verilog_module_scanner::discover_instantiated_modules(dtb, rtl_files);
		item.level = "quick";
		item.raw_dump_rel = verilog::verilog_module_scanner::extract_dumpfile_path(dtb);
		item.explicitly_configured = false;
		rel_to_idx[rel] = catalog.size();
		catalog.push_back(std::move(item));
	}

	std::map<std::string, std::vector<std::string>> dumpfile_to_tbs;
	for (const auto &item : catalog) {
		if (!item.raw_dump_rel.empty()) {
			dumpfile_to_tbs[item.raw_dump_rel].push_back(item.rel_path);
		}
	}

	auto make_plan_from_catalog = [&](const catalog_tb &item, std::vector<std::string> matched_mods) -> tb_run_plan {
		tb_run_plan plan;
		plan.tb_file = item.full_path;
		plan.display_tb = item.rel_path;
		plan.level = item.level;
		plan.matched_modules = std::move(matched_mods);
		plan.raw_dump_rel = item.raw_dump_rel;
		if (!item.raw_dump_rel.empty()) {
			const auto &colliding = dumpfile_to_tbs[item.raw_dump_rel];
			if (colliding.size() > 1) {
				plan.has_collision = true;
				plan.colliding_tbs = colliding;
				plan.effective_dump_rel = make_collision_renamed_vcd_path(item.raw_dump_rel, item.rel_path);
			} else {
				plan.has_collision = false;
				plan.effective_dump_rel = item.raw_dump_rel;
			}
		}
		return plan;
	};

	std::vector<tb_run_plan> plans;
	std::string override_top_mod = args_.top_module;
	std::vector<std::string> target_hierarchy;
	bool effective_hierarchical = args_.hierarchical;
	bool hier_from_project_settings = false;

	// Case A: Explicit testbench file passed
	if (!args_.safe_testbench.empty()) {
		// Backward compatibility: if both testbench and module were passed and top_module was empty,
		// check if requested_module is the top module inside safe_testbench
		if (override_top_mod.empty() && !args_.requested_module.empty()) {
			std::vector<std::string> single_tb = {args_.safe_testbench};
			auto tb_mods = verilog::verilog_module_scanner::discover_modules_in_files(single_tb);
			for (const auto &m : tb_mods) {
				if (m.module_name == args_.requested_module) {
					override_top_mod = args_.requested_module;
					break;
				}
			}
		}

		std::string rel = to_rel_tb(args_.safe_testbench);
		auto it = rel_to_idx.find(rel);
		if (it != rel_to_idx.end()) {
			plans.push_back(make_plan_from_catalog(catalog[it->second], catalog[it->second].modules));
		} else {
			tb_run_plan plan;
			plan.tb_file = args_.safe_testbench;
			plan.display_tb = args_.requested_testbench.empty() ? rel : args_.requested_testbench;
			plan.raw_dump_rel = verilog::verilog_module_scanner::extract_dumpfile_path(args_.safe_testbench);
			if (!plan.raw_dump_rel.empty()) {
				const auto &colliding = dumpfile_to_tbs[plan.raw_dump_rel];
				if (colliding.size() > 1) {
					plan.has_collision = true;
					plan.colliding_tbs = colliding;
					plan.effective_dump_rel = make_collision_renamed_vcd_path(plan.raw_dump_rel, plan.display_tb);
				} else {
					plan.effective_dump_rel = plan.raw_dump_rel;
				}
			}
			plans.push_back(std::move(plan));
		}
	}
	// Case B: Target RTL module specified (`module="..."`)
	else if (!args_.requested_module.empty()) {
		std::string resolved_mod;
		std::string safe_mod_file;
		std::string dummy_err;
		if (ctx.fs_security.validate_access(args_.requested_module, agentlib::access_type::read, safe_mod_file, dummy_err) &&
		    fs_utils::is_regular_file(safe_mod_file)) {
			resolved_mod = verilog::verilog_module_scanner::resolve_module_name("", safe_mod_file, rtl_files);
		}
		if (resolved_mod.empty()) {
			resolved_mod = verilog::verilog_module_scanner::resolve_module_name(args_.requested_module, "", rtl_files);
		}

		if (!args_.hierarchical_explicit) {
			std::vector<std::string> hier_modules;
			std::string hier_err;
			verilog::fpga_project_settings::load_hierarchical_modules(project_root, hier_modules, hier_err);
			if (std::find(hier_modules.begin(), hier_modules.end(), resolved_mod) != hier_modules.end() ||
			    std::find(hier_modules.begin(), hier_modules.end(), args_.requested_module) != hier_modules.end()) {
				effective_hierarchical = true;
				hier_from_project_settings = true;
			}
		}

		if (effective_hierarchical) {
			target_hierarchy = verilog::verilog_module_scanner::discover_submodule_hierarchy(resolved_mod, rtl_files);
		} else {
			target_hierarchy = {resolved_mod};
		}

		int max_rank = verilog::fpga_project_settings::test_level_rank(args_.level);
		std::set<std::string> scheduled_rels;
		std::vector<std::string> skipped_by_level;

		for (const auto &mod_name : target_hierarchy) {
			for (const auto &item : catalog) {
				if (std::find(item.modules.begin(), item.modules.end(), mod_name) == item.modules.end()) {
					continue;
				}
				if (verilog::fpga_project_settings::test_level_rank(item.level) > max_rank) {
					if (std::find(skipped_by_level.begin(), skipped_by_level.end(), item.rel_path) == skipped_by_level.end()) {
						skipped_by_level.push_back(std::format("`{}` (level: `{}`)", item.rel_path, item.level));
					}
					continue;
				}
				if (scheduled_rels.insert(item.rel_path).second) {
					// Collect all modules in target_hierarchy tested by this testbench
					std::vector<std::string> matched;
					for (const auto &tm : target_hierarchy) {
						if (std::find(item.modules.begin(), item.modules.end(), tm) != item.modules.end()) {
							matched.push_back(tm);
						}
					}
					plans.push_back(make_plan_from_catalog(item, std::move(matched)));
				}
			}
		}

		// Fallback: check if requested_module matches the testbench module name itself (e.g. "tb_main")
		if (plans.empty() && skipped_by_level.empty()) {
			for (const auto &item : catalog) {
				std::vector<std::string> single_tb = {item.full_path};
				auto tb_mods = verilog::verilog_module_scanner::discover_modules_in_files(single_tb);
				for (const auto &tm : tb_mods) {
					if (tm.module_name == args_.requested_module) {
						override_top_mod = args_.requested_module;
						plans.push_back(make_plan_from_catalog(item, item.modules));
						break;
					}
				}
				if (!plans.empty()) {
					break;
				}
			}
		}

		if (plans.empty()) {
			std::ostringstream msg;
			if (!skipped_by_level.empty()) {
				std::string skipped_str;
				for (size_t i = 0; i < skipped_by_level.size(); ++i) {
					if (i > 0) skipped_str += ", ";
					skipped_str += skipped_by_level[i];
				}
				if (verilog::fpga_project_settings::is_cli_mode()) {
					msg << std::format("No testbenches for module `{}` matched `level=\"{}\"`. Skipped higher-tier testbench(es): {}.\n"
					                   "Re-run with `turbostar-verilog sim -m {} -l extreme` to include them.",
					                   resolved_mod, args_.level, skipped_str, args_.requested_module);
				} else {
					msg << std::format("No testbenches for module `{}` matched `level=\"{}\"`. Skipped higher-tier testbench(es): {}.\n"
					                   "Re-run with `verilog_simulate(module=\"{}\", level=\"extreme\")` to include them.",
					                   resolved_mod, args_.level, skipped_str, args_.requested_module);
				}
			} else {
				// If effective_hierarchical=false, check whether submodules of resolved_mod have testbenches!
				std::vector<std::string> sub_hierarchy;
				std::set<std::string> sub_tbs;
				std::vector<std::string> tested_submods;
				if (!effective_hierarchical) {
					sub_hierarchy = verilog::verilog_module_scanner::discover_submodule_hierarchy(resolved_mod, rtl_files);
					for (const auto &sm : sub_hierarchy) {
						if (sm == resolved_mod) {
							continue;
						}
						bool sm_has_tb = false;
						for (const auto &item : catalog) {
							if (std::find(item.modules.begin(), item.modules.end(), sm) != item.modules.end()) {
								sub_tbs.insert(item.rel_path);
								sm_has_tb = true;
							}
						}
						if (sm_has_tb) {
							tested_submods.push_back(sm);
						}
					}
				}

				if (!sub_tbs.empty()) {
					std::string submods_str;
					for (size_t i = 0; i < tested_submods.size(); ++i) {
						if (i > 0) submods_str += ", ";
						submods_str += std::format("`{}`", tested_submods[i]);
					}
					if (verilog::fpga_project_settings::is_cli_mode()) {
						msg << std::format("No direct testbench is associated with module `{}`, but **{} testbench(es)** exist for its submodules ({}).\n"
						                   "- **Recommended (One-Time Project Config)**: Run `turbostar-verilog config -m {} --hierarchical` so `turbostar-verilog sim -m {}` automatically runs its submodule testbenches by default.\n"
						                   "- **One-Off Run**: Run `turbostar-verilog sim -m {} --hierarchical` to verify `{}` bottom-up via its submodule testbenches.\n"
						                   "- **Or Add Direct Testbench**: Associate a direct testbench using `turbostar-verilog config --tb path/to/tb.sv -m {}`.",
						                   resolved_mod, sub_tbs.size(), submods_str,
						                   resolved_mod, args_.requested_module,
						                   args_.requested_module, resolved_mod, resolved_mod);
					} else {
						msg << std::format("No direct testbench is associated with module `{}`, but **{} testbench(es)** exist for its submodules ({}).\n"
						                   "- **Recommended (One-Time Project Config)**: Run `verilog_configure_testbench(module=\"{}\", hierarchical=true)` so `verilog_simulate(module=\"{}\")` automatically runs its submodule testbenches by default.\n"
						                   "- **One-Off Run**: Run `verilog_simulate(module=\"{}\", hierarchical=true)` to verify `{}` bottom-up via its submodule testbenches.\n"
						                   "- **Or Add Direct Testbench**: Associate a direct testbench using `verilog_configure_testbench(testbench=\"path/to/tb.sv\", modules=[\"{}\"])`.",
						                   resolved_mod, sub_tbs.size(), submods_str,
						                   resolved_mod, args_.requested_module,
						                   args_.requested_module, resolved_mod, resolved_mod);
					}
				} else {
					msg << std::format("No testbenches are associated with module `{}`", resolved_mod);
					if (effective_hierarchical && target_hierarchy.size() > 1) {
						msg << " (or its submodules)";
					}
					if (verilog::fpga_project_settings::is_cli_mode()) {
						msg << ".\nAssociate a testbench using `turbostar-verilog config --tb path/to/tb.sv -m "
						    << resolved_mod << "` or pass `turbostar-verilog sim path/to/tb.sv` directly.";
					} else {
						msg << ".\nAssociate a testbench using `verilog_configure_testbench(testbench=\"path/to/tb.sv\", modules=[\""
						    << resolved_mod << "\"])` or pass `testbench=\"path/to/tb.sv\"` directly.";
					}
				}
			}
			set_failure(ctx, "No matching testbenches found for module");
			return msg.str();
		}
	}
	// Case C: Neither testbench nor module specified
	else {
		if (catalog.empty()) {
			set_failure(ctx, "No testbench files found");
			if (verilog::fpga_project_settings::is_cli_mode()) {
				return "Error: No testbench files found in workspace (checked `tb/`, `testbench/`, `tb_*.sv`, `*_tb.sv`). "
				       "Provide a path explicitly via `turbostar-verilog sim path/to/tb.sv`.";
			}
			return "Error: No testbench files found in workspace (checked `tb/`, `testbench/`, `tb_*.sv`, `*_tb.sv`). "
			       "Provide a path explicitly via `verilog_simulate(testbench=\"path/to/tb.sv\")`.";
		}
		if (catalog.size() == 1) {
			plans.push_back(make_plan_from_catalog(catalog.front(), catalog.front().modules));
		} else if (!configured_entries.empty() || args_.level_explicit) {
			int max_rank = verilog::fpga_project_settings::test_level_rank(args_.level);
			for (const auto &item : catalog) {
				if (!configured_entries.empty() && !item.explicitly_configured && !args_.level_explicit) {
					continue;
				}
				if (verilog::fpga_project_settings::test_level_rank(item.level) <= max_rank) {
					plans.push_back(make_plan_from_catalog(item, item.modules));
				}
			}
			if (plans.empty()) {
				set_failure(ctx, "No testbenches matched level filter");
				if (verilog::fpga_project_settings::is_cli_mode()) {
					return std::format("No configured testbenches matched `--level {}`. Try `-l extreme` or specify `<testbench_path>`.",
					                   args_.level);
				}
				return std::format("No configured testbenches matched `level=\"{}\"`. Try `level=\"extreme\"` or specify `testbench=\"...\"`.",
				                   args_.level);
			}
		} else {
			std::ostringstream msg;
			if (verilog::fpga_project_settings::is_cli_mode()) {
				msg << "Multiple testbench files were found in the project. Specify which one to run via `turbostar-verilog sim <tb.sv>`, "
				       "target a module via `turbostar-verilog sim -m <module>`, or auto-scan testbenches via `turbostar-verilog config --scan`:\n";
			} else {
				msg << "Multiple testbench files were found in the project. Specify which one to run via `verilog_simulate(testbench=\"...\")`, "
				       "target a module via `verilog_simulate(module=\"...\")`, or configure testbenches via `verilog_configure_testbench`:\n";
			}
			for (const auto &item : catalog) {
				msg << std::format("- `{}`\n", item.rel_path);
			}
			set_failure(ctx, "Multiple testbenches found; specify testbench or module parameter");
			return msg.str();
		}
	}

	// Resolve toggle-activity reporting mode from turbostar.json ("always" | "coverage" [default] | "never")
	verilog::fpga_target_config fpga_cfg;
	std::string fpga_cfg_err;
	verilog::fpga_project_settings::load_from_project(project_root, fpga_cfg, fpga_cfg_err);
	const std::string &toggle_mode = fpga_cfg.toggle_info.empty() ? std::string("coverage") : fpga_cfg.toggle_info;
	const bool want_toggles = !args_.gate_toggles && ((toggle_mode == "always") || (toggle_mode == "coverage" && args_.coverage));
	const bool instrument_verilator = args_.coverage || want_toggles || args_.gate_toggles;

	// Optional Gate-Level Synthesis for `gate_toggles=true` (Judgment / Power Score mode)
	gate_synth_artifacts gate_art;
	std::vector<std::string> effective_rtl_files = rtl_files;
	std::vector<std::string> effective_formal_files = formal_files;
	if (args_.gate_toggles) {
		std::string gate_dut_mod;
		if (!target_hierarchy.empty()) {
			gate_dut_mod = target_hierarchy.back();
		} else if (!args_.requested_module.empty()) {
			gate_dut_mod = args_.requested_module;
		} else if (plans.size() == 1 && !plans.front().matched_modules.empty()) {
			gate_dut_mod = plans.front().matched_modules.front();
		} else if (!fpga_cfg.top_module.empty()) {
			gate_dut_mod = fpga_cfg.top_module;
		} else {
			for (const auto &pl : plans) {
				if (!pl.matched_modules.empty()) {
					gate_dut_mod = pl.matched_modules.front();
					break;
				}
			}
		}
		if (gate_dut_mod.empty()) {
			set_failure(ctx, "gate_toggles=true requires a target module or top_module in turbostar.json");
			return "Error: `gate_toggles=true` could not determine which DUT module to synthesize. Specify `module=\"...\"` or set `top_module` via `verilog_project_settings`.";
		}

		handle.set_progress(0, static_cast<int64_t>(plans.size() + 1),
		                    std::format("Synthesizing gate-level netlist for {}", gate_dut_mod));
		gate_art = synthesize_gate_netlist_for_toggles(
		    root_path, gate_dut_mod, rtl_files, fpga_cfg, args_.timeout_sec,
		    [&handle]() { return handle.is_cancelled(); });
		if (!gate_art.error.empty()) {
			out_ok = false;
			out_summary = "Gate-level synthesis failed";
			set_failure(ctx, out_summary);
			return gate_art.error;
		}
		effective_rtl_files = gate_art.sim_rtl_sources;
		effective_formal_files.clear(); // Formal bind files probe internal RTL signals
	}

	// Phase 1: Compile all planned testbenches in parallel sharing the global dynamic worker-slot pool
	size_t total_cores = std::max<size_t>(1, agentlib::background_task_manager::get_instance().worker_slot_budget());
	size_t num_workers = std::min(plans.size(), total_cores);
	size_t build_jobs = std::clamp<size_t>(total_cores / std::max<size_t>(1, num_workers), 1, 4);

	std::vector<tb_compile_result> compiled_plans(plans.size());
	const std::string single_override_top = (plans.size() == 1) ? override_top_mod : std::string{};
	std::atomic<size_t> compiled_done{0};
	handle.set_progress(0, static_cast<int64_t>(plans.size()), "Compiling testbenches");

	if (num_workers <= 1) {
		for (size_t i = 0; i < plans.size(); ++i) {
			if (handle.is_cancelled()) break;
			handle.set_progress(static_cast<int64_t>(i), static_cast<int64_t>(plans.size()),
			                    std::format("Compiling {}", plans[i].display_tb));
			auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
			if (!slot.acquired()) break;
			compiled_plans[i] = compile_single_testbench(
				root_path, project_root, effective_rtl_files, effective_formal_files, plans[i], single_override_top, i, build_jobs, instrument_verilator, gate_art.always_include_files,
				[&handle]() { return handle.is_cancelled(); });
			handle.set_progress(static_cast<int64_t>(i + 1), static_cast<int64_t>(plans.size()),
			                    std::format("Compiled {}", plans[i].display_tb));
		}
	} else {
		std::atomic<size_t> next_idx{0};
		std::vector<std::jthread> workers;
		workers.reserve(num_workers);
		for (size_t w = 0; w < num_workers; ++w) {
			workers.emplace_back([&]() {
				while (!handle.is_cancelled()) {
					size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
					if (idx >= plans.size()) {
						break;
					}
					{
						auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
						if (!slot.acquired()) {
							break;
						}
						compiled_plans[idx] = compile_single_testbench(
							root_path, project_root, effective_rtl_files, effective_formal_files, plans[idx], single_override_top, idx, build_jobs, instrument_verilator, gate_art.always_include_files,
							[&handle]() { return handle.is_cancelled(); });
					}
					size_t done = compiled_done.fetch_add(1, std::memory_order_relaxed) + 1;
					handle.set_progress(static_cast<int64_t>(done), static_cast<int64_t>(plans.size()),
					                    std::format("Compiled {}", plans[idx].display_tb));
				}
			});
		}
	}

	// Phase 2: Execute compiled simulation binaries and VCD post-processing serially
	std::vector<tb_run_outcome> outcomes;
	outcomes.reserve(plans.size());
	size_t pass_count = 0;
	size_t completed_count = 0;
	size_t fail_count = 0;
	size_t skipped_gate_tbs = 0;

	for (size_t i = 0; i < plans.size(); ++i) {
		if (handle.is_cancelled()) {
			break;
		}
		handle.set_progress(static_cast<int64_t>(i), static_cast<int64_t>(plans.size()),
		                    std::format("Simulating {}", plans[i].display_tb));
		auto outcome = run_compiled_testbench(
			ctx, root_path, project_root, effective_rtl_files, plans[i], compiled_plans[i], args_.timeout_sec, instrument_verilator,
			args_.plusargs, [&handle]() { return handle.is_cancelled(); });
		if (args_.gate_toggles && outcome.compile_failed) {
			bool looks_like_probe =
			    outcome.section_markdown.find("Can't find definition of") != std::string::npos ||
			    outcome.section_markdown.find("MODMISSING") != std::string::npos ||
			    outcome.section_markdown.find("not found") != std::string::npos;
			if (looks_like_probe) {
				++skipped_gate_tbs;
				outcome.gate_skipped = true;
				outcome.compile_failed = false;
				outcome.section_markdown = std::format(
				    "### Gate-Level Simulation: `{}`\n\n- Status: **SKIPPED** (gate-level incompatible: testbench probes internal RTL signals)\n\n",
				    plans[i].display_tb);
			} else {
				++fail_count;
			}
		} else if (outcome.suite_failed || outcome.compile_failed || outcome.timed_out || outcome.has_fatal) {
			++fail_count;
		} else if (outcome.suite_passed) {
			++pass_count;
		} else {
			++completed_count;
		}
		outcomes.push_back(std::move(outcome));
		handle.set_progress(static_cast<int64_t>(i + 1), static_cast<int64_t>(plans.size()),
		                    std::format("Finished {}", plans[i].display_tb));
	}

	std::string coverage_summary_md;
	if (instrument_verilator) {
		std::vector<fs::path> dat_files;
		for (const auto &o : outcomes) {
			if (!o.cov_dat_path.empty() && !o.suite_failed && !o.compile_failed && !o.timed_out && !o.has_fatal) {
				dat_files.push_back(o.cov_dat_path);
			}
		}
		fs::path cov_tmp_dir(fs_utils::get_project_tmp_dir());
		bool is_cli = verilog::fpga_project_settings::is_cli_mode();

		if (args_.gate_toggles) {
			auto gstats = verilog::verilog_coverage_report::parse_and_merge_gate_toggles(
			    root_path, gate_art.netlist_v, gate_art.synth_json, dat_files);
			std::string detailed_gate_md = verilog::verilog_coverage_report::format_gate_toggle_detailed_markdown(
			    gstats, dat_files.size(), plans.size(), skipped_gate_tbs, gate_art.synth_model_label);
			verilog::verilog_coverage_report::write_report_file(cov_tmp_dir / "verilog_gate_toggles.md", detailed_gate_md);
			for (const auto &gm : gstats) {
				std::vector<verilog::gate_module_toggle_stats> single_gm{gm};
				std::string mod_gate_md = verilog::verilog_coverage_report::format_gate_toggle_detailed_markdown(
				    single_gm, dat_files.size(), plans.size(), skipped_gate_tbs, gate_art.synth_model_label);
				std::string src_f = gm.rel_file.empty() ? gm.module_name : gm.rel_file;
				verilog::verilog_design_vfs::write_sidecar(root_path.string(), src_f, "gate_toggles.md", mod_gate_md);
			}
			coverage_summary_md = verilog::verilog_coverage_report::format_gate_toggle_summary_markdown(
			    gstats, dat_files.size(), plans.size(), skipped_gate_tbs, gate_art.synth_model_label, !is_cli);
			if (is_cli && (args_.verbose || gstats.size() == 1)) {
				coverage_summary_md += "\n" + detailed_gate_md;
			}
		} else if (!dat_files.empty()) {
			if (args_.coverage) {
				auto cov_stats = verilog::verilog_coverage_report::parse_and_merge(root_path, rtl_files, dat_files);
				auto formal_covers = verilog::verilog_coverage_report::parse_formal_coverpoints(root_path, formal_files, dat_files);
				auto covergroups = verilog::verilog_coverage_report::parse_covergroups(root_path, dat_files);
				verilog::verilog_coverage_report::apply_and_save_deltas(cov_tmp_dir / "verilog_coverage_last.json", cov_stats);
				std::string detailed_md = verilog::verilog_coverage_report::format_detailed_markdown(
				    cov_stats, dat_files.size(), formal_covers, covergroups);
				verilog::verilog_coverage_report::write_report_file(cov_tmp_dir / "verilog_coverage.md", detailed_md);
				// Also persist per-module coverage sidecars under system://verilog/design/<rel_dir>/<stem>.coverage.md
				for (const auto &ms : cov_stats) {
					std::vector<verilog::module_coverage_stats> single_stat{ms};
					std::vector<verilog::formal_coverpoint> mod_covers;
					for (const auto &fc : formal_covers) {
						if (fc.module_name == ms.module_name) {
							mod_covers.push_back(fc);
						}
					}
					std::string mod_cov_md = verilog::verilog_coverage_report::format_detailed_markdown(
					    single_stat, dat_files.size(), mod_covers);
					std::string src_f = ms.rel_file.empty() ? ms.module_name : ms.rel_file;
					verilog::verilog_design_vfs::write_sidecar(root_path.string(), src_f, "coverage.md", mod_cov_md);
				}
				coverage_summary_md = verilog::verilog_coverage_report::format_summary_markdown(
				    cov_stats, dat_files.size(), !is_cli, formal_covers, covergroups);
				if (is_cli && (args_.verbose || cov_stats.size() == 1)) {
					coverage_summary_md += "\n" + detailed_md;
				}
			}

			if (want_toggles) {
				auto tog_stats = verilog::verilog_coverage_report::parse_and_merge_toggles(
				    root_path, rtl_files, dat_files, cov_tmp_dir);
				if (!tog_stats.empty()) {
					std::string detailed_tog_md = verilog::verilog_coverage_report::format_toggle_detailed_markdown(
					    tog_stats, dat_files.size());
					verilog::verilog_coverage_report::write_report_file(cov_tmp_dir / "verilog_toggles.md", detailed_tog_md);
					for (const auto &mt : tog_stats) {
						std::vector<verilog::module_toggle_stats> single_tog{mt};
						std::string mod_tog_md = verilog::verilog_coverage_report::format_toggle_detailed_markdown(
						    single_tog, dat_files.size());
						std::string src_f = mt.rel_file.empty() ? mt.module_name : mt.rel_file;
						verilog::verilog_design_vfs::write_sidecar(root_path.string(), src_f, "toggles.md", mod_tog_md);
					}
					if (!coverage_summary_md.empty()) {
						coverage_summary_md += "\n";
					}
					coverage_summary_md += verilog::verilog_coverage_report::format_toggle_summary_markdown(
					    tog_stats, dat_files.size(), !is_cli);
					if (is_cli && (args_.verbose || tog_stats.size() == 1)) {
						coverage_summary_md += "\n" + detailed_tog_md;
					}
				}
			}
		}
	}

	if (outcomes.size() == 1 && args_.requested_module.empty() && !args_.summary_only) {
		const auto &single = outcomes.front();
		if (single.compile_failed || single.timed_out || single.suite_failed || single.has_fatal) {
			out_ok = false;
			out_summary = single.compile_failed ? "Verilator compilation failed"
			            : single.timed_out      ? "Simulation timed out"
			                                    : "Simulation failed";
			set_failure(ctx, out_summary);
		} else {
			out_ok = true;
			out_summary = "Simulation completed";
			set_success(ctx);
		}
		return single.section_markdown + coverage_summary_md;
	}

	// Multi-testbench or module-targeted summary report
	std::ostringstream report;
	if (!args_.requested_module.empty()) {
		std::string root_mod_label = target_hierarchy.empty() ? args_.requested_module : target_hierarchy.back();
		report << std::format("## Module Verification Report: `{}`{}\n\n",
		                      root_mod_label,
		                      effective_hierarchical ? " (Hierarchical)" : "");
		if (hier_from_project_settings) {
			report << std::format("- **Hierarchy Mode**: Ran with `hierarchical=true` due to project settings for `{}` in `turbostar.json` (pass `hierarchical=false` to override)\n",
			                      root_mod_label);
		}
		if (effective_hierarchical && target_hierarchy.size() > 1) {
			std::string chain;
			for (size_t i = 0; i < target_hierarchy.size(); ++i) {
				if (i > 0) chain += " -> ";
				chain += std::format("`{}`", target_hierarchy[i]);
			}
			report << std::format("- **Bottom-Up Module Order**: {}\n", chain);
		}
	} else {
		report << "## Verilog Test Suite Report\n\n";
	}
	size_t compiled_fresh_count = 0;
	size_t cached_count = 0;
	size_t joined_count = 0;
	for (const auto &cp : compiled_plans) {
		if (cp.cache_hit) ++cached_count;
		else if (cp.joined_in_flight) ++joined_count;
		else ++compiled_fresh_count;
	}
	std::string build_stats = std::format("; {} compiled, {} cached", compiled_fresh_count, cached_count);
	if (joined_count > 0) {
		build_stats += std::format(", {} pre-built", joined_count);
	}

	report << std::format("- **Level Filter**: `{}`\n", args_.level);
	if (completed_count > 0) {
		report << std::format("- **Summary**: **{} Passed**, **{} Info (no assertions)**, **{} Failed** (out of {} testbench run(s){})\n\n",
		                      pass_count, completed_count, fail_count, outcomes.size(), build_stats);
	} else {
		report << std::format("- **Summary**: **{} Passed**, **{} Failed** (out of {} testbench run(s){})\n\n",
		                      pass_count, fail_count, outcomes.size(), build_stats);
	}

	report << "| Testbench | Module(s) | Level | Result | Waveform | vs. Previous |\n";
	report << "| :--- | :--- | :--- | :--- | :--- | :--- |\n";
	for (const auto &o : outcomes) {
		std::string mods_str;
		for (size_t i = 0; i < o.matched_modules.size(); ++i) {
			if (i > 0) mods_str += ", ";
			mods_str += std::format("`{}`", o.matched_modules[i]);
		}
		if (mods_str.empty()) mods_str = "-";
		std::string status_str = o.gate_skipped ? "SKIPPED (internal probe)"
			: (o.compile_failed ? "COMPILE ERROR"
			: (o.timed_out ? "TIMED OUT"
			: (o.suite_failed ? "**FAIL**"
			: (o.suite_passed ? "**PASS**" : "**INFO** (no assertions)"))));
		std::string wave_str = o.effective_dump_rel.empty()
			? "*(none)*"
			: std::format("`{}`", o.effective_dump_rel);
		report << std::format("| `{}` | {} | `{}` | {} | {} | {} |\n",
		                      o.display_tb, mods_str, o.level, status_str, wave_str,
		                      o.compare_status.empty() ? "-" : o.compare_status);
	}

	size_t omitted_passing_sections = 0;
	for (const auto &o : outcomes) {
		bool is_notable = o.compile_failed || o.timed_out || o.has_fatal || o.suite_failed ||
		                  o.completed_no_assertions || o.has_collision ||
		                  o.compare_status.starts_with("DIVERGED") ||
		                  o.compare_status.starts_with("LENGTH") ||
		                  o.compare_status.starts_with("vs lastpass:");
		bool include_section = false;
		if (args_.summary_only) {
			include_section = o.compile_failed || o.timed_out || o.has_fatal || o.suite_failed;
		} else if (args_.verbose || outcomes.size() <= 2) {
			include_section = true;
		} else {
			include_section = is_notable;
		}
		if (include_section) {
			report << "\n---\n\n" << o.section_markdown;
		} else {
			++omitted_passing_sections;
		}
	}
	if (omitted_passing_sections > 0) {
		report << std::format("\n*(Omitted detailed simulation logs for {} passing testbench(es); pass `verbose=true` or `testbench=\"...\"` to inspect full output.)*\n",
		                      omitted_passing_sections);
	}
	if (!coverage_summary_md.empty()) {
		report << coverage_summary_md;
	}

	if (fail_count > 0) {
		out_ok = false;
		out_summary = std::format("{} of {} testbench(es) failed", fail_count, outcomes.size());
		set_failure(ctx, out_summary);
	} else {
		out_ok = true;
		out_summary = std::format("{} passed, {} completed", pass_count, completed_count);
		set_success(ctx, out_summary);
	}
	return report.str();
}

} // namespace tools
