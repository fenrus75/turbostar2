#include "plugins/verilog/verilog_design_vfs.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctre.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "fs_utils.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "vfs/system_vfs_provider.h"

namespace fs = std::filesystem;

namespace verilog
{

namespace
{

constexpr std::string_view kDesignPrefix = "verilog/design/";

std::string trim_sv(std::string_view sv)
{
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
		sv.remove_suffix(1);
	}
	return std::string(sv);
}

std::string collapse_ws(std::string_view sv)
{
	std::string out;
	out.reserve(sv.size());
	bool in_ws = false;
	for (char c : sv) {
		if (std::isspace(static_cast<unsigned char>(c))) {
			if (!out.empty() && !in_ws) {
				out.push_back(' ');
			}
			in_ws = true;
		} else {
			out.push_back(c);
			in_ws = false;
		}
	}
	while (!out.empty() && out.back() == ' ') {
		out.pop_back();
	}
	return out;
}

// Validate a relative VFS subpath under `verilog/design/` against path traversal and control bytes.
bool is_safe_design_subpath(std::string_view untrusted_subpath)
{
	if (untrusted_subpath.empty()) {
		return true;
	}
	if (untrusted_subpath.front() == '/' || untrusted_subpath.front() == '\\') {
		return false;
	}
	for (char c : untrusted_subpath) {
		if (c == '\0' || c == '\\') {
			return false;
		}
	}
	fs::path p(untrusted_subpath);
	if (p.is_absolute()) {
		return false;
	}
	for (const auto &part : p) {
		if (part == "..") {
			return false;
		}
	}
	return true;
}

fs::path design_disk_root()
{
	return fs::path(fs_utils::get_project_tmp_dir()) / "verilog_design";
}

fs::path current_project_root()
{
	std::string proj_dir = fs_utils::get_project_dir();
	if (!proj_dir.empty() && proj_dir != ".") {
		return fs::path(proj_dir);
	}
	std::error_code ec;
	fs::path cwd = fs::current_path(ec);
	return ec ? fs::path(".") : cwd;
}

std::string read_text_file(const fs::path &p)
{
	std::ifstream ifs(p, std::ios::binary);
	if (!ifs.is_open()) {
		return {};
	}
	std::ostringstream ss;
	ss << ifs.rdbuf();
	return ss.str();
}

std::string format_duration_sec(int64_t diff_sec)
{
	if (diff_sec < 0) {
		diff_sec = 0;
	}
	if (diff_sec < 60) {
		return std::format("{}s", diff_sec);
	}
	if (diff_sec < 3600) {
		return std::format("{}m {}s", diff_sec / 60, diff_sec % 60);
	}
	return std::format("{}h {}m", diff_sec / 3600, (diff_sec % 3600) / 60);
}

struct sidecar_freshness {
	bool is_stale{false};
	bool has_source{false};
	std::string ref_source_rel; // Most recently modified matching source file (`.sv` or `*_props.sv`)
	std::string delta_str;      // Formatted duration between sidecar and ref_source (or wall-clock age if no source)
};

// Strip known sidecar suffix (`.formal.md`, `.mutation.md`, `.coverage.md`, `.synthesis.log`)
// to recover the project-relative RTL stem (e.g. `src/alu_mod`).
std::string strip_sidecar_suffix(std::string_view safe_sub)
{
	for (std::string_view suf : {".formal.md", ".formal.log", ".mutation.md", ".coverage.md", ".toggles.md", ".gate_toggles.md", ".area.md", ".synthesis.log"}) {
		if (safe_sub.ends_with(suf) && safe_sub.size() > suf.size()) {
			return std::string(safe_sub.substr(0, safe_sub.size() - suf.size()));
		}
	}
	return {};
}

sidecar_freshness inspect_sidecar_freshness(const fs::path &proj_root,
                                            std::string_view safe_sub,
                                            const fs::path &disk_p)
{
	sidecar_freshness res;
	std::error_code ec;
	auto sidecar_mtime = fs::last_write_time(disk_p, ec);
	if (ec) {
		return res;
	}

	std::string stem = strip_sidecar_suffix(safe_sub);
	fs::file_time_type newest_src_mtime{};
	auto check_src = [&](const fs::path &cand, const std::string &rel_label) {
		std::error_code lec;
		if (!fs::is_regular_file(cand, lec)) {
			return;
		}
		auto src_mtime = fs::last_write_time(cand, lec);
		if (lec) {
			return;
		}
		if (!res.has_source || src_mtime > newest_src_mtime) {
			res.has_source = true;
			newest_src_mtime = src_mtime;
			res.ref_source_rel = rel_label;
		}
	};

	if (!stem.empty()) {
		for (const char *ext : {".sv", ".v"}) {
			std::string rel = stem + ext;
			check_src(proj_root / rel, rel);
		}
		if (safe_sub.ends_with(".formal.md") || safe_sub.ends_with(".formal.log") || safe_sub.ends_with(".mutation.md")) {
			std::string mod_name = fs::path(stem).filename().string();
			std::string props_rel = std::format("formal/{}_props.sv", mod_name);
			check_src(proj_root / props_rel, props_rel);
		}
	}

	if (res.has_source) {
		if (newest_src_mtime > sidecar_mtime) {
			res.is_stale = true;
			auto sec = std::chrono::duration_cast<std::chrono::seconds>(newest_src_mtime - sidecar_mtime).count();
			res.delta_str = format_duration_sec(sec);
		} else {
			res.is_stale = false;
			auto sec = std::chrono::duration_cast<std::chrono::seconds>(sidecar_mtime - newest_src_mtime).count();
			res.delta_str = format_duration_sec(sec);
		}
	} else {
		auto sec = std::chrono::duration_cast<std::chrono::seconds>(
		               fs::file_time_type::clock::now() - sidecar_mtime)
		               .count();
		res.delta_str = format_duration_sec(sec);
	}
	return res;
}

std::string format_freshness_tag(const sidecar_freshness &fresh)
{
	if (fresh.delta_str.empty()) {
		return "";
	}
	if (!fresh.has_source) {
		return std::format("generated {} ago", fresh.delta_str);
	}
	if (fresh.is_stale) {
		return std::format("generated {} before {}", fresh.delta_str, fresh.ref_source_rel);
	}
	return std::format("generated {} after {}", fresh.delta_str, fresh.ref_source_rel);
}

std::string decorate_sidecar_content(std::string_view safe_sub,
                                     const sidecar_freshness &fresh,
                                     std::string content)
{
	if (fresh.delta_str.empty()) {
		return content;
	}
	const bool is_log = safe_sub.ends_with(".log");
	std::string banner;
	if (fresh.is_stale) {
		if (is_log) {
			banner = std::format("# WARNING: STALE LOG — generated {} before {} was last modified.\n",
			                     fresh.delta_str, fresh.ref_source_rel);
		} else {
			banner = std::format("> [!WARNING] **STALE REPORT**: Generated {} before `{}` was last modified. "
			                     "Re-run the corresponding tool to refresh.\n\n",
			                     fresh.delta_str, fresh.ref_source_rel);
		}
	} else if (fresh.has_source) {
		if (is_log) {
			banner = std::format("# Generated {} after {} was last modified.\n",
			                     fresh.delta_str, fresh.ref_source_rel);
		} else {
			banner = std::format("*Generated {} after `{}` was last modified.*\n\n",
			                     fresh.delta_str, fresh.ref_source_rel);
		}
	} else {
		banner = is_log ? std::format("# Generated {} ago.\n", fresh.delta_str)
		                : std::format("*Generated {} ago.*\n\n", fresh.delta_str);
	}
	return banner + std::move(content);
}

// Resolve a `<rel_stem>.mermaid.template` subpath under `verilog/design/` to its underlying `.sv` or `.v` source file.
std::optional<fs::path> resolve_mermaid_source_file(const fs::path &proj_root, std::string_view safe_subpath)
{
	constexpr std::string_view kExt = ".mermaid.template";
	if (!safe_subpath.ends_with(kExt) || safe_subpath.size() <= kExt.size()) {
		return std::nullopt;
	}
	std::string stem(safe_subpath.substr(0, safe_subpath.size() - kExt.size()));
	std::error_code ec;
	for (const char *ext : {".sv", ".v"}) {
		fs::path cand = proj_root / (stem + ext);
		if (fs::is_regular_file(cand, ec)) {
			return cand;
		}
		ec.clear();
	}
	return std::nullopt;
}

bool is_ident_char(char c) noexcept
{
	return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool is_ident_start(char c) noexcept
{
	return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

// Simple SV tokenizer for FSM extraction (operates on comment-stripped source).
struct sv_token {
	std::string text;
	size_t pos{0};
};

std::vector<sv_token> tokenize_sv(std::string_view src)
{
	std::vector<sv_token> toks;
	size_t i = 0;
	while (i < src.size()) {
		if (std::isspace(static_cast<unsigned char>(src[i]))) {
			++i;
			continue;
		}
		if (src[i] == '"') {
			size_t start = i++;
			while (i < src.size() && src[i] != '"') {
				if (src[i] == '\\' && i + 1 < src.size()) ++i;
				++i;
			}
			if (i < src.size()) ++i;
			toks.push_back({std::string(src.substr(start, i - start)), start});
			continue;
		}
		if (is_ident_start(src[i])) {
			size_t start = i++;
			while (i < src.size() && is_ident_char(src[i])) ++i;
			toks.push_back({std::string(src.substr(start, i - start)), start});
			continue;
		}
		if (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '\'') {
			size_t start = i++;
			while (i < src.size() && (is_ident_char(src[i]) || src[i] == '\'')) ++i;
			toks.push_back({std::string(src.substr(start, i - start)), start});
			continue;
		}
		// Two-character operators
		if (i + 1 < src.size()) {
			std::string_view two = src.substr(i, 2);
			if (two == "<=" || two == "==" || two == "!=" || two == "&&" || two == "||" || two == ">=") {
				toks.push_back({std::string(two), i});
				i += 2;
				continue;
			}
		}
		toks.push_back({std::string(1, src[i]), i});
		++i;
	}
	return toks;
}

// Extract balanced parenthesized expression starting at toks[idx] == "(".
// Advances idx past the matching ")".
std::string parse_paren_expr(const std::vector<sv_token> &toks, size_t &idx, std::string_view src)
{
	if (idx >= toks.size() || toks[idx].text != "(") {
		return "";
	}
	size_t open_pos = toks[idx].pos;
	int depth = 0;
	while (idx < toks.size()) {
		if (toks[idx].text == "(") {
			++depth;
		} else if (toks[idx].text == ")") {
			--depth;
			if (depth == 0) {
				size_t close_pos = toks[idx].pos;
				++idx;
				if (close_pos > open_pos + 1) {
					return collapse_ws(src.substr(open_pos + 1, close_pos - (open_pos + 1)));
				}
				return "";
			}
		}
		++idx;
	}
	return "";
}

struct fsm_transition {
	std::string from;
	std::string to;
	std::string label;
};

// Maps a combinational enum helper variable (e.g. `after_exec`, `after_decode`) defined before
// `case (state)` in the same `always_comb` block to its resolved (target_state, guard_label) pairs.
using helper_target_map = std::map<std::string, std::vector<std::pair<std::string, std::string>>>;

std::string combine_guard_labels(std::string_view outer, std::string_view inner)
{
	if (outer.empty()) {
		return std::string(inner);
	}
	if (inner.empty()) {
		return std::string(outer);
	}
	if (outer == "else") {
		return std::string(inner);
	}
	if (inner == "else") {
		return std::format("{} / else", outer);
	}
	return std::format("{} && {}", outer, inner);
}

// Recursively extract target state transitions from an assignment RHS token slice `[start, end)`,
// handling plain enum states, combinational enum helper variables, self-holds (`next_state = state`),
// as well as arbitrarily nested/parenthesized ternary expressions such as
// `is_signed_reg ? ST_CHK_SGN : (is_16bit_reg ? ST_DONE : ST_PACK)`.
void extract_rhs_state_transitions(const std::vector<sv_token> &toks,
                                   size_t start,
                                   size_t end,
                                   std::string_view src,
                                   const std::string &from_state,
                                   std::string_view case_var,
                                   const helper_target_map &helper_targets,
                                   const std::set<std::string> &enum_states,
                                   const std::string &guard_label,
                                   std::vector<fsm_transition> &out_edges,
                                   std::vector<std::string> &out_warnings)
{
	// Strip matching outer parentheses: `(...)`
	while (start + 1 < end && toks[start].text == "(" && toks[end - 1].text == ")") {
		int d = 0;
		bool wraps_all = true;
		for (size_t k = start; k < end; ++k) {
			if (toks[k].text == "(") ++d;
			else if (toks[k].text == ")") --d;
			if (d == 0 && k + 1 < end) {
				wraps_all = false;
				break;
			}
		}
		if (!wraps_all) {
			break;
		}
		++start;
		--end;
	}
	if (start >= end) {
		return;
	}

	// Find top-level `?` and its matching `:`
	size_t qmark = end;
	size_t colon = end;
	int pdepth = 0;
	int qdepth = 0;
	for (size_t k = start; k < end; ++k) {
		if (toks[k].text == "(") {
			++pdepth;
		} else if (toks[k].text == ")") {
			--pdepth;
		} else if (pdepth == 0) {
			if (toks[k].text == "?") {
				if (qmark == end) {
					qmark = k;
				} else {
					++qdepth;
				}
			} else if (toks[k].text == ":" && qmark != end) {
				if (qdepth == 0) {
					colon = k;
					break;
				}
				--qdepth;
			}
		}
	}

	if (qmark < colon && colon < end) {
		std::string t_cond = collapse_ws(src.substr(toks[start].pos, toks[qmark].pos - toks[start].pos));
		std::string neg = (t_cond.find(' ') == std::string::npos && !t_cond.starts_with("!"))
		                      ? ("!" + t_cond)
		                      : std::format("!({})", t_cond);
		std::string true_guard = combine_guard_labels(guard_label, t_cond);
		std::string false_guard = combine_guard_labels(guard_label, neg);
		extract_rhs_state_transitions(toks, qmark + 1, colon, src, from_state, case_var, helper_targets,
		                              enum_states, true_guard, out_edges, out_warnings);
		extract_rhs_state_transitions(toks, colon + 1, end, src, from_state, case_var, helper_targets,
		                              enum_states, false_guard, out_edges, out_warnings);
		return;
	}

	if (start + 1 == end && enum_states.contains(toks[start].text)) {
		out_edges.push_back({from_state, toks[start].text, guard_label});
		return;
	}
	// Expand combinational enum helper variables (e.g. `after_decode`, `after_exec`)
	if (start + 1 == end) {
		if (auto it = helper_targets.find(toks[start].text); it != helper_targets.end() && !it->second.empty()) {
			for (const auto &[h_target, h_guard] : it->second) {
				out_edges.push_back({from_state, h_target, combine_guard_labels(guard_label, h_guard)});
			}
			return;
		}
		// Self-hold (`next_state = state;`) is a known no-op transition only when RHS is the case state var itself
		if (toks[start].text == case_var) {
			out_edges.push_back({from_state, from_state, guard_label});
			return;
		}
	}
	// Otherwise we encountered a dynamic/complex RHS expression (e.g. function call, saved state variable,
	// or bit-cast) that our static extractor cannot resolve — flag uncertainty explicitly!
	size_t expr_end = (end > start) ? (toks[end - 1].pos + toks[end - 1].text.size()) : toks[start].pos;
	std::string raw_rhs = collapse_ws(src.substr(toks[start].pos, expr_end - toks[start].pos));
	if (raw_rhs.size() > 60) {
		raw_rhs.resize(57);
		raw_rhs += "...";
	}
	out_warnings.push_back(std::format("unparsed next-state expression `{}` in {}", raw_rhs, from_state));
}

// Parse pre-`case` statements inside the enclosing `always_comb` block to collect combinational
// enum helper variable definitions (e.g. `if (need_store8) after_exec = ST_STORE8; else ...`).
void parse_helper_stmt(const std::vector<sv_token> &toks,
                       size_t &idx,
                       size_t limit,
                       std::string_view src,
                       std::string_view case_var,
                       const std::set<std::string> &state_vars,
                       const std::set<std::string> &enum_states,
                       const std::string &guard_label,
                       helper_target_map &helper_targets)
{
	if (idx >= limit) {
		return;
	}
	if (toks[idx].text == "begin") {
		++idx;
		if (idx + 1 < limit && toks[idx].text == ":") {
			idx += 2;
		}
		while (idx < limit && toks[idx].text != "end") {
			parse_helper_stmt(toks, idx, limit, src, case_var, state_vars, enum_states, guard_label,
			                  helper_targets);
		}
		if (idx < limit && toks[idx].text == "end") {
			++idx;
		}
		return;
	}
	if (toks[idx].text == "if") {
		++idx;
		std::string cond = parse_paren_expr(toks, idx, src);
		std::string then_guard = combine_guard_labels(guard_label, cond);
		parse_helper_stmt(toks, idx, limit, src, case_var, state_vars, enum_states, then_guard, helper_targets);
		if (idx < limit && toks[idx].text == "else") {
			++idx;
			if (idx < limit && toks[idx].text == "if") {
				parse_helper_stmt(toks, idx, limit, src, case_var, state_vars, enum_states, guard_label,
				                  helper_targets);
			} else {
				std::string else_guard = combine_guard_labels(guard_label, "else");
				parse_helper_stmt(toks, idx, limit, src, case_var, state_vars, enum_states, else_guard,
				                  helper_targets);
			}
		}
		return;
	}
	if (toks[idx].text == "case" || toks[idx].text == "casez" || toks[idx].text == "casex") {
		int cdepth = 1;
		++idx;
		while (idx < limit && cdepth > 0) {
			if (toks[idx].text == "case" || toks[idx].text == "casez" || toks[idx].text == "casex") ++cdepth;
			else if (toks[idx].text == "endcase") --cdepth;
			++idx;
		}
		return;
	}
	if (state_vars.contains(toks[idx].text) && toks[idx].text != case_var && idx + 2 < limit &&
	    (toks[idx + 1].text == "=" || toks[idx + 1].text == "<=")) {
		std::string lhs = toks[idx].text;
		idx += 2;
		size_t rhs_start = idx;
		size_t semi = idx;
		while (semi < limit && toks[semi].text != ";") {
			++semi;
		}
		std::vector<fsm_transition> tmp_edges;
		std::vector<std::string> ignored_warnings;
		extract_rhs_state_transitions(toks, rhs_start, semi, src, lhs, case_var, helper_targets, enum_states,
		                              guard_label, tmp_edges, ignored_warnings);
		auto &vec = helper_targets[lhs];
		for (const auto &e : tmp_edges) {
			vec.emplace_back(e.to, e.label);
		}
		idx = (semi < limit) ? (semi + 1) : limit;
		return;
	}
	while (idx < limit && toks[idx].text != ";" && toks[idx].text != "end" && toks[idx].text != "endcase") {
		if (toks[idx].text == "begin") {
			int d = 1;
			++idx;
			while (idx < limit && d > 0) {
				if (toks[idx].text == "begin") ++d;
				else if (toks[idx].text == "end") --d;
				++idx;
			}
			return;
		}
		++idx;
	}
	if (idx < limit && toks[idx].text == ";") {
		++idx;
	}
}

// Recursively parse a statement or `begin ... end` block inside a `case (state)` branch,
// recording every transition assigned to one of `state_vars` where the RHS is a known enum state.
void parse_branch_stmt(const std::vector<sv_token> &toks,
                       size_t &idx,
                       size_t limit,
                       std::string_view src,
                       const std::string &from_state,
                       std::string_view case_var,
                       const helper_target_map &helper_targets,
                       const std::set<std::string> &state_vars,
                       const std::set<std::string> &enum_states,
                       const std::string &guard_label,
                       std::vector<fsm_transition> &out_edges,
                       std::vector<std::string> &out_warnings)
{
	if (idx >= limit) {
		return;
	}

	if (toks[idx].text == "begin") {
		++idx;
		// Optional named block `: block_name`
		if (idx + 1 < limit && toks[idx].text == ":") {
			idx += 2;
		}
		while (idx < limit && toks[idx].text != "end") {
			parse_branch_stmt(toks, idx, limit, src, from_state, case_var, helper_targets, state_vars,
			                  enum_states, guard_label, out_edges, out_warnings);
		}
		if (idx < limit && toks[idx].text == "end") {
			++idx;
		}
		return;
	}

	if (toks[idx].text == "if") {
		++idx;
		std::string cond = parse_paren_expr(toks, idx, src);
		std::string then_guard = combine_guard_labels(guard_label, cond);
		parse_branch_stmt(toks, idx, limit, src, from_state, case_var, helper_targets, state_vars,
		                  enum_states, then_guard, out_edges, out_warnings);
		if (idx < limit && toks[idx].text == "else") {
			++idx;
			if (idx < limit && toks[idx].text == "if") {
				// `else if` keeps its own crisp condition label rather than accumulating long negated chains
				parse_branch_stmt(toks, idx, limit, src, from_state, case_var, helper_targets, state_vars,
				                  enum_states, guard_label, out_edges, out_warnings);
			} else {
				std::string else_guard = combine_guard_labels(guard_label, "else");
				parse_branch_stmt(toks, idx, limit, src, from_state, case_var, helper_targets, state_vars,
				                  enum_states, else_guard, out_edges, out_warnings);
			}
		}
		return;
	}

	// Nested `case`/`casez`/`casex` inside a state branch: flag uncertainty if it assigns any state var
	if (toks[idx].text == "case" || toks[idx].text == "casez" || toks[idx].text == "casex") {
		int cdepth = 1;
		bool assigns_state = false;
		++idx;
		while (idx < limit && cdepth > 0) {
			if (toks[idx].text == "case" || toks[idx].text == "casez" || toks[idx].text == "casex") {
				++cdepth;
			} else if (toks[idx].text == "endcase") {
				--cdepth;
			} else if (state_vars.contains(toks[idx].text) && idx + 1 < limit &&
			           (toks[idx + 1].text == "=" || toks[idx + 1].text == "<=")) {
				assigns_state = true;
			}
			++idx;
		}
		if (assigns_state) {
			out_warnings.push_back(std::format("nested case(...) assigns state inside {} (transitions may be omitted)", from_state));
		}
		return;
	}

	// Assignment: `<state_var> = <rhs>;` or `<state_var> <= <rhs>;`
	if (state_vars.contains(toks[idx].text) && idx + 2 < limit &&
	    (toks[idx + 1].text == "=" || toks[idx + 1].text == "<=")) {
		idx += 2;
		size_t rhs_start = idx;
		size_t semi = idx;
		while (semi < limit && toks[semi].text != ";") {
			++semi;
		}
		// Recursively extract transitions from RHS (plain state, helper var, or nested/parenthesized ternaries)
		extract_rhs_state_transitions(toks, rhs_start, semi, src, from_state, case_var, helper_targets,
		                              enum_states, guard_label, out_edges, out_warnings);
		idx = (semi < limit) ? (semi + 1) : limit;
		return;
	}

	// Skip any other statement up to `;` (or `endcase` / `end`)
	while (idx < limit && toks[idx].text != ";" && toks[idx].text != "end" && toks[idx].text != "endcase") {
		if (toks[idx].text == "begin") {
			int d = 1;
			++idx;
			while (idx < limit && d > 0) {
				if (toks[idx].text == "begin") ++d;
				else if (toks[idx].text == "end") --d;
				++idx;
			}
			return;
		}
		++idx;
	}
	if (idx < limit && toks[idx].text == ";") {
		++idx;
	}
}

std::string sanitize_mermaid_label(std::string_view label)
{
	std::string out;
	out.reserve(label.size());
	for (char c : label) {
		if (c == '\n' || c == '\r') {
			out.push_back(' ');
		} else if (c == ':') {
			out.push_back(';');
		} else {
			out.push_back(c);
		}
	}
	if (out.size() > 72) {
		out.resize(69);
		out += "...";
	}
	return out;
}

} // namespace

std::string verilog_design_vfs::relative_design_stem(std::string_view project_root,
                                                     std::string_view source_file)
{
	std::error_code ec;
	fs::path src_p(source_file);
	fs::path rel = src_p;
	if (!project_root.empty()) {
		fs::path root_canon = fs::weakly_canonical(fs::path(project_root), ec);
		ec.clear();
		fs::path src_canon = fs::weakly_canonical(src_p, ec);
		ec.clear();
		fs::path r = fs::relative(src_canon, root_canon, ec);
		if (!ec && !r.empty() && !r.generic_string().starts_with("..")) {
			rel = r;
		}
	}
	rel.replace_extension("");
	std::string s = rel.generic_string();
	while (!s.empty() && s.front() == '/') {
		s.erase(0, 1);
	}
	if (s.starts_with("./")) {
		s.erase(0, 2);
	}
	return s;
}

std::string verilog_design_vfs::sidecar_uri(std::string_view project_root,
                                            std::string_view source_file,
                                            std::string_view kind)
{
	std::string stem = relative_design_stem(project_root, source_file);
	if (stem.empty()) {
		stem = fs::path(source_file).stem().string();
	}
	return std::format("system://{}{}.{}", kDesignPrefix, stem, kind);
}

fs::path verilog_design_vfs::sidecar_disk_path(std::string_view project_root,
                                               std::string_view source_file,
                                               std::string_view kind)
{
	std::string stem = relative_design_stem(project_root, source_file);
	if (stem.empty()) {
		stem = fs::path(source_file).stem().string();
	}
	return design_disk_root() / std::format("{}.{}", stem, kind);
}

std::string verilog_design_vfs::write_sidecar(std::string_view project_root,
                                              std::string_view source_file,
                                              std::string_view kind,
                                              std::string_view content)
{
	fs::path dest = sidecar_disk_path(project_root, source_file, kind);
	std::error_code ec;
	fs::create_directories(dest.parent_path(), ec);
	std::ofstream ofs(dest, std::ios::binary | std::ios::trunc);
	if (ofs.is_open()) {
		ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	}
	return sidecar_uri(project_root, source_file, kind);
}

std::optional<std::string> verilog_design_vfs::extract_fsm_mermaid(std::string_view sv_source,
                                                                   std::string_view source_label)
{
	std::string clean = verilog_module_scanner::strip_comments(std::string(sv_source));

	// 1. Find `typedef enum ... { ... } <enum_type>;` declarations
	struct enum_def {
		std::string type_name;
		std::vector<std::string> state_order;
		std::set<std::string> state_set;
	};
	std::vector<enum_def> enums;
	for (auto m : ctre::search_all<R"(typedef\s+enum\b[^{]*\{([^}]+)\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;)">(clean)) {
		std::string body = m.get<1>().to_string();
		std::string tname = m.get<2>().to_string();
		enum_def ed;
		ed.type_name = tname;
		size_t pos = 0;
		while (pos < body.size()) {
			size_t comma = body.find(',', pos);
			std::string_view item = (comma == std::string_view::npos) ? std::string_view(body).substr(pos)
			                                                          : std::string_view(body).substr(pos, comma - pos);
			pos = (comma == std::string_view::npos) ? body.size() : (comma + 1);
			if (size_t eq = item.find('='); eq != std::string_view::npos) {
				item = item.substr(0, eq);
			}
			std::string sname = trim_sv(item);
			if (!sname.empty() && is_ident_start(sname.front())) {
				ed.state_order.push_back(sname);
				ed.state_set.insert(sname);
			}
		}
		if (ed.state_order.size() >= 2) {
			enums.push_back(std::move(ed));
		}
	}
	if (enums.empty()) {
		return std::nullopt;
	}

	auto toks = tokenize_sv(clean);
	if (toks.empty()) {
		return std::nullopt;
	}

	// 2. For each enum type, find variables declared with that type and `case (<var>)` transition tables
	for (const auto &ed : enums) {
		std::set<std::string> state_vars;
		for (size_t i = 0; i + 1 < toks.size(); ++i) {
			if (toks[i].text == ed.type_name && is_ident_start(toks[i + 1].text.front())) {
				size_t j = i + 1;
				while (j < toks.size() && toks[j].text != ";" && toks[j].text != ")" && toks[j].text != "(") {
					if (is_ident_start(toks[j].text.front())) {
						state_vars.insert(toks[j].text);
					}
					++j;
					while (j < toks.size() && toks[j].text != "," && toks[j].text != ";" &&
					       toks[j].text != ")" && toks[j].text != "(") {
						++j;
					}
					if (j < toks.size() && toks[j].text == ",") {
						++j;
					}
				}
			}
		}
		if (state_vars.empty()) {
			continue;
		}

		// Detect reset state (e.g. `if (rst) ... state <= ST_RESET;`)
		std::string reset_state;
		std::string reset_cond;
		for (size_t i = 0; i + 3 < toks.size(); ++i) {
			if (toks[i].text == "if" && toks[i + 1].text == "(") {
				size_t k = i + 1;
				std::string cond = parse_paren_expr(toks, k, clean);
				if (cond.find("rst") == std::string::npos && cond.find("reset") == std::string::npos &&
				    cond.find("RST") == std::string::npos) {
					continue;
				}
				// Scan the reset block (up to `end` or `;`) for `<state_var> <= <ENUM_STATE>`
				size_t scan_end = std::min(toks.size(), k + 40);
				for (size_t s = k; s + 2 < scan_end; ++s) {
					if (toks[s].text == "else") break;
					if (state_vars.contains(toks[s].text) &&
					    (toks[s + 1].text == "<=" || toks[s + 1].text == "=") &&
					    ed.state_set.contains(toks[s + 2].text)) {
						reset_state = toks[s + 2].text;
						reset_cond = cond;
						break;
					}
				}
				if (!reset_state.empty()) {
					break;
				}
			}
		}

		// Find `case (<state_var>)` ... `endcase` blocks
		std::vector<fsm_transition> edges;
		std::vector<std::string> warnings;
		for (size_t i = 0; i + 3 < toks.size(); ++i) {
			if (toks[i].text != "case" && toks[i].text != "casez" && toks[i].text != "casex") {
				continue;
			}
			size_t k = i + 1;
			std::string sel = parse_paren_expr(toks, k, clean);
			if (!state_vars.contains(sel)) {
				continue;
			}
			// Find matching `endcase`
			size_t endcase_idx = k;
			int cdepth = 1;
			while (endcase_idx < toks.size() && cdepth > 0) {
				if (toks[endcase_idx].text == "case" || toks[endcase_idx].text == "casez" ||
				    toks[endcase_idx].text == "casex") {
					++cdepth;
				} else if (toks[endcase_idx].text == "endcase") {
					--cdepth;
					if (cdepth == 0) break;
				}
				++endcase_idx;
			}

			// Collect combinational enum helper variables (e.g. `after_exec`, `after_decode`)
			// defined earlier in the same enclosing `always_comb`/`always` block before `case (sel)`.
			helper_target_map helper_targets;
			size_t case_stmt_start = i;
			if (case_stmt_start > 0 &&
			    (toks[case_stmt_start - 1].text == "unique" || toks[case_stmt_start - 1].text == "priority")) {
				--case_stmt_start;
			}
			size_t block_begin = case_stmt_start;
			int rev_bdepth = 0;
			bool found_block = false;
			for (size_t back = case_stmt_start; back > 0; --back) {
				const std::string &bt = toks[back - 1].text;
				if (bt == "end" || bt == "endcase") {
					++rev_bdepth;
				} else if (bt == "begin" || bt == "case" || bt == "casez" || bt == "casex") {
					if (rev_bdepth == 0) {
						if (bt == "begin") {
							block_begin = back - 1;
							found_block = true;
						}
						break;
					}
					--rev_bdepth;
				} else if (rev_bdepth == 0 &&
				           (bt == "always_comb" || bt == "always_ff" || bt == "always" || bt == "endmodule")) {
					break;
				}
			}
			if (found_block) {
				size_t h_idx = block_begin + 1;
				if (h_idx + 1 < case_stmt_start && toks[h_idx].text == ":") {
					h_idx += 2;
				}
				while (h_idx < case_stmt_start) {
					parse_helper_stmt(toks, h_idx, case_stmt_start, clean, sel, state_vars, ed.state_set,
					                  "", helper_targets);
				}
			}

			// Walk each `<ENUM_STATE>:` branch
			while (k < endcase_idx) {
				if (ed.state_set.contains(toks[k].text) && k + 1 < endcase_idx && toks[k + 1].text == ":") {
					std::string from_st = toks[k].text;
					k += 2;
					parse_branch_stmt(toks, k, endcase_idx, clean, from_st, sel, helper_targets, state_vars,
					                  ed.state_set, "", edges, warnings);
				} else {
					++k;
				}
			}

			// Also scan post-`endcase` overrides within the same `always_comb`/`always_ff` block
			// (e.g. `if ((state == ST_CHECK) && (div_is_zero || add_cout)) next_state = ST_DONE;`).
			size_t post = (endcase_idx < toks.size()) ? (endcase_idx + 1) : toks.size();
			int bdepth = 1;
			while (post < toks.size() && bdepth > 0) {
				if (toks[post].text == "begin") {
					++bdepth;
					++post;
					continue;
				}
				if (toks[post].text == "end") {
					--bdepth;
					++post;
					continue;
				}
				if (toks[post].text == "if" && post + 1 < toks.size() && toks[post + 1].text == "(") {
					size_t cond_start = post + 1;
					size_t after_cond = cond_start;
					std::string cond_str = parse_paren_expr(toks, after_cond, clean);
					// Check if condition references `<state_var> == <ENUM_STATE>`
					std::string matched_from;
					for (size_t c = cond_start; c + 2 < after_cond; ++c) {
						if (state_vars.contains(toks[c].text) && toks[c + 1].text == "==" &&
						    ed.state_set.contains(toks[c + 2].text)) {
							matched_from = toks[c + 2].text;
							break;
						}
					}
					if (!matched_from.empty()) {
						post = after_cond;
						parse_branch_stmt(toks, post, toks.size(), clean, matched_from, sel, helper_targets,
						                  state_vars, ed.state_set, cond_str, edges, warnings);
						continue;
					}
				}
				// Unattributed post-endcase state assignment (no `state == ST_X` guard)
				if (state_vars.contains(toks[post].text) && post + 1 < toks.size() &&
				    (toks[post + 1].text == "=" || toks[post + 1].text == "<=")) {
					warnings.push_back(std::format("post-endcase override assigns `{}` without an explicit `state == <STATE>` guard",
					                               toks[post].text));
				}
				++post;
			}
		}

		if (edges.empty()) {
			continue;
		}

		// Deduplicate identical (from, to, label) edges while preserving source order
		std::vector<fsm_transition> unique_edges;
		std::set<std::string> seen_edge_keys;
		std::set<std::string> has_outgoing;
		std::set<std::string> has_incoming;
		if (!reset_state.empty()) {
			has_incoming.insert(reset_state);
		}
		for (const auto &e : edges) {
			std::string clean_lbl = sanitize_mermaid_label(e.label);
			std::string key = std::format("{}->{}|{}", e.from, e.to, clean_lbl);
			if (seen_edge_keys.insert(key).second) {
				unique_edges.push_back({e.from, e.to, std::move(clean_lbl)});
				has_outgoing.insert(e.from);
				has_incoming.insert(e.to);
			}
		}

		std::ostringstream oss;
		oss << std::format("%% FSM TEMPLATE (best-effort draft extracted from {} — {}: {} states, {} transitions)\n",
		                   source_label.empty() ? "RTL" : source_label,
		                   ed.type_name, ed.state_order.size(), unique_edges.size());
		oss << "%% Starting point for retrofitting a sibling .mermaid specification file; review and refine against RTL.\n";
		if (!warnings.empty()) {
			std::set<std::string> seen_w;
			for (const auto &w : warnings) {
				if (seen_w.insert(w).second) {
					oss << std::format("%% WARNING (partial extraction): {}\n", w);
				}
			}
		}
		oss << "stateDiagram-v2\n";
		if (!reset_state.empty()) {
			oss << std::format("    [*] --> {} : {}\n", reset_state, sanitize_mermaid_label(reset_cond));
		}
		for (const auto &e : unique_edges) {
			if (e.label.empty()) {
				oss << std::format("    {} --> {}\n", e.from, e.to);
			} else {
				oss << std::format("    {} --> {} : {}\n", e.from, e.to, e.label);
			}
		}

		// Flag states with no outgoing or no incoming transitions as helpful sanity comments
		for (const auto &st : ed.state_order) {
			if (!has_incoming.contains(st)) {
				oss << std::format("    %% Note: state {} has no incoming transition in case(state)\n", st);
			}
			if (!has_outgoing.contains(st)) {
				oss << std::format("    %% Note: state {} has no outgoing transition in case(state)\n", st);
			}
		}
		return oss.str();
	}

	return std::nullopt;
}

void verilog_design_vfs::register_vfs_subtree()
{
	static std::atomic<bool> registered{false};
	if (registered.exchange(true)) {
		return;
	}

	turbostar::system_vfs_provider::register_extension_registrar([](turbostar::system_vfs_provider &provider) {
		provider.register_description(
		    "verilog/design",
		    "Mirrored RTL design hierarchy holding per-module formal (.formal.md, .formal.log), mutation (.mutation.md), "
		    "coverage (.coverage.md), synthesis log (.synthesis.log), and FSM starter template (.mermaid.template) sidecars.");

		turbostar::dynamic_subtree_handler handler;

		handler.exists = [](const std::string &path) -> bool {
			if (path == "verilog/design" || path == "verilog/design/") {
				return true;
			}
			if (!path.starts_with(kDesignPrefix)) {
				return false;
			}
			std::string untrusted_sub = path.substr(kDesignPrefix.size());
			while (!untrusted_sub.empty() && untrusted_sub.back() == '/') {
				untrusted_sub.pop_back();
			}
			if (!is_safe_design_subpath(untrusted_sub)) {
				return false;
			}
			const std::string &safe_sub = untrusted_sub;
			std::error_code ec;
			fs::path disk_p = design_disk_root() / safe_sub;
			if (fs::exists(disk_p, ec)) {
				return true;
			}
			ec.clear();
			fs::path proj_root = current_project_root();
			if (fs::is_directory(proj_root / safe_sub, ec)) {
				return true;
			}
			ec.clear();
			if (auto sv_src = resolve_mermaid_source_file(proj_root, safe_sub)) {
				return extract_fsm_mermaid(read_text_file(*sv_src), safe_sub).has_value();
			}
			return false;
		};

		handler.read_file = [](const std::string &path,
		                       const std::string & /*query*/) -> std::optional<agentlib::vfs_file_handle> {
			if (!path.starts_with(kDesignPrefix)) {
				return std::nullopt;
			}
			std::string untrusted_sub = path.substr(kDesignPrefix.size());
			if (!is_safe_design_subpath(untrusted_sub) || untrusted_sub.empty()) {
				return std::nullopt;
			}
			const std::string &safe_sub = untrusted_sub;

			std::string content;
			std::error_code ec;
			fs::path disk_p = design_disk_root() / safe_sub;
			if (fs::is_regular_file(disk_p, ec)) {
				auto fresh = inspect_sidecar_freshness(current_project_root(), safe_sub, disk_p);
				content = decorate_sidecar_content(safe_sub, fresh, read_text_file(disk_p));
			} else if (auto sv_src = resolve_mermaid_source_file(current_project_root(), safe_sub)) {
				fs::path rel_sv = fs::relative(*sv_src, current_project_root(), ec);
				std::string lbl = (!ec && !rel_sv.empty()) ? rel_sv.generic_string() : sv_src->filename().string();
				auto mermaid = extract_fsm_mermaid(read_text_file(*sv_src), lbl);
				if (!mermaid.has_value()) {
					return std::nullopt;
				}
				content = std::move(*mermaid);
			} else {
				return std::nullopt;
			}

			return std::make_shared<agentlib::string_content_buffer>(std::move(content));
		};

		handler.get_file_info = [](const std::string &clean_path) -> std::optional<agentlib::vfs_file_info> {
			if (clean_path == "verilog/design" || clean_path == "verilog/design/") {
				agentlib::vfs_file_info info;
				info.uri = "system://verilog/design/";
				info.type = 'D';
				info.details = "Mirrored RTL design hierarchy (per-module formal, mutation, coverage, synthesis, and .mermaid.template sidecars)";
				return info;
			}
			if (!clean_path.starts_with(kDesignPrefix)) {
				return std::nullopt;
			}
			std::string untrusted_sub = clean_path.substr(kDesignPrefix.size());
			while (!untrusted_sub.empty() && untrusted_sub.back() == '/') {
				untrusted_sub.pop_back();
			}
			if (!is_safe_design_subpath(untrusted_sub)) {
				return std::nullopt;
			}
			const std::string &safe_sub = untrusted_sub;

			std::error_code ec;
			fs::path disk_p = design_disk_root() / safe_sub;
			if (fs::is_regular_file(disk_p, ec)) {
				auto fresh = inspect_sidecar_freshness(current_project_root(), safe_sub, disk_p);
				std::string content = decorate_sidecar_content(safe_sub, fresh, read_text_file(disk_p));
				agentlib::vfs_file_info info;
				info.uri = "system://" + std::string(kDesignPrefix) + safe_sub;
				info.type = 'F';
				info.size = content.size();
				info.size_in_lines = static_cast<size_t>(std::count(content.begin(), content.end(), '\n')) + 1;
				std::string tag = format_freshness_tag(fresh);
				info.details = fresh.is_stale
				                   ? std::format("[STALE — {}] Persisted per-module Verilog report", tag)
				                   : std::format("Persisted per-module Verilog report ({})", tag);
				return info;
			}
			ec.clear();
			fs::path proj_root = current_project_root();
			if (fs::is_directory(disk_p, ec) || fs::is_directory(proj_root / safe_sub, ec)) {
				agentlib::vfs_file_info info;
				info.uri = "system://" + std::string(kDesignPrefix) + safe_sub + "/";
				info.type = 'D';
				info.details = "RTL design sidecar directory";
				return info;
			}
			ec.clear();
			if (auto sv_src = resolve_mermaid_source_file(proj_root, safe_sub)) {
				auto mermaid = extract_fsm_mermaid(read_text_file(*sv_src), safe_sub);
				if (mermaid.has_value()) {
					agentlib::vfs_file_info info;
					info.uri = "system://" + std::string(kDesignPrefix) + safe_sub;
					info.type = 'F';
					info.size = mermaid->size();
					info.size_in_lines = static_cast<size_t>(std::count(mermaid->begin(), mermaid->end(), '\n')) + 1;
					info.details = "Live FSM stateDiagram-v2 extracted from RTL";
					return info;
				}
			}
			return std::nullopt;
		};

		handler.list_directory = [](const std::string &norm_prefix) -> std::vector<agentlib::vfs_file_info> {
			std::vector<agentlib::vfs_file_info> results;
			if (!norm_prefix.starts_with(kDesignPrefix)) {
				return results;
			}
			std::string untrusted_sub = norm_prefix.substr(kDesignPrefix.size());
			while (!untrusted_sub.empty() && untrusted_sub.back() == '/') {
				untrusted_sub.pop_back();
			}
			if (!is_safe_design_subpath(untrusted_sub)) {
				return results;
			}
			const std::string &safe_sub = untrusted_sub;
			std::map<std::string, agentlib::vfs_file_info> entries;

			auto add_rel_entry = [&](const std::string &rel_path, char type, size_t size, size_t lines,
			                         std::string details) {
				std::string_view rem = rel_path;
				if (!safe_sub.empty()) {
					std::string pfx = safe_sub + "/";
					if (!rem.starts_with(pfx)) {
						return;
					}
					rem.remove_prefix(pfx.size());
				}
				if (rem.empty()) {
					return;
				}
				size_t slash = rem.find('/');
				if (slash != std::string_view::npos) {
					std::string dir_name(rem.substr(0, slash));
					std::string uri = safe_sub.empty()
					                      ? std::format("system://{}{}/", kDesignPrefix, dir_name)
					                      : std::format("system://{}{}/{}/", kDesignPrefix, safe_sub, dir_name);
					if (!entries.contains(uri)) {
						agentlib::vfs_file_info info;
						info.uri = uri;
						info.type = 'D';
						info.details = "RTL design sidecar directory";
						entries[uri] = std::move(info);
					}
				} else {
					std::string uri = std::format("system://{}{}", kDesignPrefix, rel_path);
					if (!entries.contains(uri)) {
						agentlib::vfs_file_info info;
						info.uri = uri;
						info.type = type;
						info.size = size;
						info.size_in_lines = lines;
						info.details = std::move(details);
						entries[uri] = std::move(info);
					}
				}
			};

			// 1. Persisted sidecar reports under <project_tmp>/verilog_design/
			std::error_code ec;
			fs::path disk_root = design_disk_root();
			if (fs::is_directory(disk_root, ec)) {
				for (const auto &it : fs::recursive_directory_iterator(
				         disk_root, fs::directory_options::skip_permission_denied, ec)) {
					if (it.is_regular_file(ec)) {
						fs::path rel = fs::relative(it.path(), disk_root, ec);
						if (!ec && !rel.empty()) {
							std::string rel_s = rel.generic_string();
							std::string_view rem = rel_s;
							if (!safe_sub.empty()) {
								if (!rem.starts_with(safe_sub) || rem.size() <= safe_sub.size() ||
								    rem[safe_sub.size()] != '/') {
									ec.clear();
									continue;
								}
								rem.remove_prefix(safe_sub.size() + 1);
							}
							if (rem.empty()) {
								ec.clear();
								continue;
							}
							// Only direct children need file reads/freshness checks; deeper files only contribute a directory entry.
							if (rem.find('/') != std::string_view::npos) {
								add_rel_entry(rel_s, 'D', 0, 0, "");
								ec.clear();
								continue;
							}
							auto fresh = inspect_sidecar_freshness(current_project_root(), rel_s, it.path());
							std::string content = decorate_sidecar_content(rel_s, fresh, read_text_file(it.path()));
							size_t lines = static_cast<size_t>(std::count(content.begin(), content.end(), '\n')) + 1;
							std::string desc = "Persisted per-module Verilog verification report";
							if (rel_s.ends_with(".formal.md")) desc = "Per-module SymbiYosys formal verification report";
							else if (rel_s.ends_with(".formal.log")) desc = "Per-module SymbiYosys failing .sby script and full solver/prep log";
							else if (rel_s.ends_with(".mutation.md")) desc = "Per-module formal/sim mutation coverage report";
							else if (rel_s.ends_with(".coverage.md")) desc = "Per-module Verilator line/port coverage report";
							else if (rel_s.ends_with(".toggles.md")) desc = "Per-module RTL switching-activity / toggle-rate report";
							else if (rel_s.ends_with(".gate_toggles.md")) desc = "Per-module post-synthesis gate-level switching-activity report";
							else if (rel_s.ends_with(".area.md")) desc = "Per-module post-synthesis FPGA area & RTL hotspot report";
							else if (rel_s.ends_with(".synthesis.log")) desc = "Per-module Verilator/Yosys/nextpnr synthesis log";
							std::string tag = format_freshness_tag(fresh);
							if (fresh.is_stale) {
								desc = std::format("[STALE — {}] {}", tag, desc);
							} else if (!tag.empty()) {
								desc = std::format("{} ({})", desc, tag);
							}
							add_rel_entry(rel_s, 'F', content.size(), lines, std::move(desc));
						}
					}
					ec.clear();
				}
			}

			// 2. Best-effort FSM .mermaid.template starter entries for synthesizable RTL files containing a detected FSM
			fs::path proj_root = current_project_root();
			auto rtl_files = verilog_module_scanner::find_synthesizable_files(proj_root.string());
			for (const auto &f : rtl_files) {
				std::string stem = relative_design_stem(proj_root.string(), f);
				if (stem.empty()) {
					continue;
				}
				std::string m_rel = stem + ".mermaid.template";
				std::string_view rem = m_rel;
				if (!safe_sub.empty()) {
					if (!rem.starts_with(safe_sub) || rem.size() <= safe_sub.size() ||
					    rem[safe_sub.size()] != '/') {
						continue;
					}
					rem.remove_prefix(safe_sub.size() + 1);
				}
				if (rem.empty()) {
					continue;
				}
				// If this entry lives in a subdirectory that is already present in `entries`, skip reading/parsing the RTL file.
				if (size_t slash = rem.find('/'); slash != std::string_view::npos) {
					std::string_view dir_name = rem.substr(0, slash);
					std::string dir_uri = safe_sub.empty()
					                          ? std::format("system://{}{}/", kDesignPrefix, dir_name)
					                          : std::format("system://{}{}/{}/", kDesignPrefix, safe_sub, dir_name);
					if (entries.contains(dir_uri)) {
						continue;
					}
				}
				auto mermaid = extract_fsm_mermaid(read_text_file(f), stem + ".sv");
				if (mermaid.has_value()) {
					size_t lines = static_cast<size_t>(std::count(mermaid->begin(), mermaid->end(), '\n')) + 1;
					add_rel_entry(m_rel, 'F', mermaid->size(), lines,
					              "Best-effort FSM stateDiagram-v2 starter template for retrofitting .mermaid");
				}
			}

			results.reserve(entries.size());
			for (auto &[_, info] : entries) {
				results.push_back(std::move(info));
			}
			return results;
		};

		provider.register_subtree_handler(std::string(kDesignPrefix), std::move(handler));
	});
}

} // namespace verilog
