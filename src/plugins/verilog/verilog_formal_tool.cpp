#include "plugins/verilog/verilog_formal_tool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctre.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <vector>

#include "fs_utils.h"
#include "mapped_file.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "plugins/verilog/verilog_design_vfs.h"
#include "plugins/verilog/verilog_formal_mutator.h"
#include "plugins/verilog/verilog_module_scanner.h"

namespace fs = std::filesystem;

namespace tools
{

namespace
{

struct sby_cover_result {
	std::string file;
	int line{0};
	bool reached{false};
	int step{-1};
	std::string snippet;
};

struct sby_assert_failure {
	std::string task;
	std::string file;
	int line{0};
	int step{-1};
	std::string detail;
};

struct sby_task_outcome {
	std::string task;   // "bmc", "prove", "cover"
	std::string status; // "PASS", "FAIL", "UNKNOWN", "ERROR", "TIMEOUT"
	std::string counterexample_vcd_rel;
	std::vector<sby_assert_failure> failures;
	std::vector<sby_cover_result> covers;
};

struct sby_module_outcome {
	std::string module_name;
	std::vector<std::string> formal_files_rel;
	std::string checked_in_sby_rel; // non-empty if a checked-in formal/<mod>.sby exists on disk
	std::vector<std::string> unchecked_outputs;
	bool assumes_without_covers{false};
	std::vector<unpaired_assume_finding> unpaired_assumes;
	int effective_depth{20};
	bool depth_from_pragma{false};
	std::optional<int> pragma_depth;
	std::vector<sby_task_outcome> tasks;
	std::string raw_error;
	std::string sby_script_text;
	std::string full_sby_log;
	std::string loop_diag_md;
	std::string prep_summary;
	std::string preserved_workdir_uri;
	double elapsed_sec{0.0};
	bool timed_out{false};
};

std::atomic<bool> g_depth_pragma_hint_shown{false};
std::atomic<bool> g_timeout_pragma_hint_shown{false};

std::string trim_line_snippet(std::string_view sv)
{
	while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
		sv.remove_suffix(1);
	}
	std::string out;
	out.reserve(sv.size());
	for (char c : sv) {
		if (c == '|') {
			out += "\\|";
		} else {
			out += c;
		}
	}
	constexpr size_t kMaxLen = 100;
	if (out.size() > kMaxLen) {
		return out.substr(0, kMaxLen - 3) + "...";
	}
	return out;
}

fs::path resolve_source_path(std::string_view fname, const fs::path &root_path, std::span<const std::string> all_sources)
{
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
}

std::string read_context_snippet(const fs::path &resolved, int fail_line, std::string &out_kind)
{
	out_kind = "Assertion failed";
	if (resolved.empty() || fail_line <= 0) {
		return "";
	}
	std::string err;
	auto mf = mapped_file::get_cached(resolved.string(), err, /*populate=*/false);
	if (!mf) {
		return "";
	}
	auto lines = mf->lines();
	if (static_cast<size_t>(fail_line) > lines.size()) {
		return "";
	}
	std::string_view fail_sv = lines[static_cast<size_t>(fail_line) - 1];
	if (ctre::search<R"(\bassume\b)">(fail_sv)) {
		out_kind = "Formal `assume` failed";
	} else if (ctre::search<R"(\bassert\b)">(fail_sv)) {
		out_kind = "`assert` failed";
	}
	int s_ln = std::max(1, fail_line - 2);
	int e_ln = std::min(static_cast<int>(lines.size()), fail_line + 2);
	std::ostringstream snip;
	for (int ln = s_ln; ln <= e_ln; ++ln) {
		snip << std::format("{} {:>4}: {}\n",
		                    (ln == fail_line ? "-->" : "   "),
		                    ln,
		                    lines[static_cast<size_t>(ln) - 1]);
	}
	return snip.str();
}

std::string read_single_line_snippet(const fs::path &resolved, int ln)
{
	if (resolved.empty() || ln <= 0) {
		return "";
	}
	std::string err;
	auto mf = mapped_file::get_cached(resolved.string(), err, /*populate=*/false);
	if (!mf) {
		return "";
	}
	auto lines = mf->lines();
	if (static_cast<size_t>(ln) > lines.size()) {
		return "";
	}
	return trim_line_snippet(lines[static_cast<size_t>(ln) - 1]);
}

// Discover bind <target_mod> declarations in formal/*.sv files.
std::map<std::string, std::vector<std::string>> discover_formal_bindings(std::span<const std::string> formal_files)
{
	std::map<std::string, std::vector<std::string>> bindings;
	for (const auto &ff : formal_files) {
		std::string err;
		auto mf = mapped_file::get_cached(ff, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());
		const char *start = clean.data();
		const char *end = clean.data() + clean.size();
		std::set<std::string> targets_in_file;
		while (start < end) {
			auto m = ctre::search<R"(\bbind\s+([a-zA-Z_][a-zA-Z_0-9]*)\b)">(start, end);
			if (!m) {
				break;
			}
			targets_in_file.insert(m.get<1>().to_string());
			start = m.data() + m.size();
		}
		for (const auto &t : targets_in_file) {
			bindings[t].push_back(ff);
		}
	}
	return bindings;
}

std::string find_tool_with_prefix(const fs::path &sby_dir, std::string_view name)
{
	std::error_code ec;
	if (!sby_dir.empty()) {
		fs::path cand = sby_dir / name;
		if (fs::exists(cand, ec) && ::access(cand.c_str(), X_OK) == 0) {
			return cand.string();
		}
	}
	return fs_utils::find_executable(name);
}

std::string detect_smt_solver(const fs::path &sby_dir, std::string_view requested)
{
	if (requested != "auto") {
		std::string exe = (requested == "yices") ? "yices-smt2" : std::string(requested);
		return find_tool_with_prefix(sby_dir, exe).empty() ? "" : std::string(requested);
	}
	if (!find_tool_with_prefix(sby_dir, "bitwuzla").empty()) return "bitwuzla";
	if (!find_tool_with_prefix(sby_dir, "yices-smt2").empty()) return "yices";
	if (!find_tool_with_prefix(sby_dir, "z3").empty()) return "z3";
	return "";
}

bool yosys_supports_slang(const fs::path &sby_dir)
{
	std::string yosys_bin = find_tool_with_prefix(sby_dir, "yosys");
	return verilog::fpga_project_settings::yosys_supports_slang(yosys_bin);
}

bool is_ident_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_ident_start(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

void collect_identifiers(std::string_view expr, std::set<std::string> &out)
{
	size_t i = 0;
	while (i < expr.size()) {
		// Skip string literals
		if (expr[i] == '"') {
			++i;
			while (i < expr.size() && expr[i] != '"') {
				if (expr[i] == '\\' && i + 1 < expr.size()) {
					++i;
				}
				++i;
			}
			if (i < expr.size()) {
				++i;
			}
			continue;
		}
		// Skip sized/based numeric literals (e.g. 8'hFF, 4'b1010, '0)
		if (expr[i] == '\'') {
			++i;
			while (i < expr.size() && is_ident_char(expr[i])) {
				++i;
			}
			continue;
		}
		if (is_ident_start(expr[i])) {
			// Skip system functions/tasks like $past, $rose, $bits (keep their arguments)
			bool is_sys = (i > 0 && expr[i - 1] == '$');
			size_t start = i;
			while (i < expr.size() && is_ident_char(expr[i])) {
				++i;
			}
			if (!is_sys) {
				out.emplace(expr.substr(start, i - start));
			}
			continue;
		}
		++i;
	}
}

// Extracts the balanced parenthesized expression starting at the first '(' at or after pos.
// Returns empty string_view if not found; advances next_pos past the closing ')'.
std::string_view extract_balanced_parens(std::string_view text, size_t pos, size_t &next_pos)
{
	size_t open = text.find('(', pos);
	if (open == std::string_view::npos) {
		next_pos = text.size();
		return {};
	}
	int depth = 0;
	for (size_t i = open; i < text.size(); ++i) {
		if (text[i] == '"') {
			++i;
			while (i < text.size() && text[i] != '"') {
				if (text[i] == '\\' && i + 1 < text.size()) {
					++i;
				}
				++i;
			}
			continue;
		}
		if (text[i] == '(') {
			++depth;
		} else if (text[i] == ')') {
			--depth;
			if (depth == 0) {
				next_pos = i + 1;
				return text.substr(open + 1, i - open - 1);
			}
		}
	}
	next_pos = text.size();
	return {};
}

// Collect identifiers referenced directly in `assert (...)` or `assert property (...)` conditions
// (excluding any trailing `else $error(...)` diagnostic block).
void collect_assert_identifiers(std::string_view clean_sv, std::set<std::string> &out)
{
	size_t pos = 0;
	while (pos < clean_sv.size()) {
		auto m = ctre::search<R"(\bassert\b(?:\s+(?:property|final|#[0-9]+))?\s*\()">(clean_sv.data() + pos,
		                                                                              clean_sv.data() + clean_sv.size());
		if (!m) {
			break;
		}
		size_t match_offset = static_cast<size_t>(m.data() - clean_sv.data());
		size_t paren_pos = match_offset + m.size() - 1;
		size_t next_pos = clean_sv.size();
		std::string_view cond = extract_balanced_parens(clean_sv, paren_pos, next_pos);
		if (!cond.empty()) {
			collect_identifiers(cond, out);
		}
		pos = std::max(next_pos, match_offset + 6);
	}
}

// Collect lhs -> rhs identifier dependencies from assignments (`assign x = ...;`, `x = ...;`, `x <= ...;`)
// and `bind <mod> ... ( .formal_port(actual_expr) );` port remappings in formal property files.
void collect_formal_dependencies(std::string_view clean_sv,
                                 std::string_view module_name,
                                 std::map<std::string, std::set<std::string>> &deps)
{
	// 1. Assignments inside the formal file: <lhs> = <rhs>; or <lhs> <= <rhs>;
	{
		const char *p = clean_sv.data();
		const char *end = clean_sv.data() + clean_sv.size();
		while (p < end) {
			auto m = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*(?:\[[^\]]*\]\s*)?(?:<=|=(?!=))\s*([^;]+);)">(p, end);
			if (!m) {
				break;
			}
			std::string lhs = m.get<1>().to_string();
			std::string_view rhs = m.get<2>().to_view();
			// Skip keywords like `parameter`/`localparam`? Harmless if recorded, but skip `assert`/`assume`/`cover`
			if (lhs != "assert" && lhs != "assume" && lhs != "cover" && lhs != "if" && lhs != "else") {
				collect_identifiers(rhs, deps[lhs]);
			}
			p = m.data() + m.size();
		}
	}

	// 2. Explicit named port mappings in `bind <module_name> ... ( .formal(actual), ... );`
	{
		size_t pos = 0;
		while (pos < clean_sv.size()) {
			auto m = ctre::search<R"(\bbind\s+([a-zA-Z_][a-zA-Z_0-9]*)\b)">(clean_sv.data() + pos,
			                                                                clean_sv.data() + clean_sv.size());
			if (!m) {
				break;
			}
			size_t match_offset = static_cast<size_t>(m.data() - clean_sv.data());
			size_t after = match_offset + m.size();
			if (m.get<1>().to_view() == module_name) {
				// Skip optional `#(...)` parameter override list before port connection list
				size_t semi = clean_sv.find(';', after);
				std::string_view bind_stmt = (semi == std::string_view::npos)
					? clean_sv.substr(after)
					: clean_sv.substr(after, semi - after);
				const char *bp = bind_stmt.data();
				const char *bend = bind_stmt.data() + bind_stmt.size();
				while (bp < bend) {
					auto pm = ctre::search<R"(\.([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(bp, bend);
					if (!pm) {
						break;
					}
					std::string formal_port = pm.get<1>().to_string();
					size_t p_off = static_cast<size_t>(pm.data() - bind_stmt.data()) + pm.size() - 1;
					size_t next_p = bind_stmt.size();
					std::string_view actual_expr = extract_balanced_parens(bind_stmt, p_off, next_p);
					if (!actual_expr.empty()) {
						collect_identifiers(actual_expr, deps[formal_port]);
					}
					bp = bind_stmt.data() + std::max(next_p, static_cast<size_t>(pm.data() - bind_stmt.data()) + 1);
				}
			}
			pos = after;
		}
	}

	// Helper: record `cond_ids` as control-cone dependencies of every assignment LHS inside `body`
	auto add_control_deps_for_body = [&](std::string_view body, const std::set<std::string> &cond_ids) {
		if (cond_ids.empty() || body.empty()) {
			return;
		}
		const char *bp = body.data();
		const char *bend = body.data() + body.size();
		while (bp < bend) {
			auto am = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*(?:\[[^\]]*\]\s*)?(?:<=|=(?!=))\s*[^;]+;)">(bp, bend);
			if (!am) {
				break;
			}
			std::string lhs = am.get<1>().to_string();
			if (lhs != "assert" && lhs != "assume" && lhs != "cover" && lhs != "if" && lhs != "else") {
				deps[lhs].insert(cond_ids.begin(), cond_ids.end());
			}
			bp = am.data() + am.size();
		}
	};

	// 3. Control-cone dependencies from `case`/`casez`/`casex (<expr>) ... endcase`
	{
		size_t pos = 0;
		while (pos < clean_sv.size()) {
			auto cm = ctre::search<R"(\bcase[zx]?\s*\()">(clean_sv.data() + pos, clean_sv.data() + clean_sv.size());
			if (!cm) {
				break;
			}
			size_t match_off = static_cast<size_t>(cm.data() - clean_sv.data());
			size_t paren_pos = match_off + cm.size() - 1;
			size_t body_start = clean_sv.size();
			std::string_view sel_expr = extract_balanced_parens(clean_sv, paren_pos, body_start);
			// Find matching `endcase` (tracking nested case blocks)
			size_t scan = body_start;
			int depth = 1;
			size_t body_end = clean_sv.size();
			while (scan < clean_sv.size() && depth > 0) {
				auto kw = ctre::search<R"(\b(?:case[zx]?|endcase)\b)">(clean_sv.data() + scan, clean_sv.data() + clean_sv.size());
				if (!kw) {
					break;
				}
				size_t kw_off = static_cast<size_t>(kw.data() - clean_sv.data());
				if (kw.to_view() == "endcase") {
					--depth;
					if (depth == 0) {
						body_end = kw_off;
						break;
					}
				} else {
					++depth;
				}
				scan = kw_off + kw.size();
			}
			if (!sel_expr.empty() && body_start < body_end) {
				std::set<std::string> sel_ids;
				collect_identifiers(sel_expr, sel_ids);
				add_control_deps_for_body(clean_sv.substr(body_start, body_end - body_start), sel_ids);
			}
			pos = body_start;
		}
	}

	// 4. Control-cone dependencies from `if (<cond>) <stmt | begin ... end>`
	{
		size_t pos = 0;
		while (pos < clean_sv.size()) {
			auto im = ctre::search<R"(\bif\s*\()">(clean_sv.data() + pos, clean_sv.data() + clean_sv.size());
			if (!im) {
				break;
			}
			size_t match_off = static_cast<size_t>(im.data() - clean_sv.data());
			size_t paren_pos = match_off + im.size() - 1;
			size_t after_cond = clean_sv.size();
			std::string_view cond_expr = extract_balanced_parens(clean_sv, paren_pos, after_cond);
			size_t body_start = after_cond;
			while (body_start < clean_sv.size() && std::isspace(static_cast<unsigned char>(clean_sv[body_start]))) {
				++body_start;
			}
			size_t body_end = body_start;
			if (body_start < clean_sv.size() && clean_sv.substr(body_start).starts_with("begin") &&
			    (body_start + 5 == clean_sv.size() || !std::isalnum(static_cast<unsigned char>(clean_sv[body_start + 5])))) {
				size_t scan = body_start + 5;
				int depth = 1;
				while (scan < clean_sv.size() && depth > 0) {
					auto kw = ctre::search<R"(\b(?:begin|end)\b)">(clean_sv.data() + scan, clean_sv.data() + clean_sv.size());
					if (!kw) {
						break;
					}
					size_t kw_off = static_cast<size_t>(kw.data() - clean_sv.data());
					if (kw.to_view() == "begin") {
						++depth;
					} else {
						--depth;
						if (depth == 0) {
							body_end = kw_off;
							break;
						}
					}
					scan = kw_off + kw.size();
				}
			} else {
				size_t semi = clean_sv.find(';', body_start);
				if (semi != std::string_view::npos) {
					body_end = semi + 1;
				}
			}
			if (!cond_expr.empty() && body_start < body_end) {
				std::set<std::string> cond_ids;
				collect_identifiers(cond_expr, cond_ids);
				add_control_deps_for_body(clean_sv.substr(body_start, body_end - body_start), cond_ids);
			}
			pos = after_cond;
		}
	}
}

} // namespace

std::vector<std::string> verilog_formal_tool::find_unchecked_output_ports(std::string_view module_name,
                                                                          std::span<const std::string> rtl_files,
                                                                          std::span<const std::string> formal_files)
{
	auto ports = verilog::verilog_module_scanner::extract_module_ports(module_name, rtl_files);
	std::vector<std::string> output_ports;
	for (const auto &pt : ports) {
		if (pt.direction == "output" || pt.direction == "inout") {
			output_ports.push_back(pt.name);
		}
	}
	if (output_ports.empty()) {
		return {};
	}

	std::set<std::string> asserted_ids;
	std::map<std::string, std::set<std::string>> deps;

	for (const auto &ff : formal_files) {
		std::string err;
		auto mf = mapped_file::get_cached(ff, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());
		collect_assert_identifiers(clean, asserted_ids);
		collect_formal_dependencies(clean, module_name, deps);
	}

	// Also scan the module's own RTL file for inline `ifdef FORMAL assertions
	auto discovered = verilog::verilog_module_scanner::discover_modules_in_files(rtl_files);
	for (const auto &dm : discovered) {
		if (dm.module_name == module_name && !dm.source_file.empty()) {
			std::string err;
			auto mf = mapped_file::get_cached(dm.source_file, err, /*populate=*/false);
			if (mf && mf->string_view().find("assert") != std::string_view::npos) {
				std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());
				collect_assert_identifiers(clean, asserted_ids);
			}
			break;
		}
	}

	// Propagate asserted identifiers backward through local helper assignments and bind port remappings
	bool changed = true;
	size_t iter = 0;
	while (changed && iter < 16) {
		changed = false;
		++iter;
		std::vector<std::string> to_add;
		for (const auto &id : asserted_ids) {
			auto it = deps.find(id);
			if (it == deps.end()) {
				continue;
			}
			for (const auto &dep_id : it->second) {
				if (!asserted_ids.contains(dep_id)) {
					to_add.push_back(dep_id);
				}
			}
		}
		if (!to_add.empty()) {
			changed = true;
			for (auto &id : to_add) {
				asserted_ids.insert(std::move(id));
			}
		}
	}

	formal_pragma_config pragma = parse_formal_pragmas(formal_files);
	std::vector<std::string> unchecked;
	for (const auto &out_port : output_ports) {
		if (!asserted_ids.contains(out_port) && !pragma.ignore_outputs.contains(out_port)) {
			unchecked.push_back(out_port);
		}
	}
	return unchecked;
}

bool verilog_formal_tool::has_assumes_without_covers(std::span<const std::string> formal_files)
{
	bool has_assume = false;
	bool has_cover = false;
	for (const auto &ff : formal_files) {
		std::string err;
		auto mf = mapped_file::get_cached(ff, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());
		if (!has_assume && ctre::search<R"(\bassume\b(?:\s+(?:property|final|#[0-9]+))?\s*\()">(clean)) {
			has_assume = true;
		}
		if (!has_cover && ctre::search<R"(\bcover\b(?:\s+(?:property|final|#[0-9]+))?\s*\()">(clean)) {
			has_cover = true;
		}
	}
	return has_assume && !has_cover;
}

std::vector<std::string> verilog_formal_tool::find_always_comb_missing_defaults(std::string_view module_name,
                                                                                std::span<const std::string> rtl_files)
{
	std::vector<std::string> findings;
	auto discovered = verilog::verilog_module_scanner::discover_modules_in_files(rtl_files);
	std::string src_file;
	for (const auto &dm : discovered) {
		if (dm.module_name == module_name && !dm.source_file.empty()) {
			src_file = dm.source_file;
			break;
		}
	}
	if (src_file.empty()) {
		return findings;
	}

	std::string err;
	auto mf = mapped_file::get_cached(src_file, err, /*populate=*/false);
	if (!mf) {
		return findings;
	}
	std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());
	std::string_view sv = clean;

	auto count_line = [&](size_t offset) -> size_t {
		size_t ln = 1;
		for (size_t i = 0; i < offset && i < sv.size(); ++i) {
			if (sv[i] == '\n') {
				++ln;
			}
		}
		return ln;
	};

	std::set<std::string> reported;
	size_t pos = 0;
	while (pos < sv.size()) {
		auto am = ctre::search<R"(\balways_comb\s+begin\b)">(sv.data() + pos, sv.data() + sv.size());
		if (!am) {
			break;
		}
		size_t block_start = static_cast<size_t>(am.data() - sv.data()) + am.size();
		size_t scan = block_start;
		int depth = 1;
		size_t block_end = sv.size();
		while (scan < sv.size() && depth > 0) {
			auto kw = ctre::search<R"(\b(?:begin|end)\b)">(sv.data() + scan, sv.data() + sv.size());
			if (!kw) {
				break;
			}
			size_t kw_off = static_cast<size_t>(kw.data() - sv.data());
			if (kw.to_view() == "begin") {
				++depth;
			} else {
				--depth;
				if (depth == 0) {
					block_end = kw_off;
					break;
				}
			}
			scan = kw_off + kw.size();
		}

		std::string_view block = sv.substr(block_start, block_end - block_start);
		// Find the first `case`/`casez`/`casex` or `if` keyword in this always_comb block
		auto first_branch = ctre::search<R"(\b(?:case[zx]?|if)\b)">(block.data(), block.data() + block.size());
		if (first_branch) {
			size_t branch_off = static_cast<size_t>(first_branch.data() - block.data());
			std::string_view preamble = block.substr(0, branch_off);
			std::string_view branched = block.substr(branch_off);

			std::set<std::string> defaulted_lhs;
			{
				const char *p = preamble.data();
				const char *end = preamble.data() + preamble.size();
				while (p < end) {
					auto m = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*(?:\[[^\]]*\]\s*)?=(?!=)\s*[^;]+;)">(p, end);
					if (!m) break;
					defaulted_lhs.insert(m.get<1>().to_string());
					p = m.data() + m.size();
				}
			}

			// Any variable assigned inside the branched region without a top-of-block default
			{
				const char *p = branched.data();
				const char *end = branched.data() + branched.size();
				while (p < end) {
					auto m = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*(?:\[[^\]]*\]\s*)?=(?!=)\s*[^;]+;)">(p, end);
					if (!m) break;
					std::string lhs = m.get<1>().to_string();
					if (lhs != "assert" && lhs != "assume" && lhs != "cover" &&
					    lhs != "if" && lhs != "else" && lhs != "localparam" &&
					    lhs != "integer" && lhs != "int" &&
					    !defaulted_lhs.contains(lhs) && !reported.contains(lhs)) {
						reported.insert(lhs);
						size_t abs_off = block_start + branch_off + static_cast<size_t>(m.data() - branched.data());
						findings.push_back(std::format("`{}` (`{}:{}`)",
						                               lhs, fs::path(src_file).filename().string(), count_line(abs_off)));
					}
					p = m.data() + m.size();
				}
			}
		}

		pos = (block_end < sv.size()) ? block_end + 3 : sv.size();
	}

	return findings;
}

std::vector<unpaired_assume_finding> verilog_formal_tool::audit_assume_guarantee_pairs(
	std::string_view consumer_module,
	std::span<const std::string> rtl_files,
	std::span<const std::string> formal_files,
	const std::string &project_root)
{
	std::vector<unpaired_assume_finding> findings;

	// Helper: blank comments while preserving newlines so 1-based line numbers stay exact.
	auto blank_comments_keep_lines = [](std::string_view raw) -> std::string {
		std::string out(raw);
		size_t i = 0;
		while (i < out.size()) {
			if (out[i] == '"') {
				++i;
				while (i < out.size() && out[i] != '"') {
					if (out[i] == '\\' && i + 1 < out.size()) ++i;
					++i;
				}
				if (i < out.size()) ++i;
			} else if (i + 1 < out.size() && out[i] == '/' && out[i + 1] == '/') {
				while (i < out.size() && out[i] != '\n') {
					out[i++] = ' ';
				}
			} else if (i + 1 < out.size() && out[i] == '/' && out[i + 1] == '*') {
				out[i++] = ' ';
				out[i++] = ' ';
				while (i + 1 < out.size() && !(out[i] == '*' && out[i + 1] == '/')) {
					if (out[i] != '\n') out[i] = ' ';
					++i;
				}
				if (i + 1 < out.size()) {
					out[i++] = ' ';
					out[i++] = ' ';
				}
			} else {
				++i;
			}
		}
		return out;
	};

	auto compact_ws = [](std::string_view sv) -> std::string {
		std::string res;
		res.reserve(sv.size());
		bool in_ws = false;
		for (char c : sv) {
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
				if (!res.empty() && !in_ws) {
					res.push_back(' ');
					in_ws = true;
				}
			} else {
				res.push_back(c);
				in_ws = false;
			}
		}
		while (!res.empty() && res.back() == ' ') res.pop_back();
		return res;
	};

	struct parsed_stmt {
		std::string file_rel;
		int line{0};
		std::string expr;
		std::set<std::string> idents;
	};

	auto has_formal_ok_waiver = [](std::span<const std::string_view> lines, int line_no) -> bool {
		auto line_has_ok = [](std::string_view ln) -> bool {
			size_t cpos = ln.find("//");
			if (cpos == std::string_view::npos) return false;
			std::string comment(ln.substr(cpos + 2));
			std::ranges::transform(comment, comment.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return comment.find("formal-ok") != std::string::npos;
		};
		if (line_no >= 1 && static_cast<size_t>(line_no) <= lines.size() && line_has_ok(lines[static_cast<size_t>(line_no) - 1])) {
			return true;
		}
		// Also accept a `// formal-ok: ...` comment on the immediately preceding line
		if (line_no >= 2 && static_cast<size_t>(line_no - 1) <= lines.size()) {
			std::string_view prev = lines[static_cast<size_t>(line_no) - 2];
			size_t first = prev.find_first_not_of(" \t");
			if (first != std::string_view::npos && prev.substr(first).starts_with("//") && line_has_ok(prev)) {
				return true;
			}
		}
		return false;
	};

	auto collect_keyword_stmts = [&](std::span<const std::string> files, bool is_assume) -> std::vector<parsed_stmt> {
		std::vector<parsed_stmt> stmts;
		std::error_code ec;
		fs::path root_p(project_root);
		for (const auto &ff : files) {
			std::string err;
			auto mf = mapped_file::get_cached(ff, err, /*populate=*/false);
			if (!mf) continue;
			auto raw_lines = mf->lines();
			std::string clean = blank_comments_keep_lines(mf->string_view());
			std::string rel = ff;
			if (!project_root.empty()) {
				fs::path r = fs::relative(ff, root_p, ec);
				if (!ec && !r.empty()) rel = r.generic_string();
				ec.clear();
			}
			size_t pos = 0;
			while (pos < clean.size()) {
				const char *m_data = nullptr;
				size_t m_size = 0;
				if (is_assume) {
					auto m = ctre::search<R"(\bassume\b(?:\s+(?:property|final|#[0-9]+))?\s*\()">(clean.data() + pos, clean.data() + clean.size());
					if (!m) break;
					m_data = m.data();
					m_size = m.size();
				} else {
					auto m = ctre::search<R"(\bassert\b(?:\s+(?:property|final|#[0-9]+))?\s*\()">(clean.data() + pos, clean.data() + clean.size());
					if (!m) break;
					m_data = m.data();
					m_size = m.size();
				}
				size_t match_off = static_cast<size_t>(m_data - clean.data());
				int line_no = 1 + static_cast<int>(std::count(clean.begin(), clean.begin() + static_cast<std::ptrdiff_t>(match_off), '\n'));
				size_t paren_pos = match_off + m_size - 1;
				size_t next_pos = clean.size();
				std::string_view cond = extract_balanced_parens(clean, paren_pos, next_pos);
				if (!cond.empty() && !(is_assume && has_formal_ok_waiver(raw_lines, line_no))) {
					parsed_stmt ps;
					ps.file_rel = rel;
					ps.line = line_no;
					ps.expr = compact_ws(cond);
					collect_identifiers(cond, ps.idents);
					stmts.push_back(std::move(ps));
				}
				pos = std::max(next_pos, match_off + 6);
			}
		}
		return stmts;
	};

	auto bindings = discover_formal_bindings(formal_files);
	auto b_it = bindings.find(std::string(consumer_module));
	if (b_it == bindings.end() || b_it->second.empty()) {
		return findings;
	}

	auto consumer_assumes = collect_keyword_stmts(b_it->second, /*is_assume=*/true);
	if (consumer_assumes.empty()) {
		return findings;
	}

	// Collect declared input ports of consumer_module
	auto c_ports_vec = verilog::verilog_module_scanner::extract_module_ports(consumer_module, rtl_files);
	std::set<std::string> consumer_inputs;
	for (const auto &pt : c_ports_vec) {
		if (pt.direction == "input" || pt.direction == "inout") {
			consumer_inputs.insert(pt.name);
		}
	}
	if (consumer_inputs.empty()) {
		return findings;
	}

	static const std::set<std::string> kResetIdents = {
		"rst", "rst_n", "reset", "reset_n", "areset", "areset_n", "f_past_valid"
	};

	// Pre-filter assumes to only non-reset ones referencing at least one consumer input port
	std::vector<std::pair<parsed_stmt, std::vector<std::string>>> relevant_assumes;
	for (const auto &st : consumer_assumes) {
		bool only_reset = true;
		std::vector<std::string> in_sigs;
		for (const auto &id : st.idents) {
			if (!kResetIdents.contains(id)) {
				only_reset = false;
			}
			if (consumer_inputs.contains(id) && !kResetIdents.contains(id)) {
				in_sigs.push_back(id);
			}
		}
		if (!only_reset && !in_sigs.empty()) {
			relevant_assumes.emplace_back(st, std::move(in_sigs));
		}
	}
	if (relevant_assumes.empty()) {
		return findings;
	}

	// Discover all RTL modules and their port directions to trace parent wiring
	auto discovered = verilog::verilog_module_scanner::discover_modules_in_files(rtl_files);
	std::map<std::string, std::map<std::string, std::string>> all_mod_ports;
	for (const auto &dm : discovered) {
		if (all_mod_ports.contains(dm.module_name)) continue;
		auto pts = verilog::verilog_module_scanner::extract_module_ports(dm.module_name, rtl_files);
		auto &pmap = all_mod_ports[dm.module_name];
		for (const auto &pt : pts) {
			pmap[pt.name] = pt.direction;
		}
	}

	auto is_simple_ident = [](std::string_view sv) -> bool {
		if (sv.empty() || !is_ident_start(sv.front())) return false;
		for (char c : sv) {
			if (!is_ident_char(c)) return false;
		}
		return true;
	};

	// Track wiring per consumer instance so multi-instance modules (e.g. u_fprf + u_cfrf)
	// are audited per instance instead of unioning producer ports across instances, and so
	// parent-module formal guarantees (formal/<parent>_props.sv) can be matched on parent wires.
	struct consumer_instance_wiring {
		std::string parent_mod;
		std::string inst_name;
		std::map<std::string, std::string> port_to_wire;
		std::map<std::string, std::set<std::pair<std::string, std::string>>> port_to_producers;
	};
	std::vector<consumer_instance_wiring> consumer_instances;

	for (const auto &rf : rtl_files) {
		std::string err;
		auto mf = mapped_file::get_cached(rf, err, /*populate=*/false);
		if (!mf) continue;
		// Quick skip if file doesn't mention consumer_module
		if (mf->string_view().find(consumer_module) == std::string_view::npos) {
			continue;
		}
		std::string clean = verilog::verilog_module_scanner::strip_comments(mf->string_view());

		// Find each module ... endmodule block in this file
		size_t mpos = 0;
		while (mpos < clean.size()) {
			auto mm = ctre::search<R"(\bmodule\s+([a-zA-Z_][a-zA-Z_0-9]*)\b)">(clean.data() + mpos, clean.data() + clean.size());
			if (!mm) break;
			std::string parent_mod = mm.get<1>().to_string();
			size_t body_start = static_cast<size_t>(mm.data() - clean.data()) + mm.size();
			auto em = ctre::search<R"(\bendmodule\b)">(clean.data() + body_start, clean.data() + clean.size());
			size_t body_end = em ? static_cast<size_t>(em.data() - clean.data()) : clean.size();
			std::string_view body(clean.data() + body_start, body_end - body_start);
			mpos = em ? (body_end + em.size()) : clean.size();

			if (parent_mod == consumer_module || body.find(consumer_module) == std::string_view::npos) {
				continue;
			}

			// Parse all known submodule instantiations inside this parent module
			struct inst_conns {
				std::string child_mod;
				std::string inst_name;
				std::map<std::string, std::string> conns;
			};
			std::vector<inst_conns> insts;
			for (const auto &[child_mod, _] : all_mod_ports) {
				if (child_mod == parent_mod || body.find(child_mod) == std::string_view::npos) {
					continue;
				}
				size_t ipos = 0;
				while (ipos < body.size()) {
					size_t hit = body.find(child_mod, ipos);
					if (hit == std::string_view::npos) break;
					ipos = hit + child_mod.size();
					// Ensure word boundary around child_mod
					if (hit > 0 && is_ident_char(body[hit - 1])) continue;
					if (ipos < body.size() && is_ident_char(body[ipos])) continue;

					size_t cur = body.find_first_not_of(" \t\r\n", ipos);
					if (cur == std::string_view::npos) break;
					// Skip optional #(...) parameter overrides
					if (body[cur] == '#') {
						size_t after_p = body.size();
						extract_balanced_parens(body, cur + 1, after_p);
						cur = body.find_first_not_of(" \t\r\n", after_p);
						if (cur == std::string_view::npos) break;
					}
					// Expect instance identifier followed by '('
					if (!is_ident_start(body[cur])) continue;
					size_t id_end = cur;
					while (id_end < body.size() && is_ident_char(body[id_end])) ++id_end;
					std::string_view inst_id = body.substr(cur, id_end - cur);
					if (inst_id == "module" || inst_id == "endmodule") continue;
					size_t lp = body.find_first_not_of(" \t\r\n", id_end);
					if (lp == std::string_view::npos || body[lp] != '(') continue;

					size_t after_ports = body.size();
					std::string_view port_blob = extract_balanced_parens(body, lp, after_ports);
					ipos = after_ports;

					inst_conns ic;
					ic.child_mod = child_mod;
					ic.inst_name = std::string(inst_id);
					size_t pidx = 0;
					while (pidx < port_blob.size()) {
						auto pm = ctre::search<R"(\.([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(port_blob.data() + pidx, port_blob.data() + port_blob.size());
						if (!pm) break;
						std::string pname = pm.get<1>().to_string();
						size_t open_p = static_cast<size_t>(pm.data() - port_blob.data()) + pm.size() - 1;
						size_t next_p = port_blob.size();
						std::string_view expr = extract_balanced_parens(port_blob, open_p, next_p);
						size_t s = expr.find_first_not_of(" \t\r\n");
						size_t e = expr.find_last_not_of(" \t\r\n");
						if (s != std::string_view::npos) {
							ic.conns[pname] = std::string(expr.substr(s, e - s + 1));
						}
						pidx = std::max(next_p, open_p + 1);
					}
					if (!ic.conns.empty()) {
						insts.push_back(std::move(ic));
					}
				}
			}

			// Build wire -> driving (child_mod, port) map in this parent
			std::map<std::string, std::vector<std::pair<std::string, std::string>>> wire_drivers;
			for (const auto &ic : insts) {
				const auto &pmap = all_mod_ports[ic.child_mod];
				for (const auto &[pname, expr] : ic.conns) {
					auto dit = pmap.find(pname);
					if (dit != pmap.end() && (dit->second == "output" || dit->second == "inout") && is_simple_ident(expr)) {
						wire_drivers[expr].emplace_back(ic.child_mod, pname);
					}
				}
			}
			for (const auto &ic : insts) {
				if (ic.child_mod != consumer_module) continue;
				consumer_instance_wiring ci;
				ci.parent_mod = parent_mod;
				ci.inst_name = ic.inst_name;
				const auto &pmap = all_mod_ports[ic.child_mod];
				for (const auto &[pname, expr] : ic.conns) {
					auto dit = pmap.find(pname);
					if (dit != pmap.end() && dit->second == "input" && is_simple_ident(expr)) {
						ci.port_to_wire[pname] = expr;
						auto wit = wire_drivers.find(expr);
						if (wit != wire_drivers.end()) {
							for (const auto &drv : wit->second) {
								if (drv.first != consumer_module) {
									ci.port_to_producers[pname].insert(drv);
								}
							}
						}
					}
				}
				consumer_instances.push_back(std::move(ci));
			}
		}
	}

	// Cache producer asserts and state-equality output definitions: port -> (state_var, const_name)
	struct producer_assert_info {
		bool has_formal_files{false};
		std::vector<parsed_stmt> asserts;
		std::map<std::string, std::pair<std::string, std::string>> state_eq_outputs;
	};
	std::map<std::string, producer_assert_info> producer_cache;

	auto get_producer_info = [&](const std::string &pmod) -> const producer_assert_info & {
		auto it = producer_cache.find(pmod);
		if (it != producer_cache.end()) return it->second;
		producer_assert_info info;
		auto pb = bindings.find(pmod);
		if (pb != bindings.end() && !pb->second.empty()) {
			info.has_formal_files = true;
			info.asserts = collect_keyword_stmts(pb->second, /*is_assume=*/false);
			for (const auto &as : info.asserts) {
				// Recognize mutually-exclusive state-equality asserts like:
				// `in_exec == (state_out == ST_EXEC)` or `retire_en == (state_out == ST_RETIRE)`
				if (auto sm = ctre::match<R"(([a-zA-Z_][a-zA-Z_0-9]*)\s*==\s*\(\s*([a-zA-Z_][a-zA-Z_0-9]*)\s*==\s*([a-zA-Z_0-9']+?)\s*\))">(as.expr)) {
					info.state_eq_outputs[sm.get<1>().to_string()] = {sm.get<2>().to_string(), sm.get<3>().to_string()};
				}
			}
		}
		return producer_cache.emplace(pmod, std::move(info)).first->second;
	};

	auto is_mutex_expr = [](std::string_view expr) -> bool {
		if (expr.find("$countones") != std::string_view::npos && expr.find("<= 1") != std::string_view::npos) {
			return true;
		}
		if (ctre::search<R"(!\s*\([^)]*&&[^)]*\))">(expr)) {
			return true;
		}
		return false;
	};

	auto join_backtick = [](const std::set<std::string> &items) -> std::string {
		std::string s;
		bool first = true;
		for (const auto &it : items) {
			if (!first) s += ", ";
			first = false;
			s += std::format("`{}`", it);
		}
		return s;
	};

	auto asserts_cover_signals = [&](const producer_assert_info &pinfo,
	                                 const std::set<std::string> &expected_sigs,
	                                 bool need_mutex) -> bool {
		if (!pinfo.has_formal_files || expected_sigs.empty()) {
			return false;
		}
		// 1. Direct match: any single assert covers all expected_sigs
		for (const auto &as : pinfo.asserts) {
			if (need_mutex && !is_mutex_expr(as.expr)) {
				continue;
			}
			bool covers_all = true;
			for (const auto &ep : expected_sigs) {
				if (!as.idents.contains(ep)) {
					covers_all = false;
					break;
				}
			}
			if (covers_all) {
				return true;
			}
		}
		// 2. Implicit mutual exclusion via distinct state-equality asserts
		if (need_mutex && expected_sigs.size() >= 2) {
			std::string common_var;
			std::set<std::string> seen_consts;
			bool all_state_eq = true;
			for (const auto &ep : expected_sigs) {
				auto sit = pinfo.state_eq_outputs.find(ep);
				if (sit == pinfo.state_eq_outputs.end()) {
					all_state_eq = false;
					break;
				}
				if (common_var.empty()) {
					common_var = sit->second.first;
				} else if (common_var != sit->second.first) {
					all_state_eq = false;
					break;
				}
				if (!seen_consts.insert(sit->second.second).second) {
					all_state_eq = false;
					break;
				}
			}
			if (all_state_eq && seen_consts.size() == expected_sigs.size()) {
				return true;
			}
		}
		return false;
	};

	// Evaluate each consumer assume independently per consumer instance
	const bool multi_instance = (consumer_instances.size() > 1);
	for (const auto &[st, in_sigs] : relevant_assumes) {
		const bool need_mutex = is_mutex_expr(st.expr);
		for (const auto &ci : consumer_instances) {
			std::set<std::string> producers;
			std::map<std::string, std::set<std::string>> producer_ports;
			std::set<std::string> parent_wires;
			bool has_untraced_parent_sig = false;

			for (const auto &sig : in_sigs) {
				if (auto wit = ci.port_to_wire.find(sig); wit != ci.port_to_wire.end()) {
					parent_wires.insert(wit->second);
				}
				auto pit = ci.port_to_producers.find(sig);
				if (pit != ci.port_to_producers.end() && !pit->second.empty()) {
					for (const auto &[pmod, pport] : pit->second) {
						producers.insert(pmod);
						producer_ports[pmod].insert(pport);
					}
				} else if (ci.port_to_wire.contains(sig)) {
					// Signal is wired in parent to glue/mux logic rather than a single sibling submodule output
					has_untraced_parent_sig = true;
				}
			}

			// External / top-level boundary inputs (no driving RTL submodule) are expected to have unpaired assumes.
			if (producers.empty()) {
				continue;
			}

			const std::string inst_tag = multi_instance ? std::format(" (instance `{}`)", ci.inst_name) : "";
			const auto &parent_info = get_producer_info(ci.parent_mod);

			// Parent-module formal assertion covering all connected parent wires satisfies cross-module invariants
			if (asserts_cover_signals(parent_info, parent_wires, need_mutex)) {
				continue;
			}

			if (producers.size() == 1 && !has_untraced_parent_sig) {
				const std::string &pmod = *producers.begin();
				const auto &expected_ports = producer_ports[pmod];
				const auto &pinfo = get_producer_info(pmod);

				if (!pinfo.has_formal_files) {
					findings.push_back({
						std::string(consumer_module),
						st.file_rel,
						st.line,
						st.expr,
						std::format("Producer `{}`{} has no `formal/{}_props.sv` to guarantee {}",
						            pmod, inst_tag, pmod, join_backtick(expected_ports))
					});
					continue;
				}

				if (!asserts_cover_signals(pinfo, expected_ports, need_mutex)) {
					findings.push_back({
						std::string(consumer_module),
						st.file_rel,
						st.line,
						st.expr,
						std::format("Producer `{}`{} has no matching `assert` covering {}",
						            pmod, inst_tag, join_backtick(expected_ports))
					});
				}
			} else {
				// Spans multiple producers (or a producer + parent glue/mux logic): requires parent-level formal coverage
				if (!parent_info.has_formal_files) {
					std::string span_desc = (producers.size() > 1)
					                            ? std::format("multiple producers ({})", join_backtick(producers))
					                            : std::format("producer {} + parent `{}` glue", join_backtick(producers), ci.parent_mod);
					findings.push_back({
						std::string(consumer_module),
						st.file_rel,
						st.line,
						st.expr,
						std::format("Spans {}{} with no parent-level formal `assert`", span_desc, inst_tag)
					});
				}
			}
		}
	}

	return findings;
}

formal_pragma_config verilog_formal_tool::parse_formal_pragmas(std::span<const std::string> formal_files)
{
	formal_pragma_config cfg;

	auto to_lower = [](std::string_view sv) -> std::string {
		std::string s(sv);
		std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	};

	auto parse_int = [](std::string_view sv, int &out) -> bool {
		if (sv.empty()) {
			return false;
		}
		int val = 0;
		bool neg = false;
		size_t i = 0;
		if (sv[0] == '-') {
			neg = true;
			i = 1;
		} else if (sv[0] == '+') {
			i = 1;
		}
		if (i >= sv.size()) {
			return false;
		}
		for (; i < sv.size(); ++i) {
			if (sv[i] < '0' || sv[i] > '9') {
				return false;
			}
			int d = sv[i] - '0';
			if (val > 1000000) {
				val = 1000000;
			} else {
				val = val * 10 + d;
			}
		}
		out = neg ? -val : val;
		return true;
	};

	for (const auto &ff : formal_files) {
		std::string err;
		auto mf = mapped_file::get_cached(ff, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		for (std::string_view line : mf->lines()) {
			if (!line.empty() && line.back() == '\r') {
				line.remove_suffix(1);
			}
			// Trim leading whitespace
			size_t p = line.find_first_not_of(" \t");
			if (p == std::string_view::npos) {
				continue;
			}
			std::string_view sv = line.substr(p);
			if (!sv.starts_with("//")) {
				continue;
			}
			sv.remove_prefix(2);
			p = sv.find_first_not_of(" \t");
			if (p == std::string_view::npos) {
				continue;
			}
			sv = sv.substr(p);
			if (sv.size() < 7 || to_lower(sv.substr(0, 7)) != "formal:") {
				continue;
			}
			sv.remove_prefix(7);

			// Ignore anything after a trailing inline '//' comment
			if (size_t trail = sv.find("//"); trail != std::string_view::npos) {
				sv = sv.substr(0, trail);
			}

			// Parse whitespace-separated key=value pairs (allowing comma-separated lists inside values like ignore_outputs=a,b)
			size_t idx = 0;
			while (idx < sv.size()) {
				size_t tok_start = sv.find_first_not_of(" \t", idx);
				if (tok_start == std::string_view::npos) {
					break;
				}
				size_t tok_end = sv.find_first_of(" \t", tok_start);
				std::string_view tok = (tok_end == std::string_view::npos)
					? sv.substr(tok_start)
					: sv.substr(tok_start, tok_end - tok_start);
				idx = (tok_end == std::string_view::npos) ? sv.size() : tok_end + 1;
				while (!tok.empty() && tok.back() == ',') {
					tok.remove_suffix(1);
				}

				auto add_param_pair = [&](std::string_view pair_sv) {
					size_t peq = pair_sv.find('=');
					if (peq == std::string_view::npos || peq == 0 || peq + 1 >= pair_sv.size()) {
						return;
					}
					std::string_view pk = pair_sv.substr(0, peq);
					std::string_view pv = pair_sv.substr(peq + 1);
					if (!verilog::fpga_project_settings::is_valid_verilog_identifier(pk)) {
						return;
					}
					// Allow safe Verilog numeric/identifier parameter values only (no shell metachars)
					bool val_ok = !pv.empty();
					for (char ch : pv) {
						if (!(std::isalnum(static_cast<unsigned char>(ch)) ||
						      ch == '_' || ch == '\'' || ch == '+' || ch == '-')) {
							val_ok = false;
							break;
						}
					}
					if (val_ok) {
						cfg.parameters[std::string(pk)] = std::string(pv);
					}
				};

				// Support `// formal: param RING_LINES=8` (space-separated keyword + KEY=VAL[,KEY2=VAL2])
				if (to_lower(tok) == "param" || to_lower(tok) == "params") {
					size_t next_s = sv.find_first_not_of(" \t", idx);
					if (next_s != std::string_view::npos) {
						size_t next_e = sv.find_first_of(" \t", next_s);
						std::string_view ptok = (next_e == std::string_view::npos)
						                            ? sv.substr(next_s)
						                            : sv.substr(next_s, next_e - next_s);
						idx = (next_e == std::string_view::npos) ? sv.size() : next_e + 1;
						size_t p_idx = 0;
						while (p_idx < ptok.size()) {
							size_t c_pos = ptok.find(',', p_idx);
							std::string_view item = (c_pos == std::string_view::npos)
							                            ? ptok.substr(p_idx)
							                            : ptok.substr(p_idx, c_pos - p_idx);
							add_param_pair(item);
							if (c_pos == std::string_view::npos) break;
							p_idx = c_pos + 1;
						}
					}
					continue;
				}

				size_t eq = tok.find('=');
				if (eq == std::string_view::npos || eq == 0 || eq + 1 >= tok.size()) {
					continue;
				}
				std::string key = to_lower(tok.substr(0, eq));
				std::string_view raw_val = tok.substr(eq + 1);
				std::string val = to_lower(raw_val);

				if (key == "depth" || key == "steps") {
					int v = 0;
					if (parse_int(val, v)) {
						cfg.depth = std::clamp(v, 1, 500);
					}
				} else if (key == "timeout" || key == "timeout_sec" || key == "timeout_seconds") {
					int v = 0;
					if (parse_int(val, v)) {
						cfg.timeout_sec = std::clamp(v, 5, 3600);
					}
				} else if (key == "solver") {
					if (val == "auto" || val == "bitwuzla" || val == "yices" || val == "z3") {
						cfg.solver = std::move(val);
					}
				} else if (key == "mode") {
					if (val == "bmc" || val == "prove" || val == "cover" ||
					    val == "prove+cover" || val == "bmc+cover" || val == "all") {
						cfg.mode = std::move(val);
					}
				} else if (key == "mutations" || key == "mutation_count") {
					int v = 0;
					if (parse_int(val, v)) {
						cfg.mutations = std::clamp(v, 1, 500);
					}
				} else if (key == "param" || key == "params") {
					// Support `// formal: param=RING_LINES=8` or `// formal: params=RING_LINES=8,NUM_WB=2`
					size_t p_idx = 0;
					while (p_idx < raw_val.size()) {
						size_t c_pos = raw_val.find(',', p_idx);
						std::string_view item = (c_pos == std::string_view::npos)
						                            ? raw_val.substr(p_idx)
						                            : raw_val.substr(p_idx, c_pos - p_idx);
						add_param_pair(item);
						if (c_pos == std::string_view::npos) break;
						p_idx = c_pos + 1;
					}
				} else if (key == "ignore_outputs" || key == "unchecked_ok") {
					// Preserve original signal name case; split comma-separated list
					size_t p_idx = 0;
					while (p_idx < raw_val.size()) {
						size_t c_pos = raw_val.find(',', p_idx);
						std::string_view item = (c_pos == std::string_view::npos)
							? raw_val.substr(p_idx)
							: raw_val.substr(p_idx, c_pos - p_idx);
						if (!item.empty()) {
							cfg.ignore_outputs.emplace(item);
						}
						if (c_pos == std::string_view::npos) break;
						p_idx = c_pos + 1;
					}
				}
			}
		}
	}

	return cfg;
}

void verilog_formal_tool::resolve_module_formal_config(const verilog_formal_args &args,
                                                       const formal_pragma_config &pragma,
                                                       int &out_depth,
                                                       bool &out_depth_from_pragma,
                                                       int &out_timeout_sec,
                                                       std::string &out_solver,
                                                       std::string &out_mode)
{
	if (args.depth_explicit) {
		out_depth = args.depth;
		out_depth_from_pragma = false;
	} else if (pragma.depth.has_value()) {
		out_depth = *pragma.depth;
		out_depth_from_pragma = true;
	} else {
		out_depth = args.depth;
		out_depth_from_pragma = false;
	}

	out_timeout_sec = (!args.timeout_explicit && pragma.timeout_sec.has_value())
		? std::max(args.timeout_sec, *pragma.timeout_sec)
		: args.timeout_sec;

	out_solver = (!args.solver_explicit && pragma.solver.has_value())
		? *pragma.solver
		: args.solver;

	out_mode = (!args.mode_explicit && pragma.mode.has_value())
		? *pragma.mode
		: args.mode;
}

std::string verilog_formal_tool::maybe_format_depth_pragma_hint(int explicit_depth, std::string_view formal_file_rel)
{
	if (explicit_depth == 20 || formal_file_rel.empty()) {
		return "";
	}
	if (g_depth_pragma_hint_shown.exchange(true, std::memory_order_acq_rel)) {
		return "";
	}
	return std::format("\n> [!TIP] Put `// formal: depth={}` at the top of `{}` to make this depth persistent across whole-project `verilog_formal` runs.\n",
	                   explicit_depth, formal_file_rel);
}

std::string verilog_formal_tool::maybe_format_timeout_pragma_hint(int current_timeout_sec, std::string_view formal_file_rel)
{
	if (formal_file_rel.empty() || current_timeout_sec >= 3600) {
		return "";
	}
	if (g_timeout_pragma_hint_shown.exchange(true, std::memory_order_acq_rel)) {
		return "";
	}
	const int suggested = std::min(3600, std::max(current_timeout_sec * 2, 1200));
	return std::format("\n> [!TIP] Put `// formal: timeout={}` (up to `3600`s) at the top of `{}` to extend the per-module timeout persistently across `verilog_formal` runs.\n",
	                   suggested, formal_file_rel);
}

void verilog_formal_tool::reset_session_hints_for_test() noexcept
{
	g_depth_pragma_hint_shown.store(false, std::memory_order_release);
	g_timeout_pragma_hint_shown.store(false, std::memory_order_release);
}

verilog_formal_tool::verilog_formal_tool(verilog_formal_args args)
	: agentlib::llm_tool_action("Running SymbiYosys formal verification"),
	  args_(std::move(args))
{
}

bool verilog_formal_tool::is_valid_git_ref(/* untrusted */ std::string_view ref) noexcept
{
	if (ref.empty() || ref.size() > 128 || ref.front() == '-') {
		return false;
	}
	if (ref.find("..") != std::string_view::npos) {
		return false;
	}
	for (unsigned char c : ref) {
		const bool ok = std::isalnum(c) || c == '_' || c == '.' || c == '/' || c == '~' || c == '^' ||
		                c == '@' || c == '{' || c == '}' || c == '-';
		if (!ok) {
			return false;
		}
	}
	return true;
}

std::filesystem::path verilog_formal_tool::make_unique_formal_workdir(const std::filesystem::path &formal_work_root,
                                                                      std::string_view module_name,
                                                                      std::string_view mode_name)
{
	static std::atomic<uint64_t> s_workdir_seq{0};
	std::string safe_mode;
	safe_mode.reserve(mode_name.size());
	for (unsigned char c : mode_name) {
		safe_mode.push_back((std::isalnum(c) || c == '_') ? static_cast<char>(c) : '_');
	}
	if (safe_mode.empty()) {
		safe_mode = "run";
	}
	const uint64_t seq = s_workdir_seq.fetch_add(1, std::memory_order_relaxed) + 1;
	return formal_work_root / std::format("{}_{}_{}_{}", module_name, safe_mode,
	                                      static_cast<long long>(::getpid()), seq);
}

verilog_formal_tool::scoped_formal_task_lock verilog_formal_tool::acquire_formal_task_locks(
    std::string_view project_root,
    std::string_view module_name,
    std::span<const std::string> tasks)
{
	// Protects the registry of per-(project, module, task) mutexes.
	// Always acquired briefly only to look up/create the shared_ptr<std::mutex> entries,
	// never held while acquiring any individual task mutex (locks are acquired in sorted
	// key order afterward to guarantee deadlock freedom).
	static std::mutex s_task_lock_table_mtx;
	static std::map<std::string, std::shared_ptr<std::mutex>> s_task_locks;

	std::set<std::string> sorted_keys;
	for (const auto &t : tasks) {
		sorted_keys.insert(std::format("{}::{}::{}", project_root, module_name, t));
	}
	if (sorted_keys.empty()) {
		sorted_keys.insert(std::format("{}::{}::default", project_root, module_name));
	}

	scoped_formal_task_lock guard;
	guard.owned_mutexes.reserve(sorted_keys.size());
	guard.locks.reserve(sorted_keys.size());
	{
		std::lock_guard<std::mutex> table_lg(s_task_lock_table_mtx);
		for (const auto &key : sorted_keys) {
			auto &entry = s_task_locks[key];
			if (!entry) {
				entry = std::make_shared<std::mutex>();
			}
			guard.owned_mutexes.push_back(entry);
		}
	}
	for (const auto &mtx : guard.owned_mutexes) {
		guard.locks.emplace_back(*mtx);
	}
	return guard;
}

std::vector<std::pair<std::string, std::string>> verilog_formal_tool::collect_sby_staged_files(
    const fs::path &stage_dir,
    const fs::path &exclude_file)
{
	std::vector<std::pair<std::string, std::string>> out;
	std::error_code ec;
	if (!fs::exists(stage_dir, ec) || !fs::is_directory(stage_dir, ec)) {
		return out;
	}
	for (const auto &entry : fs::recursive_directory_iterator(stage_dir, ec)) {
		if (ec) {
			ec.clear();
			continue;
		}
		if (!entry.is_regular_file(ec) || ec) {
			ec.clear();
			continue;
		}
		if (!exclude_file.empty() && entry.path() == exclude_file) {
			continue;
		}
		// Use lexically_relative so staged symlinks keep their relative path inside `stage_dir`
		// (e.g. `src/x87_cordic_atan.hex`) instead of dereferencing to `../../../../...`.
		fs::path rel_data = entry.path().lexically_relative(stage_dir);
		if (rel_data.empty() || rel_data.is_absolute()) {
			continue;
		}
		bool has_parent = false;
		for (const auto &comp : rel_data) {
			if (comp == "..") {
				has_parent = true;
				break;
			}
		}
		if (has_parent) {
			continue;
		}
		fs::path src_canon = fs::weakly_canonical(entry.path(), ec);
		std::string src_str = (!ec && !src_canon.empty()) ? src_canon.string() : entry.path().string();
		ec.clear();
		out.emplace_back(rel_data.generic_string(), std::move(src_str));
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::pair<std::string, std::string> verilog_formal_tool::parse_smt2_logic_loop_target(std::string_view sby_output)
{
	if (auto m = ctre::search<R"(Found logic loop in module ([^\s!]+)!\s*See cell ([^\s\r\n]+))">(sby_output)) {
		std::string mod = m.get<1>().to_string();
		std::string cell = m.get<2>().to_string();
		while (!cell.empty() && (cell.back() == '.' || cell.back() == ',' || cell.back() == ';')) {
			cell.pop_back();
		}
		if (!mod.empty() && !cell.empty()) {
			return {std::move(mod), std::move(cell)};
		}
	}
	return {};
}

namespace
{

std::string_view extract_diag_section(std::string_view text, std::string_view marker, std::string_view next_marker)
{
	const size_t start = text.find(marker);
	if (start == std::string_view::npos) {
		return {};
	}
	size_t body = start + marker.size();
	if (body < text.size() && text[body] == '\r') ++body;
	if (body < text.size() && text[body] == '\n') ++body;
	if (next_marker.empty()) {
		return text.substr(body);
	}
	const size_t end = text.find(next_marker, body);
	return (end == std::string_view::npos) ? text.substr(body) : text.substr(body, end - body);
}

std::string clean_yosys_id_comment(std::string_view line)
{
	// Yosys 0.71+ emits `connect \A $priv@123  # \A \u_stack.wr_phys_idx` — prefer the readable RHS after `#`.
	if (size_t hash = line.find("  # "); hash != std::string_view::npos) {
		return trim_line_snippet(line.substr(hash + 4));
	}
	return trim_line_snippet(line);
}

std::string summarize_prep_stat_section(std::string_view stat_text)
{
	size_t dffs = 0;
	size_t mems = 0;
	size_t muxes = 0;
	size_t checks = 0;
	size_t anyconsts = 0;
	size_t total_cells = 0;

	size_t pos = 0;
	while (pos < stat_text.size()) {
		size_t nl = stat_text.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos) ? stat_text.substr(pos) : stat_text.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? stat_text.size() : (nl + 1);
		if (auto cm = ctre::search<R"(^\s*(\d+)\s+cells\b)">(line)) {
			try { total_cells = std::stoull(cm.get<1>().to_string()); } catch (...) {}
			continue;
		}
		if (auto tm = ctre::search<R"(^\s*(\d+)\s+(\$[A-Za-z0-9_]+))">(line)) {
			size_t cnt = 0;
			try { cnt = std::stoull(tm.get<1>().to_string()); } catch (...) {}
			std::string_view ctype = tm.get<2>().to_view();
			if (ctype == "$dff" || ctype == "$sdff" || ctype == "$adff" || ctype == "$dffe" ||
			    ctype == "$sdffe" || ctype == "$adffe" || ctype == "$dffsr" || ctype == "$dffsre" ||
			    ctype == "$ff") {
				dffs += cnt;
			} else if (ctype == "$mem_v2" || ctype == "$mem") {
				mems += cnt;
			} else if (ctype == "$mux" || ctype == "$pmux" || ctype == "$bmux" || ctype == "$demux") {
				muxes += cnt;
			} else if (ctype == "$check" || ctype == "$assert" || ctype == "$cover" || ctype == "$assume") {
				checks += cnt;
			} else if (ctype == "$anyconst" || ctype == "$anyseq") {
				anyconsts += cnt;
			}
		}
	}
	if (total_cells == 0 && dffs == 0 && mems == 0 && muxes == 0 && checks == 0 && anyconsts == 0) {
		return {};
	}
	std::string out = std::format("total={} cells (`$dff*`={}, `$mem_v2`={}, `$mux*`={}, `$check`={}",
	                              total_cells, dffs, mems, muxes, checks);
	if (anyconsts > 0) {
		out += std::format(", `$anyconst/$anyseq`={}", anyconsts);
	}
	out += ")";
	return out;
}

} // namespace

std::string verilog_formal_tool::format_smt2_loop_diagnostics(std::string_view module_name,
                                                              std::string_view cell_name,
                                                              std::string_view yosys_diag_output,
                                                              std::string_view project_root)
{
	const std::string_view cell_sec = extract_diag_section(yosys_diag_output, "=== CELL_DUMP ===", "=== MEM_V2_DUMP ===");
	const std::string_view mem_sec = extract_diag_section(yosys_diag_output, "=== MEM_V2_DUMP ===", "=== PREP_STAT ===");
	const std::string_view stat_sec = extract_diag_section(yosys_diag_output, "=== PREP_STAT ===", "=== TRUE_SCC ===");
	const std::string_view true_scc_sec = extract_diag_section(yosys_diag_output, "=== TRUE_SCC ===", "=== ALL_SCC ===");
	const std::string_view all_scc_sec = extract_diag_section(yosys_diag_output, "=== ALL_SCC ===", "");

	// Parse target cell type, src, and port connections
	std::string cell_type;
	std::string cell_src;
	std::vector<std::string> cell_conns;
	{
		size_t pos = 0;
		while (pos < cell_sec.size()) {
			size_t nl = cell_sec.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? cell_sec.substr(pos) : cell_sec.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? cell_sec.size() : (nl + 1);
			if (auto sm = ctre::search<R"re(attribute\s+\\src\s+"([^"]+)")re">(line)) {
				if (cell_src.empty()) {
					cell_src = sm.get<1>().to_string();
					if (!project_root.empty()) {
						// Trim any trailing `|...` and make path relative when possible
						if (size_t bar = cell_src.find('|'); bar != std::string::npos) {
							cell_src = cell_src.substr(0, bar);
						}
						if (size_t col = cell_src.rfind(':'); col != std::string::npos) {
							std::string rel = fs_utils::make_relative_to_project(cell_src.substr(0, col), std::string(project_root));
							cell_src = rel + cell_src.substr(col);
						}
					}
				}
			} else if (auto cm = ctre::search<R"(^\s*cell\s+(\S+)\s+(.+)$)">(line)) {
				cell_type = cm.get<1>().to_string();
				std::string rest = clean_yosys_id_comment(cm.get<2>().to_view());
				if (size_t sp = rest.find(' '); cell_type.starts_with("$pub@") && sp != std::string::npos) {
					cell_type = rest.substr(0, sp);
				}
			} else if (line.find("connect ") != std::string_view::npos && cell_conns.size() < 12) {
				std::string cleaned = clean_yosys_id_comment(line);
				if (cleaned.starts_with("connect ")) cleaned.erase(0, 8);
				cell_conns.push_back(std::move(cleaned));
			}
		}
	}

	// Parse true SCC count (`bmuxmap; demuxmap; scc`)
	int true_scc_count = -1;
	std::vector<std::string> true_scc_lines;
	{
		size_t pos = 0;
		while (pos < true_scc_sec.size()) {
			size_t nl = true_scc_sec.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? true_scc_sec.substr(pos) : true_scc_sec.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? true_scc_sec.size() : (nl + 1);
			if (auto m = ctre::search<R"(Found (\d+) SCCs)">(line)) {
				try { true_scc_count = std::stoi(m.get<1>().to_string()); } catch (...) {}
			} else if (line.find("Found an SCC") != std::string_view::npos ||
			           line.find("  cell ") != std::string_view::npos ||
			           line.find("  wire ") != std::string_view::npos) {
				if (true_scc_lines.size() < 16) {
					true_scc_lines.push_back(clean_yosys_id_comment(line));
				}
			}
		}
	}

	// Parse $mem_v2 cells (MEMID / hdlname, RD_PORTS, WR_PORTS, RD_ADDR, src)
	struct mem_v2_info {
		std::string name;
		std::string src;
		std::string rd_ports;
		std::string wr_ports;
		std::string rd_addr;
	};
	std::vector<mem_v2_info> mems;
	{
		mem_v2_info cur;
		bool in_mem = false;
		size_t pos = 0;
		while (pos < mem_sec.size()) {
			size_t nl = mem_sec.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? mem_sec.substr(pos) : mem_sec.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? mem_sec.size() : (nl + 1);
			if (auto sm = ctre::search<R"re(attribute\s+\\src\s+"([^"]+)")re">(line)) {
				if (!in_mem) cur.src = sm.get<1>().to_string();
			} else if (auto hm = ctre::search<R"re(attribute\s+\\hdlname\s+"([^"]+)")re">(line)) {
				if (!in_mem) cur.name = hm.get<1>().to_string();
			} else if (line.find("cell $mem_v2 ") != std::string_view::npos ||
			           line.find("# \\$mem_v2") != std::string_view::npos) {
				in_mem = true;
			} else if (in_mem) {
				if (auto mm = ctre::search<R"re(parameter\s+\\MEMID\s+"([^"]+)")re">(line)) {
					if (cur.name.empty()) cur.name = mm.get<1>().to_string();
				} else if (auto rp = ctre::search<R"(parameter\s+\\RD_PORTS\s+(\d+))">(line)) {
					cur.rd_ports = rp.get<1>().to_string();
				} else if (auto wp = ctre::search<R"(parameter\s+\\WR_PORTS\s+(\d+))">(line)) {
					cur.wr_ports = wp.get<1>().to_string();
				} else if (line.find("connect \\RD_ADDR ") != std::string_view::npos) {
					cur.rd_addr = clean_yosys_id_comment(line);
					if (cur.rd_addr.starts_with("connect \\RD_ADDR ")) {
						cur.rd_addr.erase(0, 17);
					}
				} else if (trim_line_snippet(line) == "end") {
					if (!cur.name.empty() || !cur.rd_ports.empty()) {
						if (cur.name.starts_with("\\")) cur.name.erase(cur.name.begin());
						mems.push_back(std::move(cur));
					}
					cur = mem_v2_info{};
					in_mem = false;
				}
			}
		}
	}

	// Parse `scc -all_cell_types` cycle hints (captures $mem_v2 cells participating in the write_smt2 cycle)
	std::vector<std::string> all_scc_lines;
	{
		size_t pos = 0;
		while (pos < all_scc_sec.size()) {
			size_t nl = all_scc_sec.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? all_scc_sec.substr(pos) : all_scc_sec.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? all_scc_sec.size() : (nl + 1);
			if (line.find("Found an SCC") != std::string_view::npos ||
			    line.find("$mem_v2") != std::string_view::npos ||
			    line.find(cell_name) != std::string_view::npos) {
				if (all_scc_lines.size() < 10) {
					all_scc_lines.push_back(clean_yosys_id_comment(line));
				}
			}
		}
	}

	std::ostringstream md;
	md << std::format("\n#### Automatic `smt2` Logic-Loop Diagnosis (`{}` / cell `{}`)\n", module_name, cell_name);
	if (!cell_type.empty() || !cell_src.empty()) {
		md << std::format("- **Failing Cell (`{}`)**: type `{}`", cell_name, cell_type.empty() ? "unknown" : cell_type);
		if (!cell_src.empty()) {
			md << std::format(" at `{}`", cell_src);
		}
		md << "\n";
	}
	if (!cell_conns.empty()) {
		md << "- **Connected Signals**: ";
		for (size_t i = 0; i < cell_conns.size(); ++i) {
			if (i > 0) md << ", ";
			md << std::format("`{}`", cell_conns[i]);
		}
		md << "\n";
	}
	const std::string prep_sum = summarize_prep_stat_section(stat_sec);
	if (!prep_sum.empty()) {
		md << std::format("- **`prep` Cell Summary**: {}\n", prep_sum);
	}

	if (true_scc_count == 0) {
		md << "- **True Combinational Loop Check (`bmuxmap; demuxmap; scc`)**: **0 SCCs** — *No true combinational loop exists!* "
		      "This is a **`write_smt2` false loop** (commonly caused by a multi-port `$mem_v2` cell where one async read port "
		      "feeds another port's address/write/enable signals, since `write_smt2` treats all ports of a `$mem_v2` as a single vertex).\n";
		if (!mems.empty()) {
			md << "- **`$mem_v2` Memories in Module**:\n";
			const size_t show_m = std::min<size_t>(mems.size(), 6);
			for (size_t i = 0; i < show_m; ++i) {
				const auto &m = mems[i];
				md << std::format("  - `{}` (RD_PORTS={}, WR_PORTS={}",
				                  m.name.empty() ? "$mem_v2" : m.name,
				                  m.rd_ports.empty() ? "?" : m.rd_ports,
				                  m.wr_ports.empty() ? "?" : m.wr_ports);
				if (!m.src.empty()) md << std::format(", src=`{}`", m.src);
				if (!m.rd_addr.empty()) md << std::format(", `RD_ADDR`=`{}`", m.rd_addr);
				md << ")\n";
			}
		}
		if (!all_scc_lines.empty()) {
			md << "- **Dependency Cycle (`scc -all_cell_types`)**: ";
			for (size_t i = 0; i < all_scc_lines.size(); ++i) {
				if (i > 0) md << "; ";
				md << std::format("`{}`", all_scc_lines[i]);
			}
			md << "\n";
		}
		md << "- **Fix Hint**: Hoist the `$mem_v2` address/write-index expression outside branches that depend on another async read port "
		      "of the same array, OR prevent `$mem_v2` collection on small register arrays (use a packed array `logic [N-1:0][W-1:0]` "
		      "or `(* logic_memory *)`).\n";
	} else if (true_scc_count > 0) {
		md << std::format("- **True Combinational Loop Check (`bmuxmap; demuxmap; scc`)**: **{} real SCC(s) found**:\n",
		                  true_scc_count);
		for (const auto &l : true_scc_lines) {
			md << std::format("  - `{}`\n", l);
		}
	}
	return md.str();
}

bool verilog_formal_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_formal_tool::execute(agentlib::tool_context &ctx)
{
	std::string target_label = args_.requested_module.empty() ? "all modules" : args_.requested_module;
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	const bool wants_parallel =
	    (args_.mode == "mutate" || args_.mode == "gaps" || args_.mode == "git_equiv" ||
	     args_.requested_module.empty() || args_.mode == "all" ||
	     args_.mode == "prove+cover" || args_.mode == "bmc+cover");
	const auto concurrency_hint = wants_parallel
	                                  ? agentlib::task_concurrency_hint::dynamic()
	                                  : agentlib::task_concurrency_hint::sequential();

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
		"formal", "verilog_formal", target_label, effective_wait, wait_is_default, ctx,
		[self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
			agentlib::tool_context worker_ctx;
			worker_ctx.fs_security = fs_sec;
			worker_ctx.is_cli_mode = is_cli;
			verilog_formal_tool worker_tool(self_args);
			bool ok = true;
			out_result = worker_tool.execute_with_handle(worker_ctx, handle, ok, out_summary);
			return ok;
		},
		concurrency_hint);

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

std::string verilog_formal_tool::execute_with_handle(agentlib::tool_context &ctx,
                                                     agentlib::background_task_handle &handle,
                                                     bool &out_ok,
                                                     std::string &out_summary)
{
	out_ok = false;
	std::error_code ec;
	std::string project_root = ctx.fs_security.get_working_directory();
	if (project_root.empty()) {
		project_root = fs::current_path(ec).string();
	}
	fs::path root_path = fs::weakly_canonical(project_root, ec);
	if (ec) {
		root_path = project_root;
		ec.clear();
	}

	verilog::fpga_target_config cfg;
	std::string cfg_err;
	verilog::fpga_project_settings::load_from_project(project_root, cfg, cfg_err);

	// 1. Locate sby (fpga.sby_path in turbostar.json, then $PATH with ~/ expansion)
	std::string sby_bin;
	if (!cfg.sby_path.empty()) {
		sby_bin = fs_utils::find_executable(cfg.sby_path);
	}
	if (sby_bin.empty()) {
		sby_bin = fs_utils::find_executable("sby");
	}
	if (sby_bin.empty()) {
		set_failure(ctx, "sby not found in PATH");
		return "Error: `sby` (SymbiYosys) was not found in PATH or `fpga.sby_path`.\n"
		       "Install OSS CAD Suite (which includes `sby`, `yosys` with `slang`, and `bitwuzla`/`z3`) "
		       "and add its `bin/` directory to PATH, or set `\"sby_path\"` under `\"fpga\"` in `turbostar.json`.";
	}

	fs::path sby_dir = fs::path(sby_bin).parent_path();
	std::string solver = detect_smt_solver(sby_dir, args_.solver);
	if (solver.empty()) {
		set_failure(ctx, "No SMT solver found for sby");
		return std::format("Error: No compatible SMT solver found (requested: `{}`). "
		                   "Install `bitwuzla`, `yices-smt2`, or `z3` alongside `sby`.",
		                   args_.solver);
	}

	// 2. Discover RTL files and formal/*_props.sv bindings
	fs::path scan_root = cfg.sv_path.empty()
		? (root_path / verilog::fpga_project_settings::detect_sv_path(project_root))
		: (root_path / cfg.sv_path);
	if (!fs::exists(scan_root, ec)) {
		scan_root = root_path;
		ec.clear();
	}
	std::vector<std::string> rtl_files = verilog::verilog_module_scanner::find_synthesizable_files(scan_root);
	std::vector<std::string> formal_files = verilog::verilog_module_scanner::find_formal_files(root_path);
	auto discovered_mods = verilog::verilog_module_scanner::discover_modules_in_files(rtl_files);
	auto bindings = discover_formal_bindings(formal_files);

	// 2a. Git-backed sequential equivalence checking (`mode="git_equiv"`)
	// Compares working-tree RTL of target module(s) against `args_.git_ref` (default "HEAD")
	// using a flattened Yosys miter + SymbiYosys `prove` (basecase + k-induction), requiring zero `*_props.sv`.
	if (args_.mode == "git_equiv") {
		if (!is_valid_git_ref(args_.git_ref)) {
			set_failure(ctx, "Invalid git_ref");
			return std::format("Error: Invalid `git_ref` '{}'.", args_.git_ref);
		}

		std::string git_bin = fs_utils::find_executable("git");
		if (git_bin.empty()) {
			set_failure(ctx, "git not found in PATH");
			return "Error: `git` executable was not found in PATH (required for `mode=\"git_equiv\"`).";
		}

		auto trim_first_line = [](std::string_view s) -> std::string {
			size_t nl = s.find('\n');
			std::string_view line = (nl == std::string_view::npos) ? s : s.substr(0, nl);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
				line.remove_suffix(1);
			}
			return std::string(line);
		};

		// Resolve git repository root (project_root may be a subdirectory of a larger repo)
		std::string toplevel_out = fs_utils::execute_command_sync(
		    std::format("{} -C {} rev-parse --show-toplevel 2>&1",
		                fs_utils::escape_shell_arg(git_bin),
		                fs_utils::escape_shell_arg(root_path.string())),
		    10, [&handle]() { return handle.is_cancelled(); });
		if (toplevel_out.find("Process exited with code 0") == std::string::npos) {
			set_failure(ctx, "Not a git repository");
			return std::format("Error: `{}` is not inside a git repository (required for `mode=\"git_equiv\"`).",
			                   root_path.string());
		}
		fs::path git_root(trim_first_line(toplevel_out));

		// Verify git_ref resolves to a valid commit and capture its short SHA
		std::string rev_out = fs_utils::execute_command_sync(
		    std::format("{} -C {} rev-parse --short --verify {} 2>&1",
		                fs_utils::escape_shell_arg(git_bin),
		                fs_utils::escape_shell_arg(git_root.string()),
		                fs_utils::escape_shell_arg(args_.git_ref + "^{commit}")),
		    10, [&handle]() { return handle.is_cancelled(); });
		if (rev_out.find("Process exited with code 0") == std::string::npos) {
			set_failure(ctx, "Invalid git_ref commit");
			return std::format("Error: Git revision `{}` could not be resolved to a commit.\n{}",
			                   args_.git_ref, trim_first_line(rev_out));
		}
		std::string resolved_sha = trim_first_line(rev_out);

		// Compute scan_root relative to git_root for `git archive` / `git diff`
		fs::path canon_git_root = fs::weakly_canonical(git_root, ec);
		ec.clear();
		fs::path canon_scan_root = fs::weakly_canonical(scan_root, ec);
		ec.clear();
		fs::path scan_rel = fs::relative(canon_scan_root, canon_git_root, ec);
		std::string scan_rel_str = (!ec && !scan_rel.empty() && scan_rel != "." && !scan_rel.generic_string().starts_with(".."))
		                               ? scan_rel.generic_string()
		                               : std::string(".");
		ec.clear();

		// Determine target modules: explicit `module`, or auto-discover modified RTL files vs git_ref
		std::vector<std::string> equiv_targets;
		if (!args_.requested_module.empty()) {
			std::string resolved_mod =
			    verilog::verilog_module_scanner::resolve_module_name(args_.requested_module, "", rtl_files);
			equiv_targets.push_back(resolved_mod.empty() ? args_.requested_module : resolved_mod);
		} else {
			std::string diff_cmd = std::format("{} -C {} diff --name-only {} -- {} 2>&1",
			                                   fs_utils::escape_shell_arg(git_bin),
			                                   fs_utils::escape_shell_arg(canon_git_root.string()),
			                                   fs_utils::escape_shell_arg(args_.git_ref),
			                                   fs_utils::escape_shell_arg(scan_rel_str));
			std::string diff_out = fs_utils::execute_command_sync(diff_cmd, 15, [&handle]() { return handle.is_cancelled(); });
			std::set<std::string> modified_canon;
			std::istringstream diss(diff_out);
			std::string dline;
			while (std::getline(diss, dline)) {
				if (!dline.empty() && dline.back() == '\r') dline.pop_back();
				if (dline.empty() || dline.starts_with("Process exited with code")) continue;
				if (dline.ends_with(".sv") || dline.ends_with(".v")) {
					fs::path full = fs::weakly_canonical(canon_git_root / dline, ec);
					if (!ec) modified_canon.insert(full.string());
					ec.clear();
				}
			}
			for (const auto &dm : discovered_mods) {
				fs::path full = fs::weakly_canonical(dm.source_file, ec);
				ec.clear();
				if (modified_canon.contains(full.string()) &&
				    std::find(equiv_targets.begin(), equiv_targets.end(), dm.module_name) == equiv_targets.end()) {
					equiv_targets.push_back(dm.module_name);
				}
			}
			if (equiv_targets.empty()) {
				out_ok = true;
				out_summary = std::format("No modified RTL modules vs {} ({})", args_.git_ref, resolved_sha);
				set_success(ctx, out_summary);
				return std::format("# Git Equivalence Check (`{}` @ `{}`)\n\n"
				                   "No synthesizable RTL files under `{}` differ from `{}` (`{}`) — working tree is trivially equivalent.\n",
				                   args_.git_ref, resolved_sha, scan_rel_str, args_.git_ref, resolved_sha);
			}
		}

		// Extract golden RTL tree from git_ref into an isolated temp dir (never touching working tree)
		static std::atomic<uint64_t> eq_seq{0};
		fs::path eq_work = fs::path(fs_utils::get_project_tmp_dir()) /
		                   std::format("formal_git_equiv_{}_{}", static_cast<long>(getpid()),
		                               eq_seq.fetch_add(1, std::memory_order_relaxed));
		fs::create_directories(eq_work, ec);
		struct scoped_eq_cleanup {
			fs::path dir;
			~scoped_eq_cleanup()
			{
				if (!dir.empty()) {
					std::error_code rm_ec;
					fs::remove_all(dir, rm_ec);
				}
			}
		} eq_cleanup{eq_work};

		fs::path gold_tree = eq_work / "gold_tree";
		fs::create_directories(gold_tree, ec);
		std::string archive_cmd =
		    (scan_rel_str == ".")
		        ? std::format("{} -C {} archive {} | tar -x -C {} 2>&1",
		                      fs_utils::escape_shell_arg(git_bin),
		                      fs_utils::escape_shell_arg(canon_git_root.string()),
		                      fs_utils::escape_shell_arg(args_.git_ref),
		                      fs_utils::escape_shell_arg(gold_tree.string()))
		        : std::format("{} -C {} archive {} -- {} | tar -x -C {} 2>&1",
		                      fs_utils::escape_shell_arg(git_bin),
		                      fs_utils::escape_shell_arg(canon_git_root.string()),
		                      fs_utils::escape_shell_arg(args_.git_ref),
		                      fs_utils::escape_shell_arg(scan_rel_str),
		                      fs_utils::escape_shell_arg(gold_tree.string()));
		std::string arch_out = fs_utils::execute_command_sync(archive_cmd, 30, [&handle]() { return handle.is_cancelled(); });
		if (arch_out.find("Process exited with code 0") == std::string::npos) {
			set_failure(ctx, "git archive failed");
			return std::format("Error: Failed to extract RTL from git revision `{}`:\n{}", args_.git_ref, arch_out);
		}

		fs::path gold_scan_root = (scan_rel_str == ".") ? gold_tree : (gold_tree / scan_rel_str);
		if (!fs::exists(gold_scan_root, ec)) {
			gold_scan_root = gold_tree;
			ec.clear();
		}
		std::vector<std::string> gold_rtl_files = verilog::verilog_module_scanner::find_synthesizable_files(gold_scan_root);
		auto gold_discovered = verilog::verilog_module_scanner::discover_modules_in_files(gold_rtl_files);

		const bool use_slang_eq = yosys_supports_slang(sby_dir);
		const char *cur_path_env = std::getenv("PATH");
		std::string path_prefix = sby_dir.string();
		if (cur_path_env && *cur_path_env) {
			path_prefix += ":";
			path_prefix += cur_path_env;
		}

		auto sanitize_stage_name = [](std::string name) -> std::string {
			for (char &ch : name) {
				unsigned char uc = static_cast<unsigned char>(ch);
				if (!std::isalnum(uc) && ch != '_' && ch != '.' && ch != '-') {
					ch = '_';
				}
			}
			return name;
		};

		std::ostringstream report;
		report << std::format("# Git Equivalence Check (`working tree` vs `{}` @ `{}`)\n\n", args_.git_ref, resolved_sha);
		report << std::format("- **Frontend**: `{}` | **Solver**: `{}` | **Depth**: {}\n\n",
		                      use_slang_eq ? "read_slang" : "read_verilog -sv", solver, args_.depth);
		report << "| Module | Verdict | Proof Type | Time | Notes |\n";
		report << "| :--- | :---: | :--- | :---: | :--- |\n";

		size_t eq_pass = 0;
		size_t eq_fail = 0;
		std::ostringstream details;

		struct equiv_mod_outcome {
			bool passed{false};
			std::string row_md;
			std::string detail_md;
		};

		auto check_one_equiv = [&](size_t mi) -> equiv_mod_outcome {
			equiv_mod_outcome res;
			std::error_code lec;
			const std::string &mod = equiv_targets[mi];

			auto collect_hier_sources = [](const std::string &target_m,
			                               const std::vector<std::string> &all_rtl,
			                               const std::vector<verilog::discovered_module> &all_mods) {
				return verilog::verilog_module_scanner::collect_hierarchy_sources(target_m, all_rtl, all_mods);
			};

			std::vector<std::string> work_sources = collect_hier_sources(mod, rtl_files, discovered_mods);
			std::vector<std::string> gold_sources = collect_hier_sources(mod, gold_rtl_files, gold_discovered);

			if (work_sources.empty()) {
				res.row_md = std::format("| `{}` | **ERROR** | - | 0.0s | Module not found in working tree |\n", mod);
				return res;
			}
			if (gold_sources.empty()) {
				res.row_md = std::format("| `{}` | **ERROR** | - | 0.0s | Module did not exist at `{}` |\n", mod, args_.git_ref);
				return res;
			}

			// Pre-flight port signature check (names, directions, bit widths)
			auto work_ports = verilog::verilog_module_scanner::extract_module_ports(mod, work_sources);
			auto gold_ports = verilog::verilog_module_scanner::extract_module_ports(mod, gold_sources);
			if (!work_ports.empty() && !gold_ports.empty()) {
				std::map<std::string, verilog::module_port_info> wmap, gmap;
				for (const auto &p : work_ports) wmap[p.name] = p;
				for (const auto &p : gold_ports) gmap[p.name] = p;
				std::vector<std::string> port_diffs;
				for (const auto &[pname, gp] : gmap) {
					auto wit = wmap.find(pname);
					if (wit == wmap.end()) {
						port_diffs.push_back(std::format("removed port `{}` ({})", pname, gp.direction));
					} else if (wit->second.direction != gp.direction) {
						port_diffs.push_back(std::format("port `{}` direction changed ({} -> {})",
						                                 pname, gp.direction, wit->second.direction));
					}
				}
				for (const auto &[pname, wp] : wmap) {
					if (!gmap.contains(pname)) {
						port_diffs.push_back(std::format("added port `{}` ({})", pname, wp.direction));
					}
				}
				if (!port_diffs.empty()) {
					std::string diff_summary = port_diffs.front();
					if (port_diffs.size() > 1) {
						diff_summary += std::format(" (+{} more)", port_diffs.size() - 1);
					}
					res.row_md = std::format("| `{}` | **PORT MISMATCH** | pre-flight | 0.0s | {} |\n", mod, diff_summary);
					res.detail_md += std::format("\n### `{}` — Port Signature Mismatch\n", mod);
					for (const auto &d : port_diffs) {
						res.detail_md += std::format("- {}\n", d);
					}
					return res;
				}
			}

			// Stage golden and working-tree files with disjoint prefixes (`gold_*` vs `work_*`) in SBY `[files]`
			fs::path mod_dir = eq_work / std::format("mod_{}", mod);
			fs::create_directories(mod_dir, lec);
			fs::path sby_file = mod_dir / "equiv.sby";

			std::vector<std::pair<std::string, std::string>> staged_files;
			std::string gold_args;
			std::string work_args;
			size_t g_idx = 0;
			for (const auto &gf : gold_sources) {
				std::string sname = std::format("gold_{}_{}", ++g_idx, sanitize_stage_name(fs::path(gf).filename().string()));
				gold_args += " " + sname;
				staged_files.emplace_back(sname, fs::weakly_canonical(gf, lec).string());
				lec.clear();
			}
			size_t w_idx = 0;
			for (const auto &wf : work_sources) {
				std::string sname = std::format("work_{}_{}", ++w_idx, sanitize_stage_name(fs::path(wf).filename().string()));
				work_args += " " + sname;
				staged_files.emplace_back(sname, fs::weakly_canonical(wf, lec).string());
				lec.clear();
			}

			// Stage any $readmemh/$readmemb data files referenced by working-tree or golden sources
			fs::path readmem_dir = mod_dir / "readmem";
			fs::create_directories(readmem_dir, lec);
			verilog::verilog_module_scanner::stage_readmem_files(gold_sources, readmem_dir, gold_tree.string());
			verilog::verilog_module_scanner::stage_readmem_files(work_sources, readmem_dir, project_root);

			std::string param_slang;
			for (const auto &[pk, pv] : args_.parameters) {
				param_slang += std::format(" -G {}={}", pk, pv);
			}
			const auto gold_inc_dirs = verilog::fpga_project_settings::collect_include_dirs(
			    gold_tree.string(), cfg.sv_path, gold_sources);
			const auto work_inc_dirs = verilog::fpga_project_settings::collect_include_dirs(
			    project_root, cfg.sv_path, work_sources);
			const std::string gold_inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(gold_inc_dirs);
			const std::string work_inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(work_inc_dirs);

			{
				std::ofstream sf(sby_file, std::ios::binary | std::ios::trunc);
				sf << "[options]\n";
				sf << "mode prove\n";
				sf << std::format("depth {}\n\n", args_.depth);
				sf << "[engines]\n";
				sf << std::format("smtbmc {}\n\n", solver);
				sf << "[script]\n";
				if (use_slang_eq) {
					sf << verilog::fpga_project_settings::yosys_slang_script_prefix(find_tool_with_prefix(sby_dir, "yosys"));
					sf << std::format("read_slang --single-unit --keep-hierarchy{}{} --top {}{}\n", gold_inc_flags, param_slang, mod, gold_args);
				} else {
					sf << std::format("read_verilog -sv{}{}\n", gold_inc_flags, gold_args);
					for (const auto &[pk, pv] : args_.parameters) {
						sf << std::format("chparam -set {} {} {}\n", pk, pv, mod);
					}
				}
				sf << std::format("prep -top {}\n", mod);
				sf << "flatten\n";
				sf << std::format("rename {} {}_gold\n", mod, mod);
				sf << "design -stash gold\n\n";

				if (use_slang_eq) {
					sf << std::format("read_slang --single-unit --keep-hierarchy{}{} --top {}{}\n", work_inc_flags, param_slang, mod, work_args);
				} else {
					sf << std::format("read_verilog -sv{}{}\n", work_inc_flags, work_args);
					for (const auto &[pk, pv] : args_.parameters) {
						sf << std::format("chparam -set {} {} {}\n", pk, pv, mod);
					}
				}
				sf << std::format("prep -top {}\n", mod);
				sf << "flatten\n";
				sf << std::format("rename {} {}_work\n", mod, mod);
				sf << std::format("design -copy-from gold -as {}_gold {}_gold\n", mod, mod);
				sf << std::format("miter -equiv -flatten -make_assert -make_outputs {}_gold {}_work miter\n", mod, mod);
				sf << "prep -top miter\n";
				// Include -params so $mem_v2 INIT and RD_INIT_VALUE parameters (unreset BRAMs
				// and synchronous read-data registers) start identically at 0 in gold and work
				// instead of getting independent free SMT values at Tick 0.
				sf << "setundef -init -zero -params\n\n";

				sf << "[files]\n";
				for (const auto &[sname, src_path] : staged_files) {
					sf << std::format("{} {}\n", sname, src_path);
				}
				for (const auto &[dest_rel, src_abs] : collect_sby_staged_files(readmem_dir)) {
					sf << std::format("{} {}\n", dest_rel, src_abs);
				}
			}

			std::string cmd = std::format("cd {} && PATH={} {} -f {} 2>&1",
			                              fs_utils::escape_shell_arg(mod_dir.string()),
			                              fs_utils::escape_shell_arg(path_prefix),
			                              fs_utils::escape_shell_arg(sby_bin),
			                              fs_utils::escape_shell_arg(sby_file.filename().string()));
			auto t0 = std::chrono::steady_clock::now();
			auto on_equiv_line = [&handle, &mod, depth = args_.depth](std::string_view line) {
				handle.append_log_line(line);
				if (auto sm = ctre::search<R"(Checking assertions in step (\d+))">(line)) {
					handle.set_stage(std::format("{} [git_equiv]: step {}/{}", mod, sm.get<1>().to_view(), depth));
				} else if (auto dm = ctre::search<R"(DONE \((PASS|FAIL|UNKNOWN|ERROR))">(line)) {
					handle.set_stage(std::format("{} [git_equiv]: {}", mod, dm.get<1>().to_view()));
				}
			};
			std::string sby_out = fs_utils::execute_command_sync(
			    cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); }, on_equiv_line);
			double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

			const bool done_pass = (sby_out.find("DONE (PASS") != std::string::npos);
			const bool done_fail = (sby_out.find("DONE (FAIL") != std::string::npos);
			const bool done_unknown = (sby_out.find("DONE (UNKNOWN") != std::string::npos);
			bool basecase_passed = (sby_out.find("engine_0.basecase: Status: passed") != std::string::npos) ||
			                       (sby_out.find("basecase: Status: passed") != std::string::npos);
			bool basecase_failed = (sby_out.find("engine_0.basecase: Status: failed") != std::string::npos) ||
			                       (sby_out.find("basecase: Status: failed") != std::string::npos);
			bool timed_out = (sby_out.find("Command timed out") != std::string::npos ||
			                  sby_out.find("Process exited with code 124") != std::string::npos);

			// In SBY `mode prove`, k-induction returns `DONE (UNKNOWN, rc=4)` on sequential modules
			// where step k starts from unconstrained distinct register states in gold vs work.
			// If basecase did not finish before SBY exited, fall back to `mode bmc` for a definitive bounded result.
			if ((done_unknown || done_fail) && !basecase_failed && !basecase_passed && !handle.is_cancelled()) {
				fs::path bmc_sby = mod_dir / "equiv_bmc.sby";
				std::ifstream ifs(sby_file, std::ios::binary);
				std::string sby_text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
				if (size_t mp = sby_text.find("mode prove"); mp != std::string::npos) {
					sby_text.replace(mp, 10, "mode bmc");
				}
				{
					std::ofstream ofs(bmc_sby, std::ios::binary | std::ios::trunc);
					ofs << sby_text;
				}
				std::string bmc_cmd = std::format("cd {} && PATH={} {} -f {} 2>&1",
				                                  fs_utils::escape_shell_arg(mod_dir.string()),
				                                  fs_utils::escape_shell_arg(path_prefix),
				                                  fs_utils::escape_shell_arg(sby_bin),
				                                  fs_utils::escape_shell_arg(bmc_sby.filename().string()));
				auto tb0 = std::chrono::steady_clock::now();
				auto on_bmc_line = [&handle, &mod, depth = args_.depth](std::string_view line) {
					handle.append_log_line(line);
					if (auto sm = ctre::search<R"(Checking assertions in step (\d+))">(line)) {
						handle.set_stage(std::format("{} [git_equiv bmc]: step {}/{}", mod, sm.get<1>().to_view(), depth));
					}
				};
				std::string bmc_out = fs_utils::execute_command_sync(
				    bmc_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); }, on_bmc_line);
				elapsed += std::chrono::duration<double>(std::chrono::steady_clock::now() - tb0).count();
				if (bmc_out.find("DONE (PASS") != std::string::npos) {
					basecase_passed = true;
				} else if (bmc_out.find("DONE (FAIL") != std::string::npos) {
					basecase_failed = true;
					// Point CEX lookup to equiv_bmc output directory
					sby_out = std::move(bmc_out);
				} else if (bmc_out.find("Command timed out") != std::string::npos ||
				           bmc_out.find("Process exited with code 124") != std::string::npos) {
					timed_out = true;
				}
			}

			if (done_pass) {
				res.passed = true;
				res.row_md = std::format("| `{}` | **EQUIVALENT** | Unbounded (`prove`) | {:.2f}s | Bit-exact match for all cycles |\n",
				                         mod, elapsed);
			} else if (basecase_passed && !basecase_failed) {
				res.passed = true;
				res.row_md = std::format("| `{}` | **EQUIVALENT (BMC)** | Bounded ({} cycles) | {:.2f}s | Basecase passed; k-induction inconclusive (internal state encoding differs) |\n",
				                         mod, args_.depth, elapsed);
			} else if (basecase_failed) {
				std::string cex_note = "Counterexample found";
				fs::path src_vcd = mod_dir / "equiv_bmc" / "engine_0" / "trace.vcd";
				if (!fs::is_regular_file(src_vcd, lec)) {
					src_vcd = mod_dir / "equiv" / "engine_0" / "trace.vcd";
				}
				lec.clear();
				if (fs::is_regular_file(src_vcd, lec)) {
					std::string rel_vcd = std::format("wave/formal_{}_git_equiv_cex.vcd", mod);
					std::string safe_vcd, vcd_err;
					if (ctx.fs_security.validate_access(rel_vcd, agentlib::access_type::write, safe_vcd, vcd_err)) {
						fs::create_directories(fs::path(safe_vcd).parent_path(), lec);
						fs::copy_file(src_vcd, safe_vcd, fs::copy_options::overwrite_existing, lec);
						if (!lec) {
							cex_note = std::format("Diverged — CEX saved to `{}`", rel_vcd);
							res.detail_md += std::format("\n### `{}` — Equivalence Counterexample\n"
							                             "- Counterexample VCD: `{}` (signals prefixed `gold_` vs `gate_`, `trigger` marks first diverging cycle)\n",
							                             mod, rel_vcd);
						}
					}
				}
				res.row_md = std::format("| `{}` | **DIVERGED** | Basecase BMC | {:.2f}s | {} |\n", mod, elapsed, cex_note);
			} else if (timed_out) {
				res.row_md = std::format("| `{}` | **TIMEOUT** | `prove` | {:.2f}s | Timed out after {}s |\n", mod, elapsed, args_.timeout_sec);
			} else {
				std::string err_snippet;
				std::istringstream eiss(sby_out);
				std::string eline;
				while (std::getline(eiss, eline)) {
					if (eline.find("ERROR") != std::string::npos || eline.find("Error") != std::string::npos) {
						err_snippet = eline;
						break;
					}
				}
				if (err_snippet.empty()) err_snippet = "SBY/Yosys error";
				res.row_md = std::format("| `{}` | **ERROR** | `prove` | {:.2f}s | `{}` |\n", mod, elapsed, err_snippet);
			}
			return res;
		};

		std::vector<std::optional<equiv_mod_outcome>> eq_results(equiv_targets.size());
		const size_t eq_workers = std::min(
		    equiv_targets.size(),
		    std::max<size_t>(1, agentlib::background_task_manager::get_instance().worker_slot_budget()));

		if (eq_workers <= 1) {
			for (size_t mi = 0; mi < equiv_targets.size() && !handle.is_cancelled(); ++mi) {
				handle.set_progress(static_cast<int64_t>(mi), static_cast<int64_t>(equiv_targets.size()),
				                    std::format("Equivalence check {} vs {}", equiv_targets[mi], args_.git_ref));
				auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
				if (!slot.acquired()) {
					break;
				}
				eq_results[mi] = check_one_equiv(mi);
				handle.set_progress(static_cast<int64_t>(mi + 1), static_cast<int64_t>(equiv_targets.size()),
				                    std::format("Completed {} vs {}", equiv_targets[mi], args_.git_ref));
			}
		} else {
			std::atomic<size_t> next_eq{0};
			std::atomic<size_t> done_eq{0};
			handle.set_progress(0, static_cast<int64_t>(equiv_targets.size()),
			                    std::format("Equivalence checking {} modules ({} workers)", equiv_targets.size(), eq_workers));
			std::vector<std::thread> pool;
			pool.reserve(eq_workers);
			for (size_t w = 0; w < eq_workers; ++w) {
				pool.emplace_back([&]() {
					while (!handle.is_cancelled()) {
						size_t mi = next_eq.fetch_add(1);
						if (mi >= equiv_targets.size()) {
							break;
						}
						{
							auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
							if (!slot.acquired()) {
								break;
							}
							eq_results[mi] = check_one_equiv(mi);
						}
						size_t done = done_eq.fetch_add(1) + 1;
						handle.set_progress(static_cast<int64_t>(done), static_cast<int64_t>(equiv_targets.size()),
						                    std::format("Completed {} ({}/{})", equiv_targets[mi], done, equiv_targets.size()));
					}
				});
			}
			for (auto &th : pool) {
				if (th.joinable()) {
					th.join();
				}
			}
		}

		for (const auto &opt_res : eq_results) {
			if (!opt_res.has_value()) {
				continue;
			}
			if (opt_res->passed) {
				eq_pass++;
			} else {
				eq_fail++;
			}
			report << opt_res->row_md;
			details << opt_res->detail_md;
		}

		report << details.str();

		if (handle.is_cancelled()) {
			out_ok = false;
			out_summary = "Git equivalence check cancelled";
			set_failure(ctx, out_summary);
		} else if (eq_fail > 0) {
			out_ok = false;
			out_summary = std::format("{} of {} module(s) failed git equivalence vs {}", eq_fail, eq_pass + eq_fail, args_.git_ref);
			set_failure(ctx, out_summary);
		} else {
			out_ok = true;
			out_summary = std::format("{} module(s) proven equivalent to {} ({})", eq_pass, args_.git_ref, resolved_sha);
			set_success(ctx, out_summary);
		}
		return report.str();
	}

	// 2b. Native Yosys mutation coverage mode (`mode="mutate"` or `mode="gaps"`)
	if (args_.mode == "mutate" || args_.mode == "gaps") {
		const bool gaps_mode = (args_.mode == "gaps");
		const bool use_slang_mut = yosys_supports_slang(sby_dir);
		std::string yosys_bin = find_tool_with_prefix(sby_dir, "yosys");
		if (yosys_bin.empty()) {
			yosys_bin = fs_utils::find_executable("yosys");
		}
		std::string verilator_bin = fs_utils::find_executable("verilator");

		std::map<std::string, std::string> mod_to_file_mut;
		for (const auto &dm : discovered_mods) {
			mod_to_file_mut[dm.module_name] = dm.source_file;
		}

		// Resolve target modules:
		// - Explicit module: run on that module (even if it has no *_props.sv -> reports 0.0% formal + sim screening)
		// - Omitted + bindings exist + !include_unverified: run on formal-bound modules only (fast project sweep)
		// - Omitted + (include_unverified or no bindings): run across ALL discovered RTL modules
		std::vector<std::string> mut_targets;
		std::vector<std::string> skipped_unverified_mods;
		if (!args_.requested_module.empty()) {
			std::string resolved_mod =
			    verilog::verilog_module_scanner::resolve_module_name(args_.requested_module, "", rtl_files);
			mut_targets.push_back(resolved_mod.empty() ? args_.requested_module : resolved_mod);
		} else if (!bindings.empty() && !args_.include_unverified) {
			for (const auto &[m, _] : bindings) {
				mut_targets.push_back(m);
			}
			for (const auto &dm : discovered_mods) {
				if (!bindings.contains(dm.module_name) &&
				    std::find(skipped_unverified_mods.begin(), skipped_unverified_mods.end(), dm.module_name) ==
				        skipped_unverified_mods.end()) {
					skipped_unverified_mods.push_back(dm.module_name);
				}
			}
		} else {
			for (const auto &dm : discovered_mods) {
				if (std::find(mut_targets.begin(), mut_targets.end(), dm.module_name) == mut_targets.end()) {
					mut_targets.push_back(dm.module_name);
				}
			}
			for (const auto &[m, _] : bindings) {
				if (std::find(mut_targets.begin(), mut_targets.end(), m) == mut_targets.end()) {
					mut_targets.push_back(m);
				}
			}
		}

		if (mut_targets.empty()) {
			set_failure(ctx, "No RTL modules found for mutation analysis");
			return "Error: No synthesizable SystemVerilog/Verilog modules found in project.";
		}

		std::vector<verilog::testbench_entry> configured_tbs;
		std::string tb_cfg_path, tb_err;
		verilog::fpga_project_settings::load_testbenches(project_root, configured_tbs, tb_cfg_path, tb_err);

		// Child submodules that already have their own formal properties or unit testbenches
		// are verified in their own rows; skip descending into their internal cells when mutating parents.
		std::set<std::string> verified_submodules;
		for (const auto &[bmod, _] : bindings) {
			verified_submodules.insert(bmod);
		}
		for (const auto &tb : configured_tbs) {
			for (const auto &tb_mod : tb.modules) {
				verified_submodules.insert(tb_mod);
			}
		}

		const int default_muts = gaps_mode ? 60 : (mut_targets.size() > 1 ? 20 : 40);

		std::vector<verilog::mutation_run_config> mut_configs;
		mut_configs.reserve(mut_targets.size());

		for (size_t mi = 0; mi < mut_targets.size(); ++mi) {
			if (handle.is_cancelled()) {
				break;
			}
			const std::string &mod = mut_targets[mi];
			verilog::mutation_run_config mcfg;
			mcfg.project_root = root_path.string();
			mcfg.module_name = mod;
			mcfg.parameters = args_.parameters;
			mcfg.sby_bin = sby_bin;
			mcfg.yosys_bin = yosys_bin;
			mcfg.verilator_bin = verilator_bin;
			mcfg.use_slang = use_slang_mut;
			mcfg.seed = args_.seed;
			mcfg.skip_sim = args_.skip_sim;
			mcfg.gaps_mode = gaps_mode;
			mcfg.max_findings = args_.max_findings;

			if (auto bit = bindings.find(mod); bit != bindings.end()) {
				mcfg.formal_files = bit->second;
			}

			// Scope transitive RTL dependencies (plus SV packages) for this module
			std::vector<std::string> hier =
			    verilog::verilog_module_scanner::discover_submodule_hierarchy(mod, rtl_files);
			if (!args_.include_submodules) {
				for (const auto &sub : hier) {
					if (sub != mod && verified_submodules.contains(sub)) {
						mcfg.skip_submodules.insert(sub);
					}
				}
			}
			std::vector<std::string> mod_rtl =
			    verilog::verilog_module_scanner::collect_hierarchy_sources(mod, rtl_files, discovered_mods);
			if (mod_rtl.empty()) {
				mod_rtl = rtl_files;
			}
			mcfg.rtl_files = std::move(mod_rtl);
			{
				std::set<std::string> seen_dirs;
				for (const auto &rf : rtl_files) {
					fs::path d = fs::weakly_canonical(rf, ec).parent_path();
					ec.clear();
					if (!d.empty() && seen_dirs.insert(d.string()).second) {
						mcfg.rtl_search_dirs.push_back(d.string());
					}
				}
			}

			// Attach matching testbenches for Stage 3 simulation screening, filtered by `level` (default: quick)
			// so long comprehensive/extreme benchmarks are not re-run per mutant. Falls back to all benches for
			// this module only if none match at the requested level.
			const int max_tb_rank = verilog::fpga_project_settings::test_level_rank(args_.level);
			std::vector<std::string> level_matched_tbs;
			std::vector<std::string> all_mod_tbs;
			for (const auto &tb : configured_tbs) {
				if (std::find(tb.modules.begin(), tb.modules.end(), mod) != tb.modules.end()) {
					fs::path tb_abs = fs::path(tb.testbench).is_absolute()
					                      ? fs::path(tb.testbench)
					                      : (root_path / tb.testbench);
					if (fs::is_regular_file(tb_abs, ec)) {
						all_mod_tbs.push_back(tb_abs.string());
						if (verilog::fpga_project_settings::test_level_rank(tb.level) <= max_tb_rank) {
							level_matched_tbs.push_back(tb_abs.string());
						}
					}
					ec.clear();
				}
			}
			if (!level_matched_tbs.empty()) {
				std::set<std::string> primary_set(level_matched_tbs.begin(), level_matched_tbs.end());
				for (const auto &tb_path : all_mod_tbs) {
					if (!primary_set.contains(tb_path)) {
						mcfg.fallback_testbench_files.push_back(tb_path);
					}
				}
				mcfg.testbench_files = std::move(level_matched_tbs);
			} else {
				mcfg.testbench_files = std::move(all_mod_tbs);
			}

			// Apply per-module // formal: pragmas (depth, solver, timeout, mutations)
			int mod_depth = args_.depth;
			bool depth_from_pragma = false;
			int mod_timeout = args_.timeout_sec;
			std::string mod_solver_req = args_.solver;
			std::string mod_mode = "all";
			formal_pragma_config pragma;
			if (!mcfg.formal_files.empty()) {
				pragma = parse_formal_pragmas(mcfg.formal_files);
				resolve_module_formal_config(args_, pragma, mod_depth, depth_from_pragma, mod_timeout,
				                             mod_solver_req, mod_mode);
			}
			// Merge pragma parameters with explicit tool args (explicit args take precedence)
			if (!pragma.parameters.empty()) {
				std::map<std::string, std::string> merged = pragma.parameters;
				for (const auto &[pk, pv] : mcfg.parameters) {
					merged[pk] = pv;
				}
				mcfg.parameters = std::move(merged);
			}
			mcfg.formal_depth = mod_depth;
			mcfg.try_prove_on_survivors = (mod_mode == "all" || mod_mode.find("prove") != std::string::npos);
			std::string resolved_mod_solver = detect_smt_solver(sby_dir, mod_solver_req);
			mcfg.solver = resolved_mod_solver.empty() ? solver : resolved_mod_solver;
			mcfg.per_mutant_timeout_sec = std::clamp(mod_timeout / 4, 15, 120);

			// Mutation budget precedence: explicit arg > // formal: mutations=N > adaptive timing store
			if (args_.mutations.has_value()) {
				mcfg.max_mutations = *args_.mutations;
				mcfg.adaptive_budget = false;
			} else if (pragma.mutations.has_value()) {
				mcfg.max_mutations = *pragma.mutations;
				mcfg.adaptive_budget = false;
			} else {
				mcfg.max_mutations = default_muts;
				mcfg.adaptive_budget = !gaps_mode;
				mcfg.target_wall_sec = (mut_targets.size() > 1) ? 20.0 : 45.0;
			}

			mut_configs.push_back(std::move(mcfg));
		}

		std::vector<verilog::module_mutation_report> reports =
		    verilog::verilog_formal_mutator::run_modules(mut_configs, handle);

		// Persist full report to <project_tmp>/verilog_formal_mutation.md for system://verilog/formal_mutation.md
		// and per-module sidecars under system://verilog/design/<rel_dir>/<stem>.mutation.md so concurrent
		// or single-module runs never clobber other modules' reports.
		std::string full_vfs = verilog::verilog_formal_mutator::format_full_vfs_report(reports, root_path.string());
		{
			fs::path vfs_out = fs::path(fs_utils::get_project_tmp_dir()) / "verilog_formal_mutation.md";
			fs::create_directories(vfs_out.parent_path(), ec);
			std::ofstream ofs(vfs_out, std::ios::binary | std::ios::trunc);
			if (ofs) {
				ofs << full_vfs;
			}
		}
		std::vector<std::string> mut_sidecar_uris;
		mut_sidecar_uris.reserve(reports.size());
		for (const auto &r : reports) {
			std::string src_f = r.module_name;
			if (auto it = mod_to_file_mut.find(r.module_name); it != mod_to_file_mut.end()) {
				src_f = it->second;
			}
			std::vector<verilog::module_mutation_report> single_vec{r};
			std::string per_mod_md =
			    verilog::verilog_formal_mutator::format_full_vfs_report(single_vec, root_path.string());
			mut_sidecar_uris.push_back(
			    verilog::verilog_design_vfs::write_sidecar(root_path.string(), src_f, "mutation.md", per_mod_md));
		}

		std::ostringstream inline_out;
		if (gaps_mode) {
			for (const auto &r : reports) {
				inline_out << verilog::verilog_formal_mutator::format_gaps_markdown(
				    r, root_path.string(), static_cast<size_t>(args_.max_findings))
				           << "\n";
			}
		} else if (reports.size() == 1) {
			inline_out << verilog::verilog_formal_mutator::format_overview_markdown(reports) << "\n"
			           << verilog::verilog_formal_mutator::format_gaps_markdown(
			                  reports.front(), root_path.string(), static_cast<size_t>(args_.max_findings));
		} else {
			inline_out << verilog::verilog_formal_mutator::format_overview_markdown(reports);
		}
		if (mut_sidecar_uris.size() == 1) {
			inline_out << std::format("\n> [!TIP] Full per-mutant report: `fs_read_lines(path=\"{}\")`\n",
			                          mut_sidecar_uris.front());
		} else if (mut_sidecar_uris.size() > 1) {
			inline_out << "\n> [!TIP] Full project mutation report: `fs_read_lines(path=\"system://verilog/formal_mutation.md\")` "
			              "or browse per-module reports with `fs_list_dir(path=\"system://verilog/design/\")`.\n";
		}
		if (!skipped_unverified_mods.empty()) {
			std::string skipped_list;
			size_t show = std::min<size_t>(skipped_unverified_mods.size(), 5);
			for (size_t k = 0; k < show; ++k) {
				if (k > 0) skipped_list += ", ";
				skipped_list += std::format("`{}`", skipped_unverified_mods[k]);
			}
			if (skipped_unverified_mods.size() > show) {
				skipped_list += std::format(" (+{} more)", skipped_unverified_mods.size() - show);
			}
			inline_out << std::format(
			    "\n*Skipped {} module(s) without `formal/*_props.sv` ({}); pass `module=\"<name>\"` or `include_unverified=true` to include them. Stage-3 sim screening used `level=\"{}\"` testbenches.*\n",
			    skipped_unverified_mods.size(), skipped_list, args_.level);
		}

		size_t error_reports = 0;
		for (const auto &r : reports) {
			if (!r.error_message.empty()) {
				error_reports++;
			}
		}
		if (handle.is_cancelled()) {
			out_ok = false;
			out_summary = std::format("Formal {} cancelled ({} module(s) completed)", args_.mode, reports.size());
			set_failure(ctx, out_summary);
		} else if (!reports.empty() && error_reports == reports.size()) {
			out_ok = false;
			out_summary = std::format("Formal {} failed on all {} module(s)", args_.mode, reports.size());
			set_failure(ctx, out_summary);
		} else {
			out_ok = true;
			out_summary = std::format("Formal {} complete ({} module(s))", args_.mode, reports.size());
			set_success(ctx, out_summary);
		}
		return inline_out.str();
	}

	if (formal_files.empty()) {
		set_failure(ctx, "No formal/*.sv property files found");
		return "Error: No formal property files found under `formal/`. "
		       "Create `formal/<module>_props.sv` with a `bind <module> ...` statement to run `verilog_formal`. "
		       "Read starter templates with `fs_read_lines(path=\"system://verilog/formal_template_props.sv\")` "
		       "or `fs_read_lines(path=\"system://verilog/formal_comb_template_props.sv\")`.";
	}

	// Determine target modules to verify
	std::vector<std::string> target_modules;
	if (!args_.requested_module.empty()) {
		std::string resolved_mod = verilog::verilog_module_scanner::resolve_module_name(args_.requested_module, "", rtl_files);
		if (resolved_mod.empty()) {
			resolved_mod = args_.requested_module;
		}
		if (!bindings.contains(resolved_mod)) {
			std::ostringstream msg;
			msg << std::format("Error: No `bind {} ...` property module found in `formal/`.\n", resolved_mod);
			if (!bindings.empty()) {
				msg << "Modules with formal bindings:\n";
				for (const auto &[m, _] : bindings) {
					msg << std::format("- `{}`\n", m);
				}
			}
			set_failure(ctx, "No formal property binding for requested module");
			return msg.str();
		}
		target_modules.push_back(resolved_mod);
	} else {
		for (const auto &[m, _] : bindings) {
			target_modules.push_back(m);
		}
		if (target_modules.empty()) {
			set_failure(ctx, "No bind statements found in formal/*.sv");
			return "Error: Found files in `formal/`, but none contain a `bind <module> ...` statement.";
		}
	}

	std::map<std::string, std::string> mod_to_file;
	for (const auto &dm : discovered_mods) {
		mod_to_file[dm.module_name] = dm.source_file;
	}

	const bool use_slang = yosys_supports_slang(sby_dir);
	const bool is_cli = verilog::fpga_project_settings::is_cli_mode();

	auto mode_to_tasks = [](std::string_view mode_str) -> std::vector<std::string> {
		if (mode_str == "all" || mode_str == "prove+cover") {
			return {"prove", "cover"};
		}
		if (mode_str == "bmc+cover") {
			return {"bmc", "cover"};
		}
		return {std::string(mode_str)};
	};

	fs::path base_tmp = fs::path(fs_utils::get_project_tmp_dir());
	fs::path formal_work_root = fs::absolute(base_tmp / "sby_formal", ec);
	fs::create_directories(formal_work_root, ec);

	const char *orig_path = std::getenv("PATH");
	std::string path_prefix = sby_dir.string();
	if (orig_path && *orig_path) {
		path_prefix += ":";
		path_prefix += orig_path;
	}

	// Only write counterexample VCDs into <project_root>/wave/ if write access is permitted
	bool allow_wave_write = false;
	{
		std::string safe_wave_probe;
		std::string wave_err;
		allow_wave_write = ctx.fs_security.validate_access(
			(root_path / "wave" / "formal_trace.vcd").string(),
			agentlib::access_type::write, safe_wave_probe, wave_err);
		if (allow_wave_write) {
			fs::path wave_dir = root_path / "wave";
			fs::create_directories(wave_dir, ec);
			ec.clear();
		}
	}

	auto verify_one_module = [&](size_t mi) -> sby_module_outcome {
		std::error_code lec;
		const auto &mod = target_modules[mi];
		const auto &mod_formal_files = bindings.at(mod);
		sby_module_outcome mout;
		mout.module_name = mod;
		mout.unchecked_outputs = find_unchecked_output_ports(mod, rtl_files, mod_formal_files);
		mout.assumes_without_covers = has_assumes_without_covers(mod_formal_files);
		mout.unpaired_assumes = audit_assume_guarantee_pairs(mod, rtl_files, formal_files, root_path.string());

		formal_pragma_config pragma = parse_formal_pragmas(mod_formal_files);
		int mod_depth = args_.depth;
		bool mod_depth_from_pragma = false;
		int mod_timeout = args_.timeout_sec;
		std::string mod_solver_req = args_.solver;
		std::string mod_mode = args_.mode;
		resolve_module_formal_config(args_, pragma, mod_depth, mod_depth_from_pragma, mod_timeout, mod_solver_req, mod_mode);
		mout.effective_depth = mod_depth;
		mout.depth_from_pragma = mod_depth_from_pragma;
		mout.pragma_depth = pragma.depth;

		std::string mod_solver = solver;
		if (mod_solver_req != args_.solver) {
			std::string resolved_mod_solver = detect_smt_solver(sby_dir, mod_solver_req);
			if (!resolved_mod_solver.empty()) {
				mod_solver = std::move(resolved_mod_solver);
			}
		}
		std::vector<std::string> task_list = mode_to_tasks(mod_mode);

		// 3. Collect transitive RTL files (plus SV packages, ordered packages-first) + bound formal files
		std::vector<std::string> mod_sources =
		    verilog::verilog_module_scanner::collect_hierarchy_sources(mod, rtl_files, discovered_mods);
		if (mod_sources.empty()) {
			mod_sources = rtl_files;
		}
		std::set<std::string> seen_src(mod_sources.begin(), mod_sources.end());
		for (const auto &ff : mod_formal_files) {
			if (seen_src.insert(ff).second) {
				mod_sources.push_back(ff);
			}
			fs::path rel = fs::relative(ff, root_path, lec);
			mout.formal_files_rel.push_back((!lec && !rel.empty()) ? rel.generic_string() : ff);
			lec.clear();
		}

		// Serialize overlapping (project, module, task) runs while allowing disjoint tasks
		// (e.g. parallel `prove` and `cover` on the same module) to execute concurrently.
		auto task_lock = acquire_formal_task_locks(project_root, mod, task_list);

		fs::path mod_work = make_unique_formal_workdir(formal_work_root, mod, mod_mode);
		fs::remove_all(mod_work, lec);
		lec.clear();
		fs::create_directories(mod_work, lec);
		struct scoped_mod_work_cleanup {
			fs::path dir;
			bool keep{false};
			~scoped_mod_work_cleanup()
			{
				if (!keep && !dir.empty()) {
					std::error_code cec;
					fs::remove_all(dir, cec);
				}
			}
		} mod_work_cleanup{mod_work, args_.keep_workdir};
		if (args_.keep_workdir) {
			mout.preserved_workdir_uri = std::format("tmp://sby_formal/{}", mod_work.filename().string());
		}

		// Stage $readmemh/$readmemb data files referenced by transitive RTL
		verilog::verilog_module_scanner::stage_readmem_files(mod_sources, mod_work, root_path);

		// Check if a checked-in formal/<mod>.sby exists on disk so we can note provenance in the report
		{
			fs::path checked_in_cand = root_path / "formal" / std::format("{}.sby", mod);
			if (fs::is_regular_file(checked_in_cand, lec)) {
				mout.checked_in_sby_rel = std::format("formal/{}.sby", mod);
			}
			lec.clear();
		}

		// 4. Generate .sby file (also retain script text & Yosys prep command for error diagnostics)
		fs::path sby_file = mod_work / std::format("{}.sby", mod);
		std::string diag_yosys_read_cmd;
		{
			std::ostringstream sf;
			sf << "[tasks]\n";
			for (const auto &t : task_list) {
				sf << t << "\n";
			}
			sf << "\n[options]\n";
			for (const auto &t : task_list) {
				sf << std::format("{}: mode {}\n", t, t);
				sf << std::format("{}: depth {}\n", t, mod_depth);
			}
			sf << "\n[engines]\n";
			sf << std::format("smtbmc {}\n", mod_solver);

			sf << "\n[script]\n";
			std::string file_args;
			std::string abs_file_args;
			for (const auto &src : mod_sources) {
				file_args += " " + fs::path(src).filename().string();
				std::string qsrc, qerr;
				fs::path csrc = fs::weakly_canonical(src, lec);
				lec.clear();
				if (verilog::fpga_project_settings::quote_yosys_path(csrc.string(), qsrc, qerr)) {
					abs_file_args += " " + qsrc;
				}
			}
			const auto inc_dirs = verilog::fpga_project_settings::collect_include_dirs(
			    project_root, cfg.sv_path, mod_sources);
			const std::string inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(inc_dirs);
			std::map<std::string, std::string> mod_parameters = pragma.parameters;
			for (const auto &[pk, pv] : args_.parameters) {
				mod_parameters[pk] = pv;
			}
			if (use_slang) {
				std::string param_args;
				for (const auto &[pk, pv] : mod_parameters) {
					param_args += std::format(" -G {}={}", pk, pv);
				}
				sf << verilog::fpga_project_settings::yosys_slang_script_prefix(find_tool_with_prefix(sby_dir, "yosys"));
				sf << std::format("read_slang --single-unit{}{} --top {} -DFORMAL{}\n", inc_flags, param_args, mod, file_args);
				diag_yosys_read_cmd = std::format("read_slang --single-unit{}{} --top {} -DFORMAL{}",
				                                  inc_flags, param_args, mod, abs_file_args);
			} else {
				sf << std::format("read -sv -formal{}{}\n", inc_flags, file_args);
				diag_yosys_read_cmd = std::format("read -sv -formal{}{}", inc_flags, abs_file_args);
				for (const auto &[pk, pv] : mod_parameters) {
					sf << std::format("chparam -set {} {} {}\n", pk, pv, mod);
					diag_yosys_read_cmd += std::format("; chparam -set {} {} {}", pk, pv, mod);
				}
			}
			const bool prep_formal = verilog::fpga_project_settings::yosys_prep_supports_formal(
			    find_tool_with_prefix(sby_dir, "yosys"));
			sf << std::format("prep {}-top {}\n", prep_formal ? "-formal " : "", mod);

			sf << "\n[files]\n";
			for (const auto &src : mod_sources) {
				sf << fs::weakly_canonical(src, lec).string() << "\n";
				lec.clear();
			}
			// Include staged $readmem data files (lexically relative to mod_work) so SBY copies them into <task>/src/
			for (const auto &[dest_rel, src_abs] : collect_sby_staged_files(mod_work, sby_file)) {
				sf << std::format("{} {}\n", dest_rel, src_abs);
			}
			mout.sby_script_text = sf.str();
			std::ofstream sf_out(sby_file, std::ios::binary | std::ios::trunc);
			sf_out << mout.sby_script_text;
		}

		// 5. Execute sby (run multiple tasks such as bmc/prove + cover concurrently since each
		//    named task writes into its own disjoint <mod>_<task>/ directory inside mod_work)
		auto make_sby_line_cb = [&](std::string task_label) {
			return [&handle, mod, mod_depth, task_label = std::move(task_label)](std::string_view line) {
				handle.append_log_line(line);
				if (auto sm = ctre::search<R"(Checking (assertions|assumptions) in step (\d+))">(line)) {
					handle.set_stage(std::format("{} [{}]: {} step {}/{}",
					                             mod, task_label, sm.get<1>().to_view(),
					                             sm.get<2>().to_view(), mod_depth));
				} else if (auto cm = ctre::search<R"(Checking cover reachability in step (\d+))">(line)) {
					handle.set_stage(std::format("{} [{}]: cover step {}/{}",
					                             mod, task_label, cm.get<1>().to_view(), mod_depth));
				} else if (auto rm = ctre::search<R"(Reached cover statement in step (\d+))">(line)) {
					handle.set_stage(std::format("{} [{}]: reached cover at step {}",
					                             mod, task_label, rm.get<1>().to_view()));
				} else if (auto dm = ctre::search<R"(DONE \((PASS|FAIL|UNKNOWN|ERROR))">(line)) {
					handle.set_stage(std::format("{} [{}]: {}", mod, task_label, dm.get<1>().to_view()));
				} else if (line.find("smt2:") != std::string_view::npos && line.find("write_smt2") != std::string_view::npos) {
					handle.set_stage(std::format("{} [{}]: writing SMT2", mod, task_label));
				}
			};
		};
		auto t_start = std::chrono::steady_clock::now();
		std::string sby_out;
		if (task_list.size() <= 1) {
			std::string cmd = std::format(
				"cd {} && PATH={} {} -f {} 2>&1",
				fs_utils::escape_shell_arg(mod_work.string()),
				fs_utils::escape_shell_arg(path_prefix),
				fs_utils::escape_shell_arg(sby_bin),
				fs_utils::escape_shell_arg(sby_file.filename().string())
			);
			const std::string tlabel = task_list.empty() ? mod_mode : task_list.front();
			sby_out = fs_utils::execute_command_sync(
			    cmd, mod_timeout, [&handle]() { return handle.is_cancelled(); }, make_sby_line_cb(tlabel));
		} else {
			std::vector<std::string> task_outs(task_list.size());
			auto run_one_task = [&](size_t ti) {
				// Isolate each concurrent SBY task in its own subdirectory so parallel
				// `prove`/`bmc` and `cover` runs never race on SBY's shared SQLite status DB.
				std::error_code tec;
				fs::path task_dir = mod_work / std::format("run_{}", task_list[ti]);
				fs::create_directories(task_dir, tec);
				tec.clear();
				fs::copy_file(sby_file, task_dir / sby_file.filename(),
				              fs::copy_options::overwrite_existing, tec);
				tec.clear();

				std::string cmd = std::format(
					"cd {} && PATH={} {} -f {} {} 2>&1",
					fs_utils::escape_shell_arg(task_dir.string()),
					fs_utils::escape_shell_arg(path_prefix),
					fs_utils::escape_shell_arg(sby_bin),
					fs_utils::escape_shell_arg(sby_file.filename().string()),
					fs_utils::escape_shell_arg(task_list[ti])
				);
				task_outs[ti] = fs_utils::execute_command_sync(
				    cmd, mod_timeout, [&handle]() { return handle.is_cancelled(); }, make_sby_line_cb(task_list[ti]));
			};
			// Only fan out inner task threads for single-module runs; during multi-module runs,
			// outer module threads already hold worker slots, so acquiring nested slots here can
			// starve/stall `bmc+cover` / `prove+cover` / `all`.
			if (target_modules.size() == 1) {
				std::vector<std::thread> task_threads;
				task_threads.reserve(task_list.size() - 1);
				for (size_t ti = 1; ti < task_list.size(); ++ti) {
					task_threads.emplace_back([&, ti]() {
						auto extra_slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
						if (!extra_slot.acquired()) {
							return;
						}
						run_one_task(ti);
					});
				}
				// Reuse caller's existing worker slot for task 0
				run_one_task(0);
				for (auto &th : task_threads) {
					if (th.joinable()) {
						th.join();
					}
				}
			} else {
				for (size_t ti = 0; ti < task_list.size(); ++ti) {
					if (handle.is_cancelled()) break;
					run_one_task(ti);
				}
			}
			for (const auto &tout : task_outs) {
				sby_out += tout;
				if (!tout.empty() && tout.back() != '\n') {
					sby_out += '\n';
				}
			}
		}
		auto t_end = std::chrono::steady_clock::now();
		mout.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
		mout.timed_out = (sby_out.find("Command timed out") != std::string::npos) ||
		                 (sby_out.find("Process exited with code 137") != std::string::npos) ||
		                 (sby_out.find("Process exited with code 124") != std::string::npos);

		// 6. Parse SBY output per task
		std::map<std::string, sby_task_outcome> task_map;
		for (const auto &t : task_list) {
			sby_task_outcome to;
			to.task = t;
			to.status = mout.timed_out ? "TIMEOUT" : "ERROR";
			task_map[t] = std::move(to);
		}

		std::map<std::string, int> task_step;
		std::string_view sby_view(sby_out);
		size_t pos = 0;
		while (pos < sby_view.size()) {
			size_t nl = sby_view.find('\n', pos);
			std::string_view line = (nl == std::string_view::npos) ? sby_view.substr(pos) : sby_view.substr(pos, nl - pos);
			pos = (nl == std::string_view::npos) ? sby_view.size() : (nl + 1);
			if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

			// Identify which task bracket this line belongs to: [<mod>_<task>]
			std::string matched_task;
			for (const auto &t : task_list) {
				std::string tag = std::format("[{}_{}]", mod, t);
				if (line.find(tag) != std::string_view::npos) {
					matched_task = t;
					break;
				}
			}
			if (matched_task.empty()) {
				if ((line.find("ERROR") != std::string_view::npos ||
				     line.find("Error") != std::string_view::npos ||
				     line.find("Traceback") != std::string_view::npos ||
				     line.find("Permission denied") != std::string_view::npos ||
				     line.find("not found") != std::string_view::npos) &&
				    mout.raw_error.size() < 1200) {
					mout.raw_error += std::string(line) + "\n";
				}
				continue;
			}
			auto &to = task_map[matched_task];

			if (auto dm = ctre::search<R"(DONE \((PASS|FAIL|UNKNOWN|ERROR))">(line)) {
				to.status = dm.get<1>().to_string();
			} else if (auto sm = ctre::search<R"(Checking (?:assertions|assumptions) in step (\d+))">(line)) {
				try { task_step[matched_task] = std::stoi(sm.get<1>().to_string()); } catch (...) {}
			} else if (auto am = ctre::search<R"(Assert failed in [^:]+:\s*([^:\s]+):(\d+))">(line)) {
				sby_assert_failure af;
				af.task = matched_task;
				af.file = am.get<1>().to_string();
				try { af.line = std::stoi(am.get<2>().to_string()); } catch (...) {}
				if (auto it = task_step.find(matched_task); it != task_step.end()) {
					af.step = it->second;
				}
				af.detail = std::string(line);
				to.failures.push_back(std::move(af));
			} else if (auto cm = ctre::search<R"(Reached cover statement in step (\d+) at [^:]+:\s*([^:\s]+):(\d+))">(line)) {
				sby_cover_result cr;
				try { cr.step = std::stoi(cm.get<1>().to_string()); } catch (...) {}
				cr.file = cm.get<2>().to_string();
				try { cr.line = std::stoi(cm.get<3>().to_string()); } catch (...) {}
				cr.reached = true;
				fs::path resolved = resolve_source_path(cr.file, root_path, mod_sources);
				cr.snippet = read_single_line_snippet(resolved, cr.line);
				to.covers.push_back(std::move(cr));
			} else if (auto um = ctre::search<R"(Unreached cover statement at [^:]+:\s*([^:\s]+):(\d+))">(line)) {
				sby_cover_result cr;
				cr.file = um.get<1>().to_string();
				try { cr.line = std::stoi(um.get<2>().to_string()); } catch (...) {}
				cr.reached = false;
				fs::path resolved = resolve_source_path(cr.file, root_path, mod_sources);
				cr.snippet = read_single_line_snippet(resolved, cr.line);
				to.covers.push_back(std::move(cr));
			} else if (auto vm = ctre::search<R"(Writing trace to VCD file:\s*(\S+))">(line)) {
				// Copy counterexample VCD on bmc/prove failure into wave/ for vcd_wave inspection (when writable)
				if (allow_wave_write && matched_task != "cover" && to.counterexample_vcd_rel.empty()) {
					fs::path src_vcd = mod_work / std::format("run_{}", matched_task) /
					                   std::format("{}_{}", mod, matched_task) / vm.get<1>().to_string();
					if (!fs::is_regular_file(src_vcd, lec)) {
						lec.clear();
						src_vcd = mod_work / std::format("{}_{}", mod, matched_task) / vm.get<1>().to_string();
					}
					if (fs::is_regular_file(src_vcd, lec)) {
						fs::path wave_dir = root_path / "wave";
						fs::create_directories(wave_dir, lec);
						fs::path dst_vcd = wave_dir / std::format("formal_{}_{}.vcd", mod, matched_task);
						fs::copy_file(src_vcd, dst_vcd, fs::copy_options::overwrite_existing, lec);
						if (!lec) {
							to.counterexample_vcd_rel = std::format("wave/formal_{}_{}.vcd", mod, matched_task);
							std::string perr;
							verilog::vcd_parser_cache::get_instance().get_or_parse(dst_vcd.string(), perr);
						}
						lec.clear();
					}
				}
			} else if (line.find("ERROR:") != std::string_view::npos && mout.raw_error.size() < 800) {
				mout.raw_error += std::string(line) + "\n";
			}
		}

		bool any_error = false;
		bool any_non_pass = false;
		for (const auto &t : task_list) {
			auto &to = task_map[t];
			std::sort(to.covers.begin(), to.covers.end(), [](const sby_cover_result &a, const sby_cover_result &b) {
				if (a.file != b.file) return a.file < b.file;
				return a.line < b.line;
			});
			if (to.status == "ERROR") any_error = true;
			if (to.status != "PASS") any_non_pass = true;
			mout.tasks.push_back(std::move(to));
		}
		if (any_error && mout.raw_error.empty() && !sby_out.empty()) {
			size_t tail_start = (sby_out.size() > 1200) ? (sby_out.size() - 1200) : 0;
			if (tail_start > 0) {
				size_t nl = sby_out.find('\n', tail_start);
				if (nl != std::string::npos) tail_start = nl + 1;
			}
			mout.raw_error = sby_out.substr(tail_start);
			if (!mout.raw_error.empty() && mout.raw_error.back() != '\n') {
				mout.raw_error += '\n';
			}
		}

		// Capture full failing log (generated .sby + SBY stdout + per-task logfile.txt) before mod_work cleanup
		if (any_non_pass) {
			std::ostringstream log_buf;
			log_buf << "=== Generated SBY Script (" << mod << ".sby) ===\n" << mout.sby_script_text << "\n";
			log_buf << "=== SymbiYosys Output ===\n" << sby_out << "\n";
			for (const auto &t : task_list) {
				fs::path lf = mod_work / std::format("run_{}", t) / std::format("{}_{}", mod, t) / "logfile.txt";
				if (!fs::is_regular_file(lf, lec)) {
					lec.clear();
					lf = mod_work / std::format("{}_{}", mod, t) / "logfile.txt";
				}
				if (fs::is_regular_file(lf, lec)) {
					std::ifstream ifs(lf);
					std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
					constexpr size_t kMaxTaskLog = 128 * 1024;
					if (content.size() > kMaxTaskLog) {
						content = "... (truncated) ...\n" + content.substr(content.size() - kMaxTaskLog);
					}
					log_buf << std::format("\n=== Task '{}' logfile.txt ===\n{}\n", t, content);
					if (mout.prep_summary.empty()) {
						mout.prep_summary = summarize_prep_stat_section(content);
					}
				}
				lec.clear();
			}
			mout.full_sby_log = log_buf.str();

			// Automatic ~1s Yosys loop-diagnosis pass on `smt2: ERROR: Found logic loop in module <M>! See cell <C>`
			if (any_error && !diag_yosys_read_cmd.empty()) {
				auto [loop_mod, loop_cell] = parse_smt2_logic_loop_target(sby_out);
				if (!loop_mod.empty() && !loop_cell.empty() &&
				    ctre::match<R"(^[A-Za-z0-9_$.\\:]+$)">(loop_cell) &&
				    verilog::fpga_project_settings::is_valid_verilog_identifier(loop_mod)) {
					std::string yosys_bin = find_tool_with_prefix(sby_dir, "yosys");
					if (yosys_bin.empty()) yosys_bin = fs_utils::find_executable("yosys");
					if (!yosys_bin.empty()) {
						std::string diag_script = std::format(
						    "{}; prep -top {}; "
						    "log === CELL_DUMP ===; dump {}; "
						    "log === MEM_V2_DUMP ===; select t:$mem_v2; dump; select -clear; "
						    "log === PREP_STAT ===; stat -top {}; "
						    "log === TRUE_SCC ===; bmuxmap; demuxmap; scc; "
						    "log === ALL_SCC ===; scc -all_cell_types",
						    diag_yosys_read_cmd, loop_mod, loop_cell, loop_mod);
						std::string diag_cmd = std::format(
						    "cd {} && {}{} -p {} 2>&1",
						    fs_utils::escape_shell_arg(mod_work.string()),
						    fs_utils::escape_shell_arg(yosys_bin),
						    use_slang ? verilog::fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
						    fs_utils::escape_shell_arg(diag_script));
						std::string diag_out = fs_utils::execute_command_sync(
						    diag_cmd, 30, [&handle]() { return handle.is_cancelled(); });
						mout.loop_diag_md = format_smt2_loop_diagnostics(loop_mod, loop_cell, diag_out, project_root);
						mout.full_sby_log += "\n=== Automatic Yosys Logic-Loop Diagnostic Output ===\n" + diag_out + "\n";
					}
				}
			}
		}
		return mout;
	};

	std::vector<sby_module_outcome> outcomes;
	outcomes.reserve(target_modules.size());

	const size_t formal_workers = std::min(
	    target_modules.size(),
	    std::max<size_t>(1, agentlib::background_task_manager::get_instance().worker_slot_budget()));

	if (formal_workers <= 1) {
		for (size_t mi = 0; mi < target_modules.size(); ++mi) {
			if (handle.is_cancelled()) {
				break;
			}
			handle.set_progress(static_cast<int64_t>(mi), static_cast<int64_t>(target_modules.size()),
			                    std::format("Verifying {}", target_modules[mi]));
			auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
			if (!slot.acquired()) {
				break;
			}
			outcomes.push_back(verify_one_module(mi));
			handle.set_progress(static_cast<int64_t>(mi + 1), static_cast<int64_t>(target_modules.size()),
			                    std::format("Completed {}", target_modules[mi]));
		}
	} else {
		std::vector<std::optional<sby_module_outcome>> slot_outcomes(target_modules.size());
		std::atomic<size_t> next_mi{0};
		std::atomic<size_t> done_mi{0};

		handle.set_progress(0, static_cast<int64_t>(target_modules.size()),
		                    std::format("Verifying {} modules ({} workers)", target_modules.size(), formal_workers));

		std::vector<std::thread> pool;
		pool.reserve(formal_workers);
		for (size_t w = 0; w < formal_workers; ++w) {
			pool.emplace_back([&]() {
				while (!handle.is_cancelled()) {
					size_t mi = next_mi.fetch_add(1);
					if (mi >= target_modules.size()) {
						break;
					}
					{
						auto slot = agentlib::background_task_manager::get_instance().acquire_worker_slot(handle);
						if (!slot.acquired()) {
							break;
						}
						slot_outcomes[mi] = verify_one_module(mi);
					}
					size_t done = done_mi.fetch_add(1) + 1;
					handle.set_progress(static_cast<int64_t>(done), static_cast<int64_t>(target_modules.size()),
					                    std::format("Completed {} ({}/{})",
					                                target_modules[mi], done, target_modules.size()));
				}
			});
		}
		for (auto &th : pool) {
			if (th.joinable()) {
				th.join();
			}
		}
		for (auto &slot : slot_outcomes) {
			if (slot.has_value()) {
				outcomes.push_back(std::move(*slot));
			}
		}
	}

	// 7. Format Markdown reports (compact inline + full report persisted to system://verilog/formal.md)
	size_t pragma_depth_count = 0;
	for (const auto &mo : outcomes) {
		if (mo.depth_from_pragma) ++pragma_depth_count;
	}
	std::string depth_hdr;
	if (!outcomes.empty() && pragma_depth_count == outcomes.size()) {
		depth_hdr = (outcomes.size() == 1)
		                ? std::format("depth={} (pragma)", outcomes.front().effective_depth)
		                : std::format("depth=pragma, default {}", args_.depth);
	} else if (pragma_depth_count > 0) {
		depth_hdr = std::format("default depth={}", args_.depth);
	} else {
		depth_hdr = std::format("depth={}", args_.depth);
	}
	std::ostringstream header;
	header << std::format("## Formal Verification Report (SymbiYosys `smtbmc {}`, {})\n\n", solver, depth_hdr);
	header << std::format("*Config: auto-generated `.sby` (`{}`)*", use_slang ? "read_slang" : "read -sv -formal");
	if (!args_.parameters.empty()) {
		header << " — *Parameters: ";
		bool first_p = true;
		for (const auto &[pk, pv] : args_.parameters) {
			if (!first_p) header << ", ";
			first_p = false;
			header << std::format("`{}={}`", pk, pv);
		}
		header << "*";
	}
	std::vector<std::string> ignored_checked_in;
	for (const auto &mo : outcomes) {
		if (!mo.checked_in_sby_rel.empty()) {
			ignored_checked_in.push_back(mo.checked_in_sby_rel);
		}
	}
	if (!ignored_checked_in.empty()) {
		header << " — *checked-in ";
		for (size_t i = 0; i < ignored_checked_in.size(); ++i) {
			if (i > 0) header << ", ";
			header << std::format("`{}`", ignored_checked_in[i]);
		}
		header << " not used (auto-generated config applies transitive deps, `$readmem` staging, and solver auto-detection)*";
	}
	header << "\n\n";
	header << "| Module | Property File(s) | Task | Depth | Status | Coverpoints | Time | Counterexample VCD |\n";
	header << "|--------|------------------|------|-------|--------|-------------|------|--------------------|\n";

	size_t pass_tasks = 0;
	size_t fail_tasks = 0;
	std::map<std::string, std::string> mod_summary_rows;
	for (const auto &mo : outcomes) {
		std::string props_str;
		for (size_t i = 0; i < mo.formal_files_rel.size(); ++i) {
			if (i > 0) props_str += ", ";
			props_str += std::format("`{}`", mo.formal_files_rel[i]);
		}
		for (size_t ti = 0; ti < mo.tasks.size(); ++ti) {
			const auto &t = mo.tasks[ti];
			if (t.status == "PASS") ++pass_tasks;
			else ++fail_tasks;

			std::string cov_str = "-";
			if (!t.covers.empty()) {
				size_t hit = 0;
				for (const auto &c : t.covers) {
					if (c.reached) ++hit;
				}
				cov_str = std::format("{}/{} hit", hit, t.covers.size());
			}
			std::string depth_str = "-";
			if (ti == 0) {
				depth_str = mo.depth_from_pragma
					? std::format("{} (pragma)", mo.effective_depth)
					: std::format("{}", mo.effective_depth);
			}
			std::string time_str = (ti == 0) ? std::format("{:.1f}s", mo.elapsed_sec) : "-";
			std::string vcd_str = t.counterexample_vcd_rel.empty() ? "-" : std::format("`{}`", t.counterexample_vcd_rel);
			std::string row = std::format("| `{}` | {} | `{}` | {} | **{}** | {} | {} | {} |\n",
			                              mo.module_name, props_str, t.task, depth_str, t.status, cov_str, time_str, vcd_str);
			header << row;
			mod_summary_rows[mo.module_name] += row;
		}
	}

	std::ostringstream report;
	std::ostringstream full_report;
	report << header.str();
	full_report << header.str();

	size_t collapsed_cover_tables = 0;
	std::vector<std::string> formal_sidecar_uris;
	formal_sidecar_uris.reserve(outcomes.size());
	// Detailed per-module diagnostics (failures, coverpoint tables, vacuity warnings)
	for (const auto &mo : outcomes) {
		const size_t mod_full_start = static_cast<size_t>(full_report.tellp());
		bool proof_passed = false;
		size_t unreached_covers = 0;
		for (const auto &t : mo.tasks) {
			if ((t.task == "bmc" || t.task == "prove") && t.status == "PASS") {
				proof_passed = true;
			}
			for (const auto &c : t.covers) {
				if (!c.reached) ++unreached_covers;
			}
		}

		if (proof_passed && unreached_covers > 0) {
			std::string warn = std::format("\n> [!WARNING] **Vacuity Risk (`{}`)**: Formal proof/BMC passed, but {} `cover()` statement(s) "
			                               "were **UNREACHABLE** within depth {}. Check whether an `assume()` is over-constraining the design.\n",
			                               mo.module_name, unreached_covers, mo.effective_depth);
			report << warn;
			full_report << warn;
		}

		if (mo.assumes_without_covers) {
			std::string note = std::format("\n> [!NOTE] **No `cover()` Statements (`{}`)**: Bound formal properties contain `assume(...)` "
			                               "constraints but zero `cover(...)` reachability checks. Add `cover()` for major transactions "
			                               "and corner cases so `verilog_formal` can detect accidental over-constraint / vacuous proofs.\n",
			                               mo.module_name);
			full_report << note;
			if (proof_passed) {
				report << note;
			}
		}

		if (!mo.unchecked_outputs.empty()) {
			std::string port_list;
			std::string csv_list;
			for (size_t i = 0; i < mo.unchecked_outputs.size(); ++i) {
				if (i > 0) {
					port_list += ", ";
					csv_list += ",";
				}
				port_list += std::format("`{}`", mo.unchecked_outputs[i]);
				csv_list += mo.unchecked_outputs[i];
			}
			std::string prop_hint_file = mo.formal_files_rel.empty()
				? std::format("formal/{}_props.sv", mo.module_name)
				: mo.formal_files_rel.front();
			std::string note = std::format("\n> [!NOTE] **Unchecked Output Ports (`{}`)**: {} {} not referenced by any `assert` in the bound formal properties. "
			                               "Audit whether a wrong value on any clock cycle (including reset/idle) would cause an assertion to fail, "
			                               "or silence intentionally waived outputs with `// formal: ignore_outputs={} // <reason>` at the top of `{}`.\n",
			                               mo.module_name,
			                               port_list,
			                               mo.unchecked_outputs.size() == 1 ? "is" : "are",
			                               csv_list,
			                               prop_hint_file);
			full_report << note;
			if (proof_passed) {
				report << note;
			}
		}

		if (!mo.unpaired_assumes.empty()) {
			std::ostringstream note;
			note << std::format("\n> [!NOTE] **Unpaired `assume()` Guarantee Gap (`{}`)**:\n", mo.module_name);
			for (const auto &ua : mo.unpaired_assumes) {
				note << std::format("> - `{}:{}`: `assume ({})` — {}\n", ua.file, ua.line, ua.assume_expr, ua.reason);
			}
			note << "> Add a matching `assert` in the producer's `formal/*_props.sv`, or silence intentional waivers inline with `// formal-ok: <reason>` on the `assume` line.\n";
			full_report << note.str();
			if (proof_passed) {
				report << note.str();
			}
		}

		for (const auto &t : mo.tasks) {
			if (!t.failures.empty()) {
				std::ostringstream fail_sec;
				fail_sec << std::format("\n#### Assertion Failure Context (`{}` / `{}`)\n", mo.module_name, t.task);
				for (const auto &f : t.failures) {
					std::vector<std::string> search_srcs = rtl_files;
					search_srcs.insert(search_srcs.end(), formal_files.begin(), formal_files.end());
					fs::path resolved = resolve_source_path(f.file, root_path, search_srcs);
					std::string disp_f = f.file;
					if (!resolved.empty()) {
						fs::path rel = fs::relative(resolved, root_path, ec);
						if (!ec && !rel.empty()) disp_f = rel.generic_string();
						ec.clear();
					}
					std::string kind_label;
					std::string snip = read_context_snippet(resolved, f.line, kind_label);
					std::string step_str = (f.step >= 0) ? std::format(" (step {})", f.step) : "";
					fail_sec << std::format("- **{}** at `{}:{}`{}\n", kind_label, disp_f, f.line, step_str);
					if (!snip.empty()) {
						fail_sec << "```systemverilog\n" << snip << "```\n";
					}
				}
				if (!t.counterexample_vcd_rel.empty()) {
					if (is_cli) {
						fail_sec << std::format("- **Inspect Counterexample**: `turbostar-verilog vcd-wave {} -i {}`\n",
						                        t.counterexample_vcd_rel, mo.module_name);
					} else {
						fail_sec << std::format("- **Inspect Counterexample**: `vcd_wave(path=\"{}\", instance=\"{}\")`\n",
						                        t.counterexample_vcd_rel, mo.module_name);
					}
				}
				if (t.task == "prove" || t.task == "bmc") {
					auto missing_defs = find_always_comb_missing_defaults(mo.module_name, rtl_files);
					if (!missing_defs.empty()) {
						std::string joined;
						size_t show = std::min<size_t>(missing_defs.size(), 6);
						for (size_t k = 0; k < show; ++k) {
							if (k > 0) joined += ", ";
							joined += missing_defs[k];
						}
						if (missing_defs.size() > show) {
							joined += std::format(" (+{} more)", missing_defs.size() - show);
						}
						fail_sec << std::format("- **Potential Unconstrained SMT Bits (`always_comb`)**: {} assigned inside `case`/`if` without a top-of-block default. Under `read_slang` + `smtbmc`, add top-of-block defaults before `case`/`if` to avoid unconstrained `$anyconst` values during k-induction.\n",
						                        joined);
					}
				}
				report << fail_sec.str();
				full_report << fail_sec.str();
			}

			if (!t.covers.empty()) {
				bool has_unreachable = false;
				for (const auto &c : t.covers) {
					if (!c.reached) {
						has_unreachable = true;
						break;
					}
				}
				std::ostringstream cov_sec;
				cov_sec << std::format("\n#### Coverpoints (`{}` / `{}`)\n\n", mo.module_name, t.task);
				cov_sec << "| Location | Status | Statement |\n";
				cov_sec << "|----------|--------|-----------|\n";
				for (const auto &c : t.covers) {
					std::string st = c.reached ? std::format("HIT (step {})", c.step) : "**UNREACHABLE**";
					cov_sec << std::format("| `{}:{}` | {} | `{}` |\n", c.file, c.line, st, c.snippet);
				}
				full_report << cov_sec.str();
				if (has_unreachable || args_.verbose) {
					report << cov_sec.str();
				} else {
					++collapsed_cover_tables;
				}
			}
		}

		std::string mod_src = mo.module_name;
		if (auto it = mod_to_file.find(mo.module_name); it != mod_to_file.end()) {
			mod_src = it->second;
		}
		std::string formal_log_uri;
		if (!mo.full_sby_log.empty()) {
			formal_log_uri = verilog::verilog_design_vfs::write_sidecar(
			    root_path.string(), mod_src, "formal.log", mo.full_sby_log);
		}

		if (!mo.raw_error.empty()) {
			std::string err_sec = std::format("\n#### SBY Error Output (`{}`)\n```\n{}```\n", mo.module_name, mo.raw_error);
			report << err_sec;
			full_report << err_sec;
		}
		if (!mo.loop_diag_md.empty()) {
			report << mo.loop_diag_md;
			full_report << mo.loop_diag_md;
		} else if (!mo.prep_summary.empty() && !mo.full_sby_log.empty()) {
			std::string psum = std::format("- **`prep` Cell Summary (`{}`)**: {}\n", mo.module_name, mo.prep_summary);
			report << psum;
			full_report << psum;
		}
		if (!formal_log_uri.empty()) {
			std::string log_hint = std::format(
			    "- **Full `.sby` & Failing Log**: `{}` *(read via `fs_read_lines`)*\n", formal_log_uri);
			report << log_hint;
			full_report << log_hint;
		}
		if (!mo.preserved_workdir_uri.empty()) {
			std::string wd_hint = std::format(
			    "- **Retained SBY Workdir (`keep_workdir=true`)**: `{}`\n", mo.preserved_workdir_uri);
			report << wd_hint;
			full_report << wd_hint;
		}

		// Persist per-module formal report to system://verilog/design/<rel_dir>/<stem>.formal.md
		std::string full_so_far = full_report.str();
		std::string mod_detail = (mod_full_start <= full_so_far.size()) ? full_so_far.substr(mod_full_start) : "";
		std::string per_mod_doc =
		    std::format("## Formal Verification Report: `{}` (`smtbmc {}`, depth={})\n\n"
		                "| Module | Property File(s) | Task | Depth | Status | Coverpoints | Time | Counterexample VCD |\n"
		                "|--------|------------------|------|-------|--------|-------------|------|--------------------|\n",
		                mo.module_name, solver, mo.effective_depth) +
		    mod_summary_rows[mo.module_name] + mod_detail;
		formal_sidecar_uris.push_back(
		    verilog::verilog_design_vfs::write_sidecar(root_path.string(), mod_src, "formal.md", per_mod_doc));
	}

	// Remove empty sby_formal directory unless keep_workdir was requested
	if (!args_.keep_workdir) {
		std::error_code rm_ec;
		fs::remove(formal_work_root, rm_ec);
	}

	// Persist full report to <project_tmp>/verilog_formal.md for system://verilog/formal.md
	{
		fs::path formal_report_path = base_tmp / "verilog_formal.md";
		std::ofstream rf(formal_report_path, std::ios::binary | std::ios::trunc);
		if (rf.is_open()) {
			rf << full_report.str();
		}
	}

	if (collapsed_cover_tables > 0) {
		if (is_cli) {
			report << std::format("\n> [!TIP] {} passing coverpoint table(s) collapsed for brevity. "
			                      "Re-run with `--verbose` to print all coverpoints inline.\n",
			                      collapsed_cover_tables);
		} else {
			std::string read_hint =
			    (formal_sidecar_uris.size() == 1)
			        ? std::format("`fs_read_lines(path=\"{}\")`", formal_sidecar_uris.front())
			        : std::string("`fs_read_lines(path=\"system://verilog/formal.md\")` or per-module files via `fs_list_dir(path=\"system://verilog/design/\")`");
			report << std::format("\n> [!TIP] {} passing coverpoint table(s) collapsed for brevity. "
			                      "Read full coverpoints with {}.\n",
			                      collapsed_cover_tables, read_hint);
		}
	}

	if (args_.depth_explicit && args_.depth != 20) {
		for (const auto &mo : outcomes) {
			if (!mo.formal_files_rel.empty() && mo.pragma_depth != args_.depth) {
				std::string hint = maybe_format_depth_pragma_hint(args_.depth, mo.formal_files_rel.front());
				if (!hint.empty()) {
					report << hint;
				}
				break;
			}
		}
	}

	for (const auto &mo : outcomes) {
		bool had_timeout = mo.timed_out;
		for (const auto &t : mo.tasks) {
			if (t.status == "TIMEOUT") {
				had_timeout = true;
				break;
			}
		}
		if (had_timeout && !mo.formal_files_rel.empty()) {
			std::string thint = maybe_format_timeout_pragma_hint(args_.timeout_sec, mo.formal_files_rel.front());
			if (!thint.empty()) {
				report << thint;
			}
			break;
		}
	}

	if (handle.is_cancelled()) {
		out_ok = false;
		out_summary = std::format("Formal verification cancelled ({} passed, {} failed)", pass_tasks, fail_tasks);
		set_failure(ctx, out_summary);
	} else if (fail_tasks > 0) {
		out_ok = false;
		out_summary = std::format("{} of {} formal task(s) failed", fail_tasks, pass_tasks + fail_tasks);
		set_failure(ctx, out_summary);
	} else {
		out_ok = true;
		out_summary = std::format("{} formal task(s) passed", pass_tasks);
		set_success(ctx, out_summary);
	}
	return report.str();
}

} // namespace tools
