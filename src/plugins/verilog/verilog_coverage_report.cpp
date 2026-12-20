#include "plugins/verilog/verilog_coverage_report.h"

#include "mapped_file.h"
#include "plugins/verilog/verilog_module_scanner.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace verilog
{

namespace
{

// Parse Verilator S-field line span list, e.g. "132-139,141" -> {132..139, 141}.
void parse_line_spans(std::string_view span_str, std::vector<int> &out_lines)
{
	size_t pos = 0;
	while (pos < span_str.size()) {
		size_t comma = span_str.find(',', pos);
		std::string_view part = (comma == std::string_view::npos) ? span_str.substr(pos) : span_str.substr(pos, comma - pos);
		pos = (comma == std::string_view::npos) ? span_str.size() : (comma + 1);
		if (part.empty()) {
			continue;
		}
		size_t dash = part.find('-');
		try {
			if (dash == std::string_view::npos) {
				int ln = std::stoi(std::string(part));
				if (ln > 0) {
					out_lines.push_back(ln);
				}
			} else {
				int s = std::stoi(std::string(part.substr(0, dash)));
				int e = std::stoi(std::string(part.substr(dash + 1)));
				if (s > 0 && e >= s && (e - s) <= 2000) {
					for (int ln = s; ln <= e; ++ln) {
						out_lines.push_back(ln);
					}
				}
			}
		} catch (...) {
			// Ignore malformed span token
		}
	}
}

std::string trim_sv_line(std::string_view sv)
{
	while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
		sv.remove_suffix(1);
	}
	constexpr size_t kMaxSnippetLen = 110;
	if (sv.size() > kMaxSnippetLen) {
		return std::string(sv.substr(0, kMaxSnippetLen - 3)) + "...";
	}
	return std::string(sv);
}

std::string build_range_snippet(const fs::path &full_path, int start_ln, int end_ln)
{
	std::string err;
	auto mf = mapped_file::get_cached(full_path.string(), err, /*populate=*/false);
	if (!mf) {
		return "";
	}
	auto lines = mf->lines();
	if (start_ln <= 0 || static_cast<size_t>(start_ln) > lines.size()) {
		return "";
	}
	int clamped_end = std::min(end_ln, static_cast<int>(lines.size()));
	std::string first = trim_sv_line(lines[static_cast<size_t>(start_ln) - 1]);
	if (clamped_end <= start_ln) {
		return first;
	}
	std::string last = trim_sv_line(lines[static_cast<size_t>(clamped_end) - 1]);
	if (clamped_end == start_ln + 1) {
		return std::format("{} | {}", first, last);
	}
	return std::format("{}  ...  {}", first, last);
}

} // namespace

std::vector<module_coverage_stats> verilog_coverage_report::parse_and_merge(
	const fs::path &project_root,
	std::span<const std::string> rtl_files,
	std::span<const fs::path> dat_files)
{
	std::error_code ec;
	fs::path canon_root = fs::weakly_canonical(project_root, ec);
	if (ec) {
		canon_root = project_root;
	}

	// Build lookup of allowed RTL files (relative generic path -> canonical full path)
	std::map<std::string, fs::path> allowed_rtl_by_rel;
	std::map<std::string, std::string> canon_to_rel;
	for (const auto &rf : rtl_files) {
		fs::path p(rf);
		fs::path canon = fs::weakly_canonical(p, ec);
		if (ec) {
			canon = p;
			ec.clear();
		}
		fs::path rel = fs::relative(canon, canon_root, ec);
		std::string rel_str = (!ec && !rel.empty()) ? rel.generic_string() : p.generic_string();
		ec.clear();
		allowed_rtl_by_rel[rel_str] = canon;
		canon_to_rel[canon.generic_string()] = rel_str;
	}

	auto resolve_rtl_rel = [&](std::string_view raw_file) -> std::string {
		if (raw_file.empty()) {
			return "";
		}
		fs::path p(raw_file);
		std::string gen = p.generic_string();
		if (allowed_rtl_by_rel.contains(gen)) {
			return gen;
		}
		fs::path full = p.is_absolute() ? p : (canon_root / p);
		fs::path canon = fs::weakly_canonical(full, ec);
		if (!ec) {
			auto it = canon_to_rel.find(canon.generic_string());
			if (it != canon_to_rel.end()) {
				return it->second;
			}
		}
		ec.clear();
		return "";
	};

	struct mod_accum {
		std::string rel_file;
		std::map<int, uint64_t> line_hits;
		// port_name -> {rise_hits, fall_hits}
		std::map<std::string, std::pair<uint64_t, uint64_t>> toggle_hits;
	};
	std::map<std::string, mod_accum> by_mod;

	for (const auto &dat_path : dat_files) {
		std::ifstream in(dat_path, std::ios::binary);
		if (!in.is_open()) {
			continue;
		}
		std::string line;
		while (std::getline(in, line)) {
			if (!line.starts_with("C '")) {
				continue;
			}
			size_t end_q = line.rfind('\'');
			if (end_q == std::string::npos || end_q <= 3) {
				continue;
			}
			uint64_t count = 0;
			try {
				std::string_view cnt_sv(line.data() + end_q + 1, line.size() - end_q - 1);
				while (!cnt_sv.empty() && (cnt_sv.front() == ' ' || cnt_sv.front() == '\t')) {
					cnt_sv.remove_prefix(1);
				}
				if (!cnt_sv.empty()) {
					count = std::stoull(std::string(cnt_sv));
				}
			} catch (...) {
				continue;
			}

			// Parse \x01<key>\x02<val> fields inside quotes
			std::string_view body(line.data() + 3, end_q - 3);
			std::string_view f_file, f_line, f_type, f_page, f_obj, f_spans;
			size_t pos = 0;
			while (pos < body.size()) {
				size_t kstart = body.find('\x01', pos);
				if (kstart == std::string_view::npos) {
					break;
				}
				size_t vsep = body.find('\x02', kstart + 1);
				if (vsep == std::string_view::npos) {
					break;
				}
				size_t next_k = body.find('\x01', vsep + 1);
				std::string_view key = body.substr(kstart + 1, vsep - kstart - 1);
				std::string_view val = (next_k == std::string_view::npos)
					? body.substr(vsep + 1)
					: body.substr(vsep + 1, next_k - vsep - 1);
				pos = (next_k == std::string_view::npos) ? body.size() : next_k;

				if (key == "f") f_file = val;
				else if (key == "l") f_line = val;
				else if (key == "t") f_type = val;
				else if (key == "page") f_page = val;
				else if (key == "o") f_obj = val;
				else if (key == "S") f_spans = val;
			}

			std::string rel_file = resolve_rtl_rel(f_file);
			if (rel_file.empty()) {
				continue; // Exclude tb/ and non-RTL files
			}

			std::string mod_name;
			if (size_t slash = f_page.rfind('/'); slash != std::string_view::npos && slash + 1 < f_page.size()) {
				mod_name = std::string(f_page.substr(slash + 1));
			} else {
				mod_name = fs::path(rel_file).stem().string();
			}

			auto &acc = by_mod[mod_name];
			if (acc.rel_file.empty()) {
				acc.rel_file = rel_file;
			}

			const bool is_line = (f_type == "line") || (f_type.empty() && f_page.starts_with("v_line/"));
			const bool is_toggle = (f_type == "toggle") || (f_type.empty() && f_page.starts_with("v_toggle/"));

			if (is_line) {
				std::vector<int> span_lines;
				if (!f_spans.empty()) {
					parse_line_spans(f_spans, span_lines);
				}
				if (span_lines.empty() && !f_line.empty()) {
					try {
						int ln = std::stoi(std::string(f_line));
						if (ln > 0) span_lines.push_back(ln);
					} catch (...) {}
				}
				for (int ln : span_lines) {
					acc.line_hits[ln] += count;
				}
			} else if (is_toggle && !f_obj.empty()) {
				bool is_rise = f_obj.ends_with(":0->1");
				bool is_fall = f_obj.ends_with(":1->0");
				std::string_view sig = (is_rise || is_fall)
					? f_obj.substr(0, f_obj.size() - 5)
					: f_obj;
				if (size_t br = sig.find('['); br != std::string_view::npos) {
					sig = sig.substr(0, br);
				}
				if (!sig.empty()) {
					auto &pair = acc.toggle_hits[std::string(sig)];
					if (is_rise) {
						pair.first += count;
					} else if (is_fall) {
						pair.second += count;
					} else {
						// Verilator <= 5.03x emits combined toggle counts without :0->1/:1->0
						pair.first += count;
						pair.second += count;
					}
				}
			}
		}
	}

	std::vector<std::string> rtl_vec(rtl_files.begin(), rtl_files.end());
	std::vector<module_coverage_stats> results;
	results.reserve(by_mod.size());

	for (const auto &[mname, acc] : by_mod) {
		module_coverage_stats st;
		st.module_name = mname;
		st.rel_file = acc.rel_file;
		st.total_lines = acc.line_hits.size();

		std::vector<int> missed_lines;
		for (const auto &[ln, hits] : acc.line_hits) {
			if (hits > 0) {
				++st.covered_lines;
			} else {
				missed_lines.push_back(ln);
			}
		}
		st.coverage_pct = (st.total_lines > 0)
			? (100.0 * static_cast<double>(st.covered_lines) / static_cast<double>(st.total_lines))
			: 0.0;

		// Group contiguous uncovered lines into compact ranges with RTL snippets
		fs::path full_path = allowed_rtl_by_rel.contains(acc.rel_file)
			? allowed_rtl_by_rel[acc.rel_file]
			: (canon_root / acc.rel_file);
		for (size_t i = 0; i < missed_lines.size(); ) {
			int r_start = missed_lines[i];
			int r_end = r_start;
			while (i + 1 < missed_lines.size() && missed_lines[i + 1] == r_end + 1) {
				r_end = missed_lines[++i];
			}
			++i;
			st.uncovered_ranges.push_back({
				r_start,
				r_end,
				build_range_snippet(full_path, r_start, r_end)
			});
		}

		// Filter toggle stats to declared module ports only (compact, high-signal)
		auto ports = verilog_module_scanner::extract_module_ports(mname, rtl_vec);
		for (const auto &port : ports) {
			auto tit = acc.toggle_hits.find(port.name);
			if (tit == acc.toggle_hits.end()) {
				continue;
			}
			bool never_rose = (tit->second.first == 0);
			bool never_fell = (tit->second.second == 0);
			if (never_rose || never_fell) {
				st.untoggled_ports.push_back({port.name, never_rose, never_fell});
			}
		}

		results.push_back(std::move(st));
	}

	// Sort lowest coverage first so agents see the highest-priority gaps at the top
	std::sort(results.begin(), results.end(), [](const module_coverage_stats &a, const module_coverage_stats &b) {
		if (std::abs(a.coverage_pct - b.coverage_pct) > 1e-6) {
			return a.coverage_pct < b.coverage_pct;
		}
		return a.module_name < b.module_name;
	});

	return results;
}

std::vector<formal_coverpoint> verilog_coverage_report::parse_formal_coverpoints(
	const fs::path &project_root,
	std::span<const std::string> formal_files,
	std::span<const fs::path> dat_files)
{
	if (formal_files.empty() || dat_files.empty()) {
		return {};
	}
	std::error_code ec;
	fs::path canon_root = fs::weakly_canonical(project_root, ec);
	if (ec) {
		canon_root = project_root;
		ec.clear();
	}

	std::map<std::string, fs::path> allowed_by_rel;
	std::map<std::string, std::string> canon_to_rel;
	for (const auto &ff : formal_files) {
		fs::path p(ff);
		fs::path canon = fs::weakly_canonical(p, ec);
		if (ec) {
			canon = p;
			ec.clear();
		}
		fs::path rel = fs::relative(canon, canon_root, ec);
		std::string rel_str = (!ec && !rel.empty()) ? rel.generic_string() : p.generic_string();
		ec.clear();
		allowed_by_rel[rel_str] = canon;
		canon_to_rel[canon.generic_string()] = rel_str;
	}

	auto resolve_rel = [&](std::string_view raw_file) -> std::string {
		if (raw_file.empty()) return "";
		fs::path p(raw_file);
		std::string gen = p.generic_string();
		if (allowed_by_rel.contains(gen)) return gen;
		fs::path full = p.is_absolute() ? p : (canon_root / p);
		fs::path canon = fs::weakly_canonical(full, ec);
		if (!ec) {
			auto it = canon_to_rel.find(canon.generic_string());
			if (it != canon_to_rel.end()) return it->second;
		}
		ec.clear();
		return "";
	};

	// Key: (module_name, rel_file, line) -> hits
	std::map<std::tuple<std::string, std::string, int>, uint64_t> cover_hits;

	for (const auto &dat_path : dat_files) {
		std::ifstream in(dat_path, std::ios::binary);
		if (!in.is_open()) continue;
		std::string line;
		while (std::getline(in, line)) {
			if (!line.starts_with("C '")) continue;
			size_t end_q = line.rfind('\'');
			if (end_q == std::string::npos || end_q <= 3) continue;
			uint64_t count = 0;
			try {
				std::string_view cnt_sv(line.data() + end_q + 1, line.size() - end_q - 1);
				while (!cnt_sv.empty() && (cnt_sv.front() == ' ' || cnt_sv.front() == '\t')) {
					cnt_sv.remove_prefix(1);
				}
				if (!cnt_sv.empty()) count = std::stoull(std::string(cnt_sv));
			} catch (...) {
				continue;
			}

			std::string_view body(line.data() + 3, end_q - 3);
			std::string_view f_file, f_line, f_type, f_page;
			size_t pos = 0;
			while (pos < body.size()) {
				size_t kstart = body.find('\x01', pos);
				if (kstart == std::string_view::npos) break;
				size_t vsep = body.find('\x02', kstart + 1);
				if (vsep == std::string_view::npos) break;
				size_t next_k = body.find('\x01', vsep + 1);
				std::string_view key = body.substr(kstart + 1, vsep - kstart - 1);
				std::string_view val = (next_k == std::string_view::npos)
					? body.substr(vsep + 1)
					: body.substr(vsep + 1, next_k - vsep - 1);
				pos = (next_k == std::string_view::npos) ? body.size() : next_k;

				if (key == "f") f_file = val;
				else if (key == "l") f_line = val;
				else if (key == "t") f_type = val;
				else if (key == "page") f_page = val;
			}

			const bool is_user = (f_type == "user") || (f_type.empty() && f_page.starts_with("v_user/"));
			if (!is_user) continue;

			std::string rel_file = resolve_rel(f_file);
			if (rel_file.empty()) continue;

			int ln = 0;
			try {
				if (!f_line.empty()) ln = std::stoi(std::string(f_line));
			} catch (...) {}
			if (ln <= 0) continue;

			std::string mod_name;
			if (size_t slash = f_page.rfind('/'); slash != std::string_view::npos && slash + 1 < f_page.size()) {
				mod_name = std::string(f_page.substr(slash + 1));
			} else {
				mod_name = fs::path(rel_file).stem().string();
			}
			cover_hits[{std::move(mod_name), std::move(rel_file), ln}] += count;
		}
	}

	std::vector<formal_coverpoint> results;
	results.reserve(cover_hits.size());
	for (const auto &[key, hits] : cover_hits) {
		const auto &[mname, rel_f, ln] = key;
		fs::path full = allowed_by_rel.contains(rel_f) ? allowed_by_rel[rel_f] : (canon_root / rel_f);
		results.push_back({mname, rel_f, ln, hits, build_range_snippet(full, ln, ln)});
	}
	return results;
}

std::vector<covergroup_stats> verilog_coverage_report::parse_covergroups(
	const fs::path &project_root,
	std::span<const fs::path> dat_files)
{
	if (dat_files.empty()) {
		return {};
	}
	std::error_code ec;
	fs::path canon_root = fs::weakly_canonical(project_root, ec);
	if (ec) {
		canon_root = project_root;
		ec.clear();
	}

	auto make_rel = [&](std::string_view raw_file) -> std::string {
		if (raw_file.empty()) {
			return "";
		}
		fs::path p(raw_file);
		fs::path full = p.is_absolute() ? p : (canon_root / p);
		fs::path canon = fs::weakly_canonical(full, ec);
		if (!ec) {
			fs::path rel = fs::relative(canon, canon_root, ec);
			if (!ec && !rel.empty() && !rel.generic_string().starts_with("..")) {
				return rel.generic_string();
			}
		}
		ec.clear();
		return p.generic_string();
	};

	struct bin_accum {
		std::string rel_file;
		int line{0};
		uint64_t hits{0};
		bool is_cross{false};
	};
	// Key: cg_name -> cp_name -> bin_name -> bin_accum
	std::map<std::string, std::map<std::string, std::map<std::string, bin_accum>>> groups;
	std::map<std::string, std::string> cg_files;

	for (const auto &dat_path : dat_files) {
		std::ifstream in(dat_path, std::ios::binary);
		if (!in.is_open()) continue;
		std::string line;
		while (std::getline(in, line)) {
			if (!line.starts_with("C '")) continue;
			size_t end_q = line.rfind('\'');
			if (end_q == std::string::npos || end_q <= 3) continue;
			uint64_t count = 0;
			try {
				std::string_view cnt_sv(line.data() + end_q + 1, line.size() - end_q - 1);
				while (!cnt_sv.empty() && (cnt_sv.front() == ' ' || cnt_sv.front() == '\t')) {
					cnt_sv.remove_prefix(1);
				}
				if (!cnt_sv.empty()) count = std::stoull(std::string(cnt_sv));
			} catch (...) {
				continue;
			}

			std::string_view body(line.data() + 3, end_q - 3);
			std::string_view f_file, f_line, f_type, f_page, f_bin, f_hier, f_cross;
			size_t pos = 0;
			while (pos < body.size()) {
				size_t kstart = body.find('\x01', pos);
				if (kstart == std::string_view::npos) break;
				size_t vsep = body.find('\x02', kstart + 1);
				if (vsep == std::string_view::npos) break;
				size_t next_k = body.find('\x01', vsep + 1);
				std::string_view key = body.substr(kstart + 1, vsep - kstart - 1);
				std::string_view val = (next_k == std::string_view::npos)
					? body.substr(vsep + 1)
					: body.substr(vsep + 1, next_k - vsep - 1);
				pos = (next_k == std::string_view::npos) ? body.size() : next_k;

				if (key == "f") f_file = val;
				else if (key == "l") f_line = val;
				else if (key == "t") f_type = val;
				else if (key == "page") f_page = val;
				else if (key == "B") f_bin = val;
				else if (key == "h") f_hier = val;
				else if (key == "C") f_cross = val;
			}

			const bool is_cg = (f_type == "covergroup") || f_page.starts_with("v_covergroup/");
			if (!is_cg) continue;

			// Covergroup name: substring after "v_covergroup/" in page, e.g. "t.cg"
			std::string cg_name;
			if (size_t slash = f_page.find('/'); slash != std::string_view::npos && slash + 1 < f_page.size()) {
				cg_name = std::string(f_page.substr(slash + 1));
			} else if (!f_page.empty()) {
				cg_name = std::string(f_page);
			} else {
				cg_name = "covergroup";
			}

			// Bin name from B=<bin> (or last dot-segment of h=...)
			std::string bin_name = std::string(f_bin);
			if (bin_name.empty() && !f_hier.empty()) {
				size_t dot = f_hier.rfind('.');
				bin_name = (dot != std::string_view::npos) ? std::string(f_hier.substr(dot + 1)) : std::string(f_hier);
			}
			if (bin_name.empty()) {
				bin_name = "bin";
			}

			// Coverpoint/cross name: strip `<cg_name>.` prefix and `.<bin_name>` suffix from h=...
			std::string cp_name;
			if (!f_hier.empty()) {
				std::string_view hv = f_hier;
				if (hv.starts_with(cg_name) && hv.size() > cg_name.size() && hv[cg_name.size()] == '.') {
					hv.remove_prefix(cg_name.size() + 1);
				}
				if (hv.ends_with(bin_name) && hv.size() > bin_name.size() &&
				    hv[hv.size() - bin_name.size() - 1] == '.') {
					hv.remove_suffix(bin_name.size() + 1);
				}
				cp_name = std::string(hv);
			}
			if (cp_name.empty()) {
				cp_name = "coverpoint";
			}

			int ln = 0;
			try {
				if (!f_line.empty()) ln = std::stoi(std::string(f_line));
			} catch (...) {}

			std::string rel_f = make_rel(f_file);
			if (!rel_f.empty() && !cg_files.contains(cg_name)) {
				cg_files[cg_name] = rel_f;
			}

			auto &acc = groups[cg_name][cp_name][bin_name];
			if (acc.rel_file.empty() && !rel_f.empty()) acc.rel_file = rel_f;
			if (acc.line == 0 && ln > 0) acc.line = ln;
			acc.hits += count;
			if (f_cross == "1") acc.is_cross = true;
		}
	}

	std::vector<covergroup_stats> results;
	results.reserve(groups.size());
	for (const auto &[cg_name, cp_map] : groups) {
		covergroup_stats cgs;
		cgs.covergroup_name = cg_name;
		if (auto it = cg_files.find(cg_name); it != cg_files.end()) {
			cgs.rel_file = it->second;
		}
		for (const auto &[cp_name, bin_map] : cp_map) {
			coverpoint_stats cps;
			cps.coverpoint_name = cp_name;
			for (const auto &[bin_name, acc] : bin_map) {
				covergroup_bin_stats bs;
				bs.bin_name = bin_name;
				bs.rel_file = acc.rel_file;
				bs.line = acc.line;
				bs.hits = acc.hits;
				bs.is_cross = acc.is_cross;
				if (acc.is_cross) cps.is_cross = true;
				++cps.total_bins;
				if (acc.hits > 0) ++cps.hit_bins;
				cps.bins.push_back(std::move(bs));
			}
			cgs.hit_bins += cps.hit_bins;
			cgs.total_bins += cps.total_bins;
			cgs.coverpoints.push_back(std::move(cps));
		}
		cgs.coverage_pct = (cgs.total_bins > 0)
			? (100.0 * static_cast<double>(cgs.hit_bins) / static_cast<double>(cgs.total_bins))
			: 0.0;
		results.push_back(std::move(cgs));
	}
	return results;
}

void verilog_coverage_report::apply_and_save_deltas(
	const fs::path &state_json_path,
	std::vector<module_coverage_stats> &stats)
{
	std::map<std::string, double> prev_map;
	{
		std::ifstream in(state_json_path, std::ios::binary);
		if (in.is_open()) {
			try {
				nlohmann::json j = nlohmann::json::parse(in);
				if (j.is_object()) {
					for (const auto &[k, v] : j.items()) {
						if (v.is_number()) {
							prev_map[k] = v.get<double>();
						}
					}
				}
			} catch (...) {
				// Ignore corrupt state file
			}
		}
	}

	// Preserve previously recorded percentages for modules not included in this run
	nlohmann::json next_j = prev_map;
	for (auto &st : stats) {
		auto it = prev_map.find(st.module_name);
		if (it != prev_map.end()) {
			st.has_prev_pct = true;
			st.prev_pct = it->second;
		}
		if (st.total_lines > 0) {
			next_j[st.module_name] = st.coverage_pct;
		}
	}

	std::error_code ec;
	if (state_json_path.has_parent_path()) {
		fs::create_directories(state_json_path.parent_path(), ec);
	}
	std::ofstream out(state_json_path, std::ios::binary | std::ios::trunc);
	if (out.is_open()) {
		out << next_j.dump(2) << "\n";
	}
}

std::string verilog_coverage_report::format_summary_markdown(
	std::span<const module_coverage_stats> stats,
	size_t merged_tb_count,
	bool include_vfs_pointer,
	std::span<const formal_coverpoint> formal_covers,
	std::span<const covergroup_stats> covergroups)
{
	std::ostringstream out;
	out << std::format("\n### RTL Test Coverage Summary (merged {} testbench{})\n\n",
	                   merged_tb_count, merged_tb_count == 1 ? "" : "es");
	if (stats.empty() && formal_covers.empty() && covergroups.empty()) {
		out << "_No RTL coverage points recorded._\n";
		return out.str();
	}

	if (!stats.empty()) {
		out << "| Module | File | Line Coverage | Uncovered | Untoggled Ports |\n";
		out << "|--------|------|--------------:|----------:|-----------------|\n";
	}

	size_t tot_cov = 0;
	size_t tot_all = 0;
	for (const auto &st : stats) {
		tot_cov += st.covered_lines;
		tot_all += st.total_lines;
		size_t uncov = st.total_lines - st.covered_lines;

		std::string cov_str = (st.total_lines > 0)
			? std::format("{:.1f}% ({}/{})", st.coverage_pct, st.covered_lines, st.total_lines)
			: std::string("N/A (0/0)");
		if (st.total_lines > 0 && st.has_prev_pct && std::abs(st.coverage_pct - st.prev_pct) >= 0.05) {
			double delta = st.coverage_pct - st.prev_pct;
			cov_str += std::format(" ({:+.1f}%)", delta);
		}

		std::string ports_str = "-";
		if (!st.untoggled_ports.empty()) {
			ports_str.clear();
			size_t show = std::min<size_t>(st.untoggled_ports.size(), 3);
			for (size_t i = 0; i < show; ++i) {
				if (i > 0) ports_str += ", ";
				const auto &p = st.untoggled_ports[i];
				std::string state = (p.never_rose && p.never_fell) ? "never toggled"
					: (p.never_rose ? "never 1" : "never 0");
				ports_str += std::format("`{}` ({})", p.port_name, state);
			}
			if (st.untoggled_ports.size() > show) {
				ports_str += std::format(" (+{} more)", st.untoggled_ports.size() - show);
			}
		}

		out << std::format("| `{}` | `{}` | {} | {} | {} |\n",
		                   st.module_name, st.rel_file, cov_str, uncov, ports_str);
	}

	if (stats.size() > 1 && tot_all > 0) {
		double tot_pct = 100.0 * static_cast<double>(tot_cov) / static_cast<double>(tot_all);
		out << std::format("| **Total** | | **{:.1f}% ({}/{})** | **{}** | |\n",
		                   tot_pct, tot_cov, tot_all, tot_all - tot_cov);
	}

	if (!formal_covers.empty()) {
		size_t hit_cnt = 0;
		std::vector<const formal_coverpoint *> unhit_list;
		for (const auto &fc : formal_covers) {
			if (fc.hits > 0) {
				++hit_cnt;
			} else {
				unhit_list.push_back(&fc);
			}
		}
		size_t missed_cnt = formal_covers.size() - hit_cnt;
		out << std::format("\n- **Formal Coverpoints (`formal/`)**: {}/{} hit ({} unhit)\n",
		                   hit_cnt, formal_covers.size(), missed_cnt);
		if (!unhit_list.empty()) {
			const size_t show_n = std::min<size_t>(unhit_list.size(), 5);
			for (size_t i = 0; i < show_n; ++i) {
				const auto *u = unhit_list[i];
				if (!u->snippet.empty()) {
					out << std::format("  - Unhit: `{}:{}` — `{}`\n", u->rel_file, u->line, u->snippet);
				} else {
					out << std::format("  - Unhit: `{}:{}` (`{}`)\n", u->rel_file, u->line, u->module_name);
				}
			}
			if (unhit_list.size() > show_n) {
				out << std::format("  - *(+{} more unhit — see `system://verilog/coverage.md`)*\n",
				                   unhit_list.size() - show_n);
			}
		}
	}

	if (!covergroups.empty()) {
		out << "\n### Functional Coverage (Covergroups)\n\n";
		out << "| Covergroup | Coverpoint / Cross | Coverage | Unhit Bins |\n";
		out << "|------------|--------------------|---------:|------------|\n";
		size_t cg_hit = 0;
		size_t cg_tot = 0;
		size_t row_cnt = 0;
		for (const auto &cg : covergroups) {
			cg_hit += cg.hit_bins;
			cg_tot += cg.total_bins;
			for (const auto &cp : cg.coverpoints) {
				++row_cnt;
				const double pct = (cp.total_bins > 0)
					? (100.0 * static_cast<double>(cp.hit_bins) / static_cast<double>(cp.total_bins))
					: 0.0;
				std::string cp_label = cp.is_cross
					? std::format("`{}` (cross)", cp.coverpoint_name)
					: std::format("`{}`", cp.coverpoint_name);
				std::vector<std::string> missed;
				for (const auto &b : cp.bins) {
					if (b.hits == 0) missed.push_back(b.bin_name);
				}
				std::string missed_str;
				if (missed.empty()) {
					missed_str = "none";
				} else {
					const size_t show = std::min<size_t>(missed.size(), 5);
					for (size_t i = 0; i < show; ++i) {
						if (i > 0) missed_str += ", ";
						missed_str += std::format("`{}`", missed[i]);
					}
					if (missed.size() > show) {
						missed_str += std::format(" (+{} more)", missed.size() - show);
					}
				}
				out << std::format("| `{}` | {} | {:.1f}% ({}/{}) | {} |\n",
				                   cg.covergroup_name, cp_label, pct, cp.hit_bins, cp.total_bins, missed_str);
			}
		}
		if (row_cnt > 1 && cg_tot > 0) {
			const double tot_pct = 100.0 * static_cast<double>(cg_hit) / static_cast<double>(cg_tot);
			out << std::format("| **Total** | | **{:.1f}% ({}/{})** | |\n", tot_pct, cg_hit, cg_tot);
		}
	}

	if (include_vfs_pointer) {
		if (stats.size() == 1 && !stats.front().rel_file.empty()) {
			std::string stem = stats.front().rel_file;
			if (size_t dot = stem.rfind('.'); dot != std::string::npos) {
				stem = stem.substr(0, dot);
			}
			out << std::format("\n> [!TIP] Inspect uncovered line ranges & RTL snippets with "
			                   "`fs_read_lines(path=\"system://verilog/design/{}.coverage.md\")`.\n",
			                   stem);
		} else {
			out << "\n> [!TIP] Inspect uncovered line ranges & RTL snippets with "
			       "`fs_read_lines(path=\"system://verilog/coverage.md\")` "
			       "(or browse per-module reports via `fs_list_dir(path=\"system://verilog/design/\")`).\n";
		}
	}
	return out.str();
}

std::string verilog_coverage_report::format_detailed_markdown(
	std::span<const module_coverage_stats> stats,
	size_t merged_tb_count,
	std::span<const formal_coverpoint> formal_covers,
	std::span<const covergroup_stats> covergroups)
{
	std::ostringstream out;
	out << std::format("# Verilog RTL Test Coverage Report (merged {} testbench{})\n\n",
	                   merged_tb_count, merged_tb_count == 1 ? "" : "es");
	if (stats.empty() && formal_covers.empty() && covergroups.empty()) {
		out << "_No RTL coverage data recorded._\n";
		return out.str();
	}

	for (const auto &st : stats) {
		size_t uncov = st.total_lines - st.covered_lines;
		if (st.total_lines == 0) {
			out << std::format("## Module `{}` (`{}`) — N/A (0/0 lines)\n\n",
			                   st.module_name, st.rel_file);
			out << "- Warning: 0 instrumented line coverage points recorded for this module.\n";
		} else {
			out << std::format("## Module `{}` (`{}`) — {:.1f}% ({}/{} lines, {} uncovered)\n\n",
			                   st.module_name, st.rel_file, st.coverage_pct, st.covered_lines, st.total_lines, uncov);

			if (st.uncovered_ranges.empty()) {
				out << "- All instrumented lines covered.\n";
			} else {
				out << "### Uncovered Line Ranges\n";
				for (const auto &r : st.uncovered_ranges) {
					std::string loc = (r.start_line == r.end_line)
						? std::format("L{}", r.start_line)
						: std::format("L{}-L{}", r.start_line, r.end_line);
					if (!r.snippet.empty()) {
						out << std::format("- `{}`: `{}`\n", loc, r.snippet);
					} else {
						out << std::format("- `{}`\n", loc);
					}
				}
			}
		}

		if (!st.untoggled_ports.empty()) {
			out << "\n### Untoggled Ports\n";
			for (const auto &p : st.untoggled_ports) {
				std::string state = (p.never_rose && p.never_fell) ? "never toggled"
					: (p.never_rose ? "stuck 0 (never rose 0->1)" : "stuck 1 (never fell 1->0)");
				out << std::format("- `{}`: {}\n", p.port_name, state);
			}
		}
		out << "\n";
	}

	if (!formal_covers.empty()) {
		size_t hit_cnt = 0;
		for (const auto &fc : formal_covers) {
			if (fc.hits > 0) ++hit_cnt;
		}
		out << std::format("## Formal Coverpoints ({}/{} hit)\n\n", hit_cnt, formal_covers.size());
		for (const auto &fc : formal_covers) {
			std::string status = (fc.hits > 0) ? std::format("HIT ({}x)", fc.hits) : "MISSED (0x)";
			if (!fc.snippet.empty()) {
				out << std::format("- `{}:{}` (`{}`) — {}: `{}`\n", fc.rel_file, fc.line, fc.module_name, status, fc.snippet);
			} else {
				out << std::format("- `{}:{}` (`{}`) — {}\n", fc.rel_file, fc.line, fc.module_name, status);
			}
		}
		out << "\n";
	}

	if (!covergroups.empty()) {
		size_t cg_hit = 0;
		size_t cg_tot = 0;
		for (const auto &cg : covergroups) {
			cg_hit += cg.hit_bins;
			cg_tot += cg.total_bins;
		}
		const double tot_pct = (cg_tot > 0)
			? (100.0 * static_cast<double>(cg_hit) / static_cast<double>(cg_tot))
			: 0.0;
		out << std::format("## Functional Coverage — Covergroups ({:.1f}%, {}/{} bins hit)\n\n",
		                   tot_pct, cg_hit, cg_tot);
		for (const auto &cg : covergroups) {
			out << std::format("### Covergroup `{}`", cg.covergroup_name);
			if (!cg.rel_file.empty()) {
				out << std::format(" (`{}`)", cg.rel_file);
			}
			out << std::format(" — {:.1f}% ({}/{} bins)\n\n", cg.coverage_pct, cg.hit_bins, cg.total_bins);
			for (const auto &cp : cg.coverpoints) {
				const double cp_pct = (cp.total_bins > 0)
					? (100.0 * static_cast<double>(cp.hit_bins) / static_cast<double>(cp.total_bins))
					: 0.0;
				out << std::format("#### {} `{}` — {:.1f}% ({}/{})\n",
				                   cp.is_cross ? "Cross" : "Coverpoint", cp.coverpoint_name,
				                   cp_pct, cp.hit_bins, cp.total_bins);
				for (const auto &b : cp.bins) {
					std::string status = (b.hits > 0) ? std::format("HIT ({}x)", b.hits) : "MISSED (0x)";
					if (!b.rel_file.empty() && b.line > 0) {
						out << std::format("- `{}` (`{}:{}`) — {}\n", b.bin_name, b.rel_file, b.line, status);
					} else {
						out << std::format("- `{}` — {}\n", b.bin_name, status);
					}
				}
				out << "\n";
			}
		}
	}
	return out.str();
}

bool verilog_coverage_report::write_report_file(const fs::path &report_path, std::string_view markdown)
{
	std::error_code ec;
	if (report_path.has_parent_path()) {
		fs::create_directories(report_path.parent_path(), ec);
	}
	std::ofstream out(report_path, std::ios::binary | std::ios::trunc);
	if (!out.is_open()) {
		return false;
	}
	out.write(markdown.data(), static_cast<std::streamsize>(markdown.size()));
	return out.good();
}

namespace
{

std::string to_lower_ascii(std::string_view sv)
{
	std::string out(sv);
	for (char &c : out) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return out;
}

bool is_clock_signal_name(std::string_view name)
{
	std::string low = to_lower_ascii(name);
	return low == "clk" || low == "clock" || low == "i_clk" || low == "clk_i" ||
	       low == "sys_clk" || low == "clk_in" || low == "aclk" || low == "pclk" ||
	       low.starts_with("clk_") || low.ends_with("_clk");
}

bool is_reset_signal_name(std::string_view name)
{
	std::string low = to_lower_ascii(name);
	return low == "rst" || low == "rst_n" || low == "reset" || low == "reset_n" ||
	       low == "i_rst" || low == "rst_i" || low == "i_rst_n" || low == "rst_ni" ||
	       low == "areset" || low == "areset_n" || low == "sreset" || low == "sreset_n" ||
	       low == "rstn" || low == "resetn";
}

// Escape pipe characters and collapse consecutive whitespace for compact Markdown table cells.
std::string format_rtl_table_cell(std::string_view raw)
{
	std::string trimmed = trim_sv_line(raw);
	std::string out;
	out.reserve(trimmed.size());
	bool prev_ws = false;
	for (char c : trimmed) {
		if (c == ' ' || c == '\t') {
			if (!prev_ws) {
				out.push_back(' ');
				prev_ws = true;
			}
		} else if (c == '|') {
			out += "\\|";
			prev_ws = false;
		} else if (c == '`') {
			out.push_back('\'');
			prev_ws = false;
		} else {
			out.push_back(c);
			prev_ws = false;
		}
	}
	constexpr size_t kMaxCellLen = 72;
	if (out.size() > kMaxCellLen) {
		out.resize(kMaxCellLen - 3);
		out += "...";
	}
	return out;
}

// Extract synthesized net fanouts (module_name -> (signal_name -> max_bit_fanout)) from a Yosys JSON netlist.
void load_fanouts_from_yosys_json(const fs::path &json_path,
                                  std::map<std::string, std::map<std::string, size_t>> &out_fanouts)
{
	std::ifstream in(json_path, std::ios::binary);
	if (!in.is_open()) {
		return;
	}
	nlohmann::json j;
	try {
		in >> j;
	} catch (...) {
		return;
	}
	if (!j.is_object() || !j.contains("modules") || !j["modules"].is_object()) {
		return;
	}
	for (const auto &[mod_name, mod_obj] : j["modules"].items()) {
		if (!mod_obj.is_object()) {
			continue;
		}
		// Count how many cell input pins connect to each integer net bit ID
		std::map<int, size_t> bit_sinks;
		if (mod_obj.contains("cells") && mod_obj["cells"].is_object()) {
			for (const auto &[_, cell_obj] : mod_obj["cells"].items()) {
				if (!cell_obj.is_object() || !cell_obj.contains("connections") || !cell_obj["connections"].is_object()) {
					continue;
				}
				const auto *dirs = (cell_obj.contains("port_directions") && cell_obj["port_directions"].is_object())
				                       ? &cell_obj["port_directions"]
				                       : nullptr;
				for (const auto &[pname, bits_arr] : cell_obj["connections"].items()) {
					if (!bits_arr.is_array()) {
						continue;
					}
					if (dirs != nullptr && dirs->contains(pname) && (*dirs)[pname].is_string()) {
						std::string dir = (*dirs)[pname].get<std::string>();
						if (dir != "input" && dir != "inout") {
							continue;
						}
					}
					for (const auto &b : bits_arr) {
						if (b.is_number_integer()) {
							bit_sinks[b.get<int>()] += 1;
						}
					}
				}
			}
		}
		if (!mod_obj.contains("netnames") || !mod_obj["netnames"].is_object()) {
			continue;
		}
		auto &mod_map = out_fanouts[mod_name];
		for (const auto &[net_name, net_obj] : mod_obj["netnames"].items()) {
			if (!net_obj.is_object() || !net_obj.contains("bits") || !net_obj["bits"].is_array()) {
				continue;
			}
			// Skip internal Yosys synthetic nets
			if (net_name.starts_with('$') || net_name.starts_with('_')) {
				continue;
			}
			size_t max_fo = 0;
			for (const auto &b : net_obj["bits"]) {
				if (b.is_number_integer()) {
					if (auto it = bit_sinks.find(b.get<int>()); it != bit_sinks.end()) {
						max_fo = std::max(max_fo, it->second);
					}
				}
			}
			if (max_fo > 0) {
				auto &cur = mod_map[net_name];
				cur = std::max(cur, max_fo);
			}
		}
	}
}

std::string classify_hot_bits(const std::map<std::vector<int>, uint64_t> &bit_toggles, size_t width, size_t active_bits)
{
	if (width <= 1) {
		return (active_bits > 0) ? "1-bit" : "static";
	}
	if (active_bits == 0) {
		return std::format("0/{} static", width);
	}
	if (width < 4) {
		return std::format("{}/{} active", active_bits, width);
	}
	// Compare average toggles in lower half vs. upper half of bit indices
	std::vector<uint64_t> ordered;
	ordered.reserve(bit_toggles.size());
	for (const auto &[_, cnt] : bit_toggles) {
		ordered.push_back(cnt);
	}
	size_t half = ordered.size() / 2;
	double low_sum = 0.0;
	double high_sum = 0.0;
	for (size_t i = 0; i < half; ++i) {
		low_sum += static_cast<double>(ordered[i]);
	}
	for (size_t i = half; i < ordered.size(); ++i) {
		high_sum += static_cast<double>(ordered[i]);
	}
	double low_avg = (half > 0) ? (low_sum / static_cast<double>(half)) : 0.0;
	double high_avg = (ordered.size() > half) ? (high_sum / static_cast<double>(ordered.size() - half)) : 0.0;
	if (low_avg > 3.0 * std::max(high_avg, 1e-9)) {
		return std::format("{}/{} LSB-heavy", active_bits, width);
	}
	if (high_avg > 3.0 * std::max(low_avg, 1e-9)) {
		return std::format("{}/{} MSB-heavy", active_bits, width);
	}
	if (active_bits == width) {
		return std::format("{}/{} uniform", active_bits, width);
	}
	return std::format("{}/{} active", active_bits, width);
}

} // namespace

std::vector<module_toggle_stats> verilog_coverage_report::parse_and_merge_toggles(
	const fs::path &project_root,
	std::span<const std::string> rtl_files,
	std::span<const fs::path> dat_files,
	const fs::path &synth_cache_dir)
{
	std::error_code ec;
	fs::path canon_root = fs::weakly_canonical(project_root, ec);
	if (ec) {
		canon_root = project_root;
	}

	std::map<std::string, std::string> rtl_by_rel;
	std::map<std::string, std::string> rtl_by_canon;
	std::map<std::string, std::string> rtl_by_base;
	for (const auto &rf : rtl_files) {
		fs::path p(rf);
		fs::path canon_p = fs::weakly_canonical(p.is_absolute() ? p : (canon_root / p), ec);
		ec.clear();
		fs::path rel_p = fs::relative(canon_p, canon_root, ec);
		ec.clear();
		std::string rel_str = rel_p.empty() ? p.generic_string() : rel_p.generic_string();
		rtl_by_rel[rel_str] = canon_p.string();
		rtl_by_canon[canon_p.string()] = rel_str;
		rtl_by_base[p.filename().string()] = rel_str;
	}

	auto resolve_rtl_rel = [&](std::string_view dat_file) -> std::string {
		if (dat_file.empty()) return "";
		fs::path p(dat_file);
		std::string gen = p.generic_string();
		if (rtl_by_rel.contains(gen)) return gen;
		fs::path canon_p = fs::weakly_canonical(p.is_absolute() ? p : (canon_root / p), ec);
		ec.clear();
		if (auto it = rtl_by_canon.find(canon_p.string()); it != rtl_by_canon.end()) {
			return it->second;
		}
		fs::path rel_p = fs::relative(canon_p, canon_root, ec);
		ec.clear();
		std::string rel_str = rel_p.generic_string();
		if (rtl_by_rel.contains(rel_str)) return rel_str;
		if (auto it = rtl_by_base.find(p.filename().string()); it != rtl_by_base.end()) {
			if (gen.find("tb/") == std::string::npos && gen.find("formal/") == std::string::npos) {
				return it->second;
			}
		}
		return "";
	};

	// Lazily load cached Yosys synth.json fanouts if available (zero Yosys invocations during sim)
	std::map<std::string, std::map<std::string, size_t>> synth_fanouts;
	if (!synth_cache_dir.empty() && fs::is_directory(synth_cache_dir, ec)) {
		ec.clear();
		fs::path pnr_json = synth_cache_dir / "pnr_synth.json";
		if (fs::is_regular_file(pnr_json, ec)) {
			load_fanouts_from_yosys_json(pnr_json, synth_fanouts);
		}
		ec.clear();
		for (const auto &entry : fs::directory_iterator(synth_cache_dir, ec)) {
			if (!entry.is_regular_file()) continue;
			std::string fname = entry.path().filename().string();
			if (fname.starts_with("compile_") && fname.ends_with("_synth.json")) {
				load_fanouts_from_yosys_json(entry.path(), synth_fanouts);
			}
		}
	}

	struct sig_accum {
		int decl_line{0};
		// Full multi-dimensional bit key (e.g. {} for 1-bit, {3} for 1D, {7,3} for 2D packed array) -> total toggles
		std::map<std::vector<int>, uint64_t> bit_toggles;
	};
	struct mod_accum {
		std::string rel_file;
		std::map<std::string, sig_accum> signals;
		uint64_t max_clk_toggles{0};
	};
	std::map<std::string, mod_accum> by_mod;
	uint64_t global_max_clk_toggles = 0;

	for (const auto &dat_path : dat_files) {
		std::ifstream in(dat_path, std::ios::binary);
		if (!in.is_open()) {
			continue;
		}
		std::string line;
		while (std::getline(in, line)) {
			if (line.size() < 5 || line[0] != 'C' || line[1] != ' ') {
				continue;
			}
			size_t q1 = line.find('\'');
			if (q1 == std::string::npos) continue;
			size_t q2 = line.find('\'', q1 + 1);
			if (q2 == std::string::npos) continue;

			std::string_view key_sv(line.data() + q1 + 1, q2 - q1 - 1);
			std::string_view rest(line.data() + q2 + 1, line.size() - q2 - 1);
			while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
				rest.remove_prefix(1);
			}
			uint64_t count = 0;
			try {
				count = std::stoull(std::string(rest));
			} catch (...) {
				continue;
			}

			std::string_view f_file, f_line, f_type, f_page, f_obj;
			size_t pos = 0;
			while (pos < key_sv.size()) {
				size_t soh = key_sv.find('\x01', pos);
				if (soh == std::string_view::npos) break;
				size_t stx = key_sv.find('\x02', soh + 1);
				if (stx == std::string_view::npos) break;
				size_t next_soh = key_sv.find('\x01', stx + 1);
				std::string_view k = key_sv.substr(soh + 1, stx - soh - 1);
				std::string_view v = (next_soh == std::string_view::npos)
				                         ? key_sv.substr(stx + 1)
				                         : key_sv.substr(stx + 1, next_soh - stx - 1);
				if (k == "f") f_file = v;
				else if (k == "l") f_line = v;
				else if (k == "t") f_type = v;
				else if (k == "page") f_page = v;
				else if (k == "o") f_obj = v;
				pos = (next_soh == std::string_view::npos) ? key_sv.size() : next_soh;
			}

			const bool is_toggle = (f_type == "toggle") || (f_type.empty() && f_page.starts_with("v_toggle/"));
			if (!is_toggle || f_obj.empty()) {
				continue;
			}

			std::string rel_file = resolve_rtl_rel(f_file);
			if (rel_file.empty()) {
				continue;
			}

			std::string mod_name;
			if (size_t sl = f_page.find('/'); sl != std::string_view::npos && sl + 1 < f_page.size()) {
				mod_name = std::string(f_page.substr(sl + 1));
			}
			if (mod_name.empty()) {
				mod_name = fs::path(rel_file).stem().string();
			}

			// Strip :0->1 / :1->0 direction suffix and extract ALL [dim] indices (supports 1D, 2D packed arrays, etc.)
			bool has_dir = f_obj.ends_with(":0->1") || f_obj.ends_with(":1->0");
			std::string_view sig_part = has_dir ? f_obj.substr(0, f_obj.size() - 5) : f_obj;
			std::vector<int> bit_key;
			if (size_t first_br = sig_part.find('['); first_br != std::string_view::npos) {
				size_t scan = first_br;
				while (scan < sig_part.size()) {
					size_t lb = sig_part.find('[', scan);
					if (lb == std::string_view::npos) break;
					size_t rb = sig_part.find(']', lb + 1);
					if (rb == std::string_view::npos) break;
					int idx_val = 0;
					if (rb > lb + 1) {
						try {
							idx_val = std::stoi(std::string(sig_part.substr(lb + 1, rb - lb - 1)));
						} catch (...) {
							idx_val = 0;
						}
					}
					bit_key.push_back(idx_val);
					scan = rb + 1;
				}
				sig_part = sig_part.substr(0, first_br);
			}
			if (sig_part.empty()) {
				continue;
			}

			auto &macc = by_mod[mod_name];
			if (macc.rel_file.empty()) {
				macc.rel_file = rel_file;
			}
			auto &sacc = macc.signals[std::string(sig_part)];
			if (sacc.decl_line == 0 && !f_line.empty()) {
				try {
					sacc.decl_line = std::stoi(std::string(f_line));
				} catch (...) {}
			}
			sacc.bit_toggles[bit_key] += count;

			if (is_clock_signal_name(sig_part)) {
				macc.max_clk_toggles = std::max(macc.max_clk_toggles, sacc.bit_toggles[bit_key]);
				global_max_clk_toggles = std::max(global_max_clk_toggles, macc.max_clk_toggles);
			}
		}
	}

	std::vector<module_toggle_stats> results;
	double grand_weighted_tog_per_cyc = 0.0;

	for (const auto &[mname, macc] : by_mod) {
		module_toggle_stats mst;
		mst.module_name = mname;
		mst.rel_file = macc.rel_file;
		uint64_t eff_clk_tog = (macc.max_clk_toggles >= 2) ? macc.max_clk_toggles : global_max_clk_toggles;
		mst.cycles = (eff_clk_tog >= 2) ? (static_cast<double>(eff_clk_tog) / 2.0) : 1.0;

		const auto *mod_fo_map = synth_fanouts.contains(mname) ? &synth_fanouts.at(mname) : nullptr;
		fs::path full_path = canon_root / macc.rel_file;

		uint64_t mod_total_toggles = 0;
		for (const auto &[sname, sacc] : macc.signals) {
			if (is_clock_signal_name(sname) || is_reset_signal_name(sname)) {
				continue;
			}
			signal_toggle_stats sst;
			sst.signal_name = sname;
			sst.decl_line = sacc.decl_line;
			sst.width = std::max<size_t>(1, sacc.bit_toggles.size());
			for (const auto &[_, cnt] : sacc.bit_toggles) {
				sst.total_toggles += cnt;
				if (cnt > 0) {
					++sst.active_bits;
				}
			}
			sst.toggles_per_cycle = static_cast<double>(sst.total_toggles) / mst.cycles;
			sst.avg_alpha = sst.toggles_per_cycle / static_cast<double>(sst.width);
			if (mod_fo_map != nullptr) {
				if (auto fit = mod_fo_map->find(sname); fit != mod_fo_map->end() && fit->second > 0) {
					sst.fanout = fit->second;
					sst.fanout_from_synth = true;
					mst.has_synth_fanout = true;
				}
			}
			sst.weighted_tog_per_cyc = sst.toggles_per_cycle * static_cast<double>(sst.fanout);
			sst.hot_bits_profile = classify_hot_bits(sacc.bit_toggles, sst.width, sst.active_bits);
			if (sst.decl_line > 0) {
				sst.rtl_snippet = format_rtl_table_cell(build_range_snippet(full_path, sst.decl_line, sst.decl_line));
			}

			mod_total_toggles += sst.total_toggles;
			mst.total_bits += sst.width;
			mst.total_tog_per_cyc += sst.toggles_per_cycle;
			mst.weighted_tog_per_cyc += sst.weighted_tog_per_cyc;
			mst.signals.push_back(std::move(sst));
		}

		if (mst.signals.empty()) {
			continue;
		}
		if (mst.total_bits > 0) {
			mst.avg_alpha = (static_cast<double>(mod_total_toggles) / mst.cycles) / static_cast<double>(mst.total_bits);
		}
		std::sort(mst.signals.begin(), mst.signals.end(), [](const signal_toggle_stats &a, const signal_toggle_stats &b) {
			if (std::abs(a.weighted_tog_per_cyc - b.weighted_tog_per_cyc) > 1e-9) {
				return a.weighted_tog_per_cyc > b.weighted_tog_per_cyc;
			}
			return a.signal_name < b.signal_name;
		});
		grand_weighted_tog_per_cyc += mst.weighted_tog_per_cyc;
		results.push_back(std::move(mst));
	}

	for (auto &mst : results) {
		mst.power_share_pct = (grand_weighted_tog_per_cyc > 1e-9)
		                          ? (100.0 * mst.weighted_tog_per_cyc / grand_weighted_tog_per_cyc)
		                          : 0.0;
	}
	std::sort(results.begin(), results.end(), [](const module_toggle_stats &a, const module_toggle_stats &b) {
		if (std::abs(a.weighted_tog_per_cyc - b.weighted_tog_per_cyc) > 1e-9) {
			return a.weighted_tog_per_cyc > b.weighted_tog_per_cyc;
		}
		return a.module_name < b.module_name;
	});
	return results;
}

std::string verilog_coverage_report::format_toggle_summary_markdown(
	std::span<const module_toggle_stats> stats,
	size_t merged_tb_count,
	bool include_vfs_pointer)
{
	if (stats.empty()) {
		return "";
	}
	bool any_synth_fo = false;
	for (const auto &st : stats) {
		if (st.has_synth_fanout) {
			any_synth_fo = true;
			break;
		}
	}

	std::ostringstream out;
	out << std::format("## Switching Activity / Toggle Proxy ({} testbench{}, zero-delay{})\n\n",
	                   merged_tb_count, merged_tb_count == 1 ? "" : "es",
	                   any_synth_fo ? ", fanout-weighted via cached synth.json" : ", unweighted — run verilog_compile first for fanout weights");
	out << "| Module | Share | Weighted Tog/cyc | Avg Activity (α) | Cycles | Top Hot Signal |\n";
	out << "|--------|------:|-----------------:|-----------------:|-------:|----------------|\n";

	constexpr size_t kMaxInlineRows = 8;
	size_t shown = 0;
	for (const auto &st : stats) {
		if (shown >= kMaxInlineRows && st.power_share_pct < 5.0) {
			break;
		}
		std::string top_sig = "-";
		if (!st.signals.empty() && st.signals.front().total_toggles > 0) {
			const auto &hs = st.signals.front();
			top_sig = hs.fanout_from_synth
			              ? std::format("`{}` [{}b] (α={:.2f}, fo={})", hs.signal_name, hs.width, hs.avg_alpha, hs.fanout)
			              : std::format("`{}` [{}b] (α={:.2f})", hs.signal_name, hs.width, hs.avg_alpha);
		}
		out << std::format("| `{}` | {:.1f}% | {:.2f} | {:.2f} | {:.0f} | {} |\n",
		                   st.module_name, st.power_share_pct, st.weighted_tog_per_cyc, st.avg_alpha, st.cycles, top_sig);
		++shown;
	}
	if (stats.size() > shown) {
		out << std::format("\n*({} lower-share module{} omitted; see full report for all modules)*\n",
		                   stats.size() - shown, (stats.size() - shown) == 1 ? "" : "s");
	}
	if (include_vfs_pointer) {
		out << "\n> [!TIP] Full per-signal toggle breakdown (with RTL lines & bit profiles): `fs_read_lines(path=\"system://verilog/toggles.md\")` (or per-module `system://verilog/design/<dir>/<module>.toggles.md`).\n";
	}
	return out.str();
}

std::string verilog_coverage_report::format_toggle_detailed_markdown(
	std::span<const module_toggle_stats> stats,
	size_t merged_tb_count)
{
	std::ostringstream out;
	out << std::format("# Verilog Switching Activity / Toggle Report ({} testbench{})\n\n",
	                   merged_tb_count, merged_tb_count == 1 ? "" : "es");
	out << "> [!NOTE] Zero-delay RTL switching-activity proxy (excludes combinational glitches; clocks/resets excluded from hot-signal ranking). "
	       "High **Share** + high **Avg α** signals are prime candidates for operand isolation or clock-enable / valid-bit gating.\n\n";

	if (stats.empty()) {
		out << "_No RTL toggle activity recorded._\n";
		return out.str();
	}

	for (const auto &st : stats) {
		out << std::format("## `{}` (`{}`) — Share: {:.1f}% | Weighted: {:.2f} tog/cyc | Avg α: {:.2f} | Cycles: {:.0f}\n\n",
		                   st.module_name, st.rel_file, st.power_share_pct, st.weighted_tog_per_cyc, st.avg_alpha, st.cycles);
		if (!st.has_synth_fanout) {
			out << "*Fanout weights unavailable (unweighted, fanout=1) — run `verilog_compile` first to populate cached `synth.json` fanouts.*\n\n";
		}
		out << "| Signal | Width | Avg α | Tog/cyc | Fanout | Weighted | Hot Bits | Decl | RTL |\n";
		out << "|--------|------:|------:|--------:|-------:|---------:|----------|------|-----|\n";
		constexpr size_t kMaxSignalsPerModule = 40;
		size_t shown = 0;
		for (const auto &sig : st.signals) {
			if (shown >= kMaxSignalsPerModule) {
				break;
			}
			std::string decl = (sig.decl_line > 0)
			                       ? std::format("`{}:{}`", st.rel_file, sig.decl_line)
			                       : std::format("`{}`", st.rel_file);
			std::string rtl_col = sig.rtl_snippet.empty() ? "-" : std::format("`{}`", sig.rtl_snippet);
			std::string fo_col = sig.fanout_from_synth ? std::format("{}", sig.fanout) : "1*";
			out << std::format("| `{}` | {} | {:.2f} | {:.2f} | {} | {:.2f} | {} | {} | {} |\n",
			                   sig.signal_name, sig.width, sig.avg_alpha, sig.toggles_per_cycle,
			                   fo_col, sig.weighted_tog_per_cyc, sig.hot_bits_profile, decl, rtl_col);
			++shown;
		}
		if (st.signals.size() > shown) {
			out << std::format("\n*({} lower-activity signals omitted)*\n", st.signals.size() - shown);
		}
		out << "\n";
	}
	return out.str();
}

namespace
{

// Strip Yosys `--keep-hierarchy` instance suffix (`foo$top.u_foo` or Verilator-mangled `foo__024top__02eu_foo`)
// to recover the canonical RTL module name `foo`.
std::string canonical_gate_module_name(std::string_view raw)
{
	if (!raw.empty() && raw.front() == '\\') {
		raw.remove_prefix(1);
	}
	if (size_t pos = raw.find('$'); pos != std::string_view::npos) {
		raw = raw.substr(0, pos);
	}
	if (size_t pos = raw.find("__024"); pos != std::string_view::npos) {
		raw = raw.substr(0, pos);
	}
	return std::string(raw);
}

// Parse first `file:line` from a Yosys `src` attribute (e.g. `/abs/src/alu.sv:42.5-42.20|...`).
bool parse_yosys_src_anchor(std::string_view src_attr,
                            const fs::path &canon_root,
                            std::string &out_rel_file,
                            int &out_line)
{
	if (src_attr.empty()) {
		return false;
	}
	// Yosys may concatenate multiple origins with '|'; iterate to find the first project RTL source
	size_t pos = 0;
	while (pos < src_attr.size()) {
		size_t bar = src_attr.find('|', pos);
		std::string_view part = (bar == std::string_view::npos) ? src_attr.substr(pos) : src_attr.substr(pos, bar - pos);
		pos = (bar == std::string_view::npos) ? src_attr.size() : (bar + 1);
		size_t colon = part.rfind(':');
		if (colon == std::string_view::npos || colon == 0 || colon + 1 >= part.size()) {
			continue;
		}
		std::string_view file_sv = part.substr(0, colon);
		std::string_view line_sv = part.substr(colon + 1);
		// Skip Yosys internal techmap/share paths
		if (file_sv.find("/share/yosys/") != std::string_view::npos || file_sv.ends_with("cells_map.v")) {
			continue;
		}
		// Extract leading integer line number before '.' or '-'
		size_t digits = 0;
		while (digits < line_sv.size() && line_sv[digits] >= '0' && line_sv[digits] <= '9') {
			++digits;
		}
		if (digits == 0) {
			continue;
		}
		int ln = 0;
		try {
			ln = std::stoi(std::string(line_sv.substr(0, digits)));
		} catch (...) {
			continue;
		}
		if (ln <= 0) {
			continue;
		}
		std::error_code ec;
		fs::path p(file_sv);
		fs::path cp = fs::weakly_canonical(p.is_absolute() ? p : (canon_root / p), ec);
		ec.clear();
		fs::path rel = fs::relative(cp, canon_root, ec);
		ec.clear();
		std::string rel_s = (!rel.empty() && !rel.generic_string().starts_with("..")) ? rel.generic_string() : p.generic_string();
		out_rel_file = std::move(rel_s);
		out_line = ln;
		return true;
	}
	return false;
}

bool is_ff_cell_type(std::string_view cell_type)
{
	return cell_type.find("DFF") != std::string_view::npos ||
	       cell_type.find("dff") != std::string_view::npos ||
	       cell_type.find("LATCH") != std::string_view::npos ||
	       cell_type.find("latch") != std::string_view::npos;
}

} // namespace

std::vector<gate_module_toggle_stats> verilog_coverage_report::parse_and_merge_gate_toggles(
	const fs::path &project_root,
	const fs::path &gate_netlist_path,
	const fs::path &gate_synth_json_path,
	std::span<const fs::path> dat_files)
{
	std::error_code ec;
	fs::path canon_root = fs::weakly_canonical(project_root, ec);
	if (ec) {
		canon_root = project_root;
	}

	// 1. Parse Yosys gate_synth.json: map (canonical_mod, net_name, bit_idx) -> {is_ff, fanout, rel_file, line}
	struct wire_cell_info {
		bool is_ff{false};
		size_t fanout{1};
		std::string rel_file;
		int line{0};
	};
	struct mod_synth_meta {
		std::string rel_file;
		size_t comb_cells{0};
		size_t ff_cells{0};
		bool has_mem_v2{false};
		// (net_name, bit_offset) -> wire_cell_info
		std::map<std::pair<std::string, int>, wire_cell_info> net_bits;
	};
	std::map<std::string, mod_synth_meta> synth_by_mod;

	{
		std::ifstream in(gate_synth_json_path, std::ios::binary);
		nlohmann::json j;
		if (in.is_open()) {
			try {
				in >> j;
			} catch (...) {}
		}
		if (j.is_object() && j.contains("modules") && j["modules"].is_object()) {
			for (const auto &[raw_mod, mod_obj] : j["modules"].items()) {
				if (!mod_obj.is_object()) continue;
				std::string cmod = canonical_gate_module_name(raw_mod);
				auto &meta = synth_by_mod[cmod];
				if (meta.rel_file.empty() && mod_obj.contains("attributes") && mod_obj["attributes"].is_object() &&
				    mod_obj["attributes"].contains("src") && mod_obj["attributes"]["src"].is_string()) {
					int dummy_ln = 0;
					parse_yosys_src_anchor(mod_obj["attributes"]["src"].get<std::string>(), canon_root, meta.rel_file, dummy_ln);
				}

				// Count input sinks per bit ID and record cell driver info per output bit ID
				std::map<int, size_t> bit_sinks;
				std::map<int, wire_cell_info> bit_driver;
				if (mod_obj.contains("cells") && mod_obj["cells"].is_object()) {
					for (const auto &[_, cell_obj] : mod_obj["cells"].items()) {
						if (!cell_obj.is_object()) continue;
						std::string ctype = cell_obj.value("type", "");
						if (ctype == "$mem_v2") {
							meta.has_mem_v2 = true;
							continue;
						}
						// Skip hierarchical submodule instances when counting leaf gates
						if (!ctype.starts_with('$') && !ctype.starts_with('_')) {
							continue;
						}
						bool is_ff = is_ff_cell_type(ctype);
						if (is_ff) ++meta.ff_cells;
						else ++meta.comb_cells;

						std::string c_file;
						int c_line = 0;
						if (cell_obj.contains("attributes") && cell_obj["attributes"].is_object() &&
						    cell_obj["attributes"].contains("src") && cell_obj["attributes"]["src"].is_string()) {
							parse_yosys_src_anchor(cell_obj["attributes"]["src"].get<std::string>(), canon_root, c_file, c_line);
							if (meta.rel_file.empty() && !c_file.empty()) {
								meta.rel_file = c_file;
							}
						}

						if (!cell_obj.contains("connections") || !cell_obj["connections"].is_object()) continue;
						const auto *dirs = (cell_obj.contains("port_directions") && cell_obj["port_directions"].is_object())
						                       ? &cell_obj["port_directions"]
						                       : nullptr;
						for (const auto &[pname, bits_arr] : cell_obj["connections"].items()) {
							if (!bits_arr.is_array()) continue;
							std::string dir = (dirs != nullptr && dirs->contains(pname) && (*dirs)[pname].is_string())
							                      ? (*dirs)[pname].get<std::string>()
							                      : "input";
							for (const auto &b : bits_arr) {
								if (!b.is_number_integer()) continue;
								int bid = b.get<int>();
								if (dir == "output") {
									bit_driver[bid] = {is_ff, 1, c_file, c_line};
								} else {
									bit_sinks[bid] += 1;
								}
							}
						}
					}
				}
				for (auto &[bid, drv] : bit_driver) {
					if (auto it = bit_sinks.find(bid); it != bit_sinks.end() && it->second > 0) {
						drv.fanout = it->second;
					}
				}
				// Collect net-level `src` anchors by bit ID (preferring user-named RTL nets over synthetic
				// `$...`/`_...` wires) because `abc -lut 4` clears `attributes.src` on optimized `$lut` cells
				// while the output wire / aliased RTL net still retains the original `file:line`.
				std::map<int, std::pair<std::string, int>> bit_net_src;
				std::map<int, bool> bit_net_src_is_user;
				if (mod_obj.contains("netnames") && mod_obj["netnames"].is_object()) {
					for (const auto &[net_name, net_obj] : mod_obj["netnames"].items()) {
						if (!net_obj.is_object() || !net_obj.contains("bits") || !net_obj["bits"].is_array()) continue;
						if (!net_obj.contains("attributes") || !net_obj["attributes"].is_object() ||
						    !net_obj["attributes"].contains("src") || !net_obj["attributes"]["src"].is_string()) {
							continue;
						}
						std::string n_file;
						int n_line = 0;
						if (!parse_yosys_src_anchor(net_obj["attributes"]["src"].get<std::string>(), canon_root, n_file, n_line)) {
							continue;
						}
						if (meta.rel_file.empty() && !n_file.empty()) {
							meta.rel_file = n_file;
						}
						bool is_user = !net_name.starts_with('$') && !net_name.starts_with('_');
						for (const auto &b : net_obj["bits"]) {
							if (!b.is_number_integer()) continue;
							int bid = b.get<int>();
							if (!bit_net_src.contains(bid) || (is_user && !bit_net_src_is_user[bid])) {
								bit_net_src[bid] = {n_file, n_line};
								bit_net_src_is_user[bid] = is_user;
							}
						}
					}
					for (const auto &[net_name, net_obj] : mod_obj["netnames"].items()) {
						if (!net_obj.is_object() || !net_obj.contains("bits") || !net_obj["bits"].is_array()) continue;
						const auto &bits = net_obj["bits"];
						for (size_t i = 0; i < bits.size(); ++i) {
							if (!bits[i].is_number_integer()) continue;
							int bid = bits[i].get<int>();
							if (auto dit = bit_driver.find(bid); dit != bit_driver.end()) {
								wire_cell_info info = dit->second;
								if (info.rel_file.empty() || info.line <= 0) {
									if (auto sit = bit_net_src.find(bid); sit != bit_net_src.end()) {
										info.rel_file = sit->second.first;
										info.line = sit->second.second;
									}
								}
								meta.net_bits[{net_name, static_cast<int>(i)}] = std::move(info);
							}
						}
					}
				}
			}
		}
	}

	// 2. Parse Verilator coverage.dat toggle counts for gate_netlist_path (and any behavioral RAM .sv)
	std::string gate_fname = gate_netlist_path.filename().string();
	struct mod_tog_accum {
		uint64_t max_clk_toggles{0};
		// (net_name, bit_idx) -> total toggles
		std::map<std::pair<std::string, int>, uint64_t> bit_toggles;
	};
	std::map<std::string, mod_tog_accum> by_mod;
	uint64_t global_max_clk_toggles = 0;

	for (const auto &dat_path : dat_files) {
		std::ifstream in(dat_path, std::ios::binary);
		if (!in.is_open()) continue;
		std::string line;
		while (std::getline(in, line)) {
			if (line.size() < 5 || line[0] != 'C' || line[1] != ' ') continue;
			size_t q1 = line.find('\'');
			if (q1 == std::string::npos) continue;
			size_t q2 = line.find('\'', q1 + 1);
			if (q2 == std::string::npos) continue;

			std::string_view key_sv(line.data() + q1 + 1, q2 - q1 - 1);
			std::string_view rest(line.data() + q2 + 1, line.size() - q2 - 1);
			while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
			uint64_t count = 0;
			try {
				count = std::stoull(std::string(rest));
			} catch (...) {
				continue;
			}

			std::string_view f_file, f_type, f_page, f_obj;
			size_t pos = 0;
			while (pos < key_sv.size()) {
				size_t soh = key_sv.find('\x01', pos);
				if (soh == std::string_view::npos) break;
				size_t stx = key_sv.find('\x02', soh + 1);
				if (stx == std::string_view::npos) break;
				size_t next_soh = key_sv.find('\x01', stx + 1);
				std::string_view k = key_sv.substr(soh + 1, stx - soh - 1);
				std::string_view v = (next_soh == std::string_view::npos)
				                         ? key_sv.substr(stx + 1)
				                         : key_sv.substr(stx + 1, next_soh - stx - 1);
				if (k == "f") f_file = v;
				else if (k == "t") f_type = v;
				else if (k == "page") f_page = v;
				else if (k == "o") f_obj = v;
				pos = (next_soh == std::string_view::npos) ? key_sv.size() : next_soh;
			}

			const bool is_toggle = (f_type == "toggle") || (f_type.empty() && f_page.starts_with("v_toggle/"));
			if (!is_toggle || f_obj.empty()) continue;

			// Accept entries from gate_netlist_path or from known synthesized modules (including behavioral RAMs)
			std::string raw_mod;
			if (size_t sl = f_page.find('/'); sl != std::string_view::npos && sl + 1 < f_page.size()) {
				raw_mod = std::string(f_page.substr(sl + 1));
			}
			std::string cmod = canonical_gate_module_name(raw_mod);
			bool from_gate = (!gate_fname.empty() && fs::path(f_file).filename().string() == gate_fname);
			if (!from_gate && !synth_by_mod.contains(cmod)) {
				continue;
			}

			bool has_dir = f_obj.ends_with(":0->1") || f_obj.ends_with(":1->0");
			std::string_view sig_part = has_dir ? f_obj.substr(0, f_obj.size() - 5) : f_obj;
			int bit_idx = 0;
			if (size_t br = sig_part.find('['); br != std::string_view::npos) {
				size_t rb = sig_part.find(']', br + 1);
				if (rb != std::string_view::npos && rb > br + 1) {
					try {
						bit_idx = std::stoi(std::string(sig_part.substr(br + 1, rb - br - 1)));
					} catch (...) {
						bit_idx = 0;
					}
				}
				sig_part = sig_part.substr(0, br);
			}
			if (sig_part.empty()) continue;

			auto &macc = by_mod[cmod];
			auto &cnt = macc.bit_toggles[{std::string(sig_part), bit_idx}];
			cnt += count;
			if (is_clock_signal_name(sig_part)) {
				macc.max_clk_toggles = std::max(macc.max_clk_toggles, cnt);
				global_max_clk_toggles = std::max(global_max_clk_toggles, macc.max_clk_toggles);
			}
		}
	}

	// 3. Correlate gate toggles with Yosys cell types, fanouts, and original RTL src lines
	std::vector<gate_module_toggle_stats> results;
	double grand_weighted = 0.0;

	for (const auto &[cmod, macc] : by_mod) {
		auto sit = synth_by_mod.find(cmod);
		if (sit == synth_by_mod.end()) continue;
		const auto &meta = sit->second;

		gate_module_toggle_stats gm;
		gm.module_name = cmod;
		gm.rel_file = meta.rel_file;
		gm.comb_cells = meta.comb_cells;
		gm.ff_cells = meta.ff_cells;
		gm.is_behavioral_mem = meta.has_mem_v2;
		uint64_t eff_clk = (macc.max_clk_toggles >= 2) ? macc.max_clk_toggles : global_max_clk_toggles;
		gm.cycles = (eff_clk >= 2) ? (static_cast<double>(eff_clk) / 2.0) : 1.0;

		struct line_accum {
			size_t comb_cells{0};
			size_t ff_cells{0};
			double tog_per_cyc{0.0};
			double weighted{0.0};
		};
		std::map<std::pair<std::string, int>, line_accum> hot_map;

		for (const auto &[nb, toggles] : macc.bit_toggles) {
			if (is_clock_signal_name(nb.first) || is_reset_signal_name(nb.first)) {
				continue;
			}
			double tpc = static_cast<double>(toggles) / gm.cycles;
			if (auto wit = meta.net_bits.find(nb); wit != meta.net_bits.end()) {
				const auto &winfo = wit->second;
				double wt = tpc * static_cast<double>(winfo.fanout);
				if (winfo.is_ff) gm.ff_tog_per_cyc += tpc;
				else gm.comb_tog_per_cyc += tpc;
				gm.weighted_tog_per_cyc += wt;
				if (!winfo.rel_file.empty() && winfo.line > 0) {
					auto &la = hot_map[{winfo.rel_file, winfo.line}];
					if (winfo.is_ff) ++la.ff_cells;
					else ++la.comb_cells;
					la.tog_per_cyc += tpc;
					la.weighted += wt;
				} else if (toggles > 0) {
					auto &la = hot_map[{"(internal LUT/abc logic)", 0}];
					if (winfo.is_ff) ++la.ff_cells;
					else ++la.comb_cells;
					la.tog_per_cyc += tpc;
					la.weighted += wt;
				}
			} else if (meta.has_mem_v2) {
				// Behavioral RAM kept as RTL: count port/signal toggles unweighted
				gm.comb_tog_per_cyc += tpc;
				gm.weighted_tog_per_cyc += tpc;
			}
		}

		size_t total_cells = gm.comb_cells + gm.ff_cells;
		if (total_cells > 0) {
			gm.avg_cell_alpha = (gm.comb_tog_per_cyc + gm.ff_tog_per_cyc) / static_cast<double>(total_cells);
		}
		for (const auto &[fl, la] : hot_map) {
			gate_hot_line_stats hl;
			hl.rel_file = fl.first;
			hl.line = fl.second;
			hl.comb_cells = la.comb_cells;
			hl.ff_cells = la.ff_cells;
			hl.tog_per_cyc = la.tog_per_cyc;
			hl.weighted_tog_per_cyc = la.weighted;
			if (fl.second > 0) {
				hl.rtl_snippet = format_rtl_table_cell(build_range_snippet(canon_root / fl.first, fl.second, fl.second));
			} else {
				hl.rtl_snippet = "(synthesized combinational LUTs optimized across lines)";
			}
			gm.hot_lines.push_back(std::move(hl));
		}
		std::sort(gm.hot_lines.begin(), gm.hot_lines.end(), [](const gate_hot_line_stats &a, const gate_hot_line_stats &b) {
			if (std::abs(a.weighted_tog_per_cyc - b.weighted_tog_per_cyc) > 1e-9) {
				return a.weighted_tog_per_cyc > b.weighted_tog_per_cyc;
			}
			return std::tie(a.rel_file, a.line) < std::tie(b.rel_file, b.line);
		});

		grand_weighted += gm.weighted_tog_per_cyc;
		results.push_back(std::move(gm));
	}

	for (auto &gm : results) {
		gm.power_share_pct = (grand_weighted > 1e-9) ? (100.0 * gm.weighted_tog_per_cyc / grand_weighted) : 0.0;
	}
	std::sort(results.begin(), results.end(), [](const gate_module_toggle_stats &a, const gate_module_toggle_stats &b) {
		if (std::abs(a.weighted_tog_per_cyc - b.weighted_tog_per_cyc) > 1e-9) {
			return a.weighted_tog_per_cyc > b.weighted_tog_per_cyc;
		}
		return a.module_name < b.module_name;
	});
	return results;
}

std::string verilog_coverage_report::format_gate_toggle_summary_markdown(
	std::span<const gate_module_toggle_stats> stats,
	size_t passed_tb_count,
	size_t total_tb_count,
	size_t skipped_tb_count,
	std::string_view synth_model_label,
	bool include_vfs_pointer)
{
	std::ostringstream out;
	double tot_weighted = 0.0;
	double tot_comb = 0.0;
	double tot_ff = 0.0;
	size_t tot_comb_cells = 0;
	size_t tot_ff_cells = 0;
	double max_cycles = 0.0;
	for (const auto &st : stats) {
		tot_weighted += st.weighted_tog_per_cyc;
		tot_comb += st.comb_tog_per_cyc;
		tot_ff += st.ff_tog_per_cyc;
		tot_comb_cells += st.comb_cells;
		tot_ff_cells += st.ff_cells;
		max_cycles = std::max(max_cycles, st.cycles);
	}

	out << std::format("## Gate-Level Switching Activity / Power Judgment ({}, {}/{} testbenches",
	                   synth_model_label, passed_tb_count, total_tb_count);
	if (skipped_tb_count > 0) {
		out << std::format(", {} skipped due to internal probes", skipped_tb_count);
	}
	out << ")\n\n";
	out << std::format("- **Total Gate-Level Score**: **{:.2f} weighted tog/cyc** (Comb: {:.2f} tog/cyc, FF: {:.2f} tog/cyc | {} comb + {} FF cells | {:.0f} cycles, zero-delay)\n\n",
	                   tot_weighted, tot_comb, tot_ff, tot_comb_cells, tot_ff_cells, max_cycles);

	if (stats.empty()) {
		out << "_No gate-level toggle activity recorded._\n";
		return out.str();
	}

	out << "| Module | Share | Weighted Tog/cyc | Comb Tog/cyc | FF Tog/cyc | Avg α/cell | Cells (Comb/FF) |\n";
	out << "|--------|------:|-----------------:|-------------:|-----------:|-----------:|----------------:|\n";
	for (const auto &st : stats) {
		std::string mod_lbl = st.is_behavioral_mem ? std::format("`{}` *(BRAM)*", st.module_name) : std::format("`{}`", st.module_name);
		out << std::format("| {} | {:.1f}% | {:.2f} | {:.2f} | {:.2f} | {:.2f} | {} / {} |\n",
		                   mod_lbl, st.power_share_pct, st.weighted_tog_per_cyc, st.comb_tog_per_cyc,
		                   st.ff_tog_per_cyc, st.avg_cell_alpha, st.comb_cells, st.ff_cells);
	}
	if (include_vfs_pointer) {
		out << "\n> [!TIP] Full gate-level hot RTL lines (with stripped RTL snippets): `fs_read_lines(path=\"system://verilog/gate_toggles.md\")` (or per-module `system://verilog/design/<dir>/<module>.gate_toggles.md`).\n";
	}
	return out.str();
}

std::string verilog_coverage_report::format_gate_toggle_detailed_markdown(
	std::span<const gate_module_toggle_stats> stats,
	size_t passed_tb_count,
	size_t total_tb_count,
	size_t skipped_tb_count,
	std::string_view synth_model_label)
{
	std::ostringstream out;
	out << std::format("# Gate-Level Switching Activity / Power Judgment Report ({}, {}/{} testbenches",
	                   synth_model_label, passed_tb_count, total_tb_count);
	if (skipped_tb_count > 0) {
		out << std::format(", {} skipped", skipped_tb_count);
	}
	out << ")\n\n";
	out << "> [!NOTE] Post-synthesis zero-delay LUT/gate + FF switching activity (excludes combinational glitches; clocks/resets excluded). "
	       "Invariant to cosmetic RTL rewrites — use as an apples-to-apples before/after power judgment score.\n\n";

	for (const auto &st : stats) {
		out << std::format("## `{}` (`{}`) — Share: {:.1f}% | Weighted: {:.2f} tog/cyc | Comb: {:.2f} | FF: {:.2f} | Cells: {} comb / {} FF | Cycles: {:.0f}\n\n",
		                   st.module_name, st.rel_file.empty() ? "-" : st.rel_file,
		                   st.power_share_pct, st.weighted_tog_per_cyc, st.comb_tog_per_cyc, st.ff_tog_per_cyc,
		                   st.comb_cells, st.ff_cells, st.cycles);
		if (st.hot_lines.empty()) {
			out << (st.is_behavioral_mem
			            ? "_Behavioral RAM module kept unsynthesized to preserve `$readmemh` and avoid FF blowup._\n\n"
			            : "_No attributed gate-level hot lines._\n\n");
			continue;
		}
		out << "| Location | Cells (Comb/FF) | Tog/cyc | Weighted | RTL |\n";
		out << "|----------|----------------:|--------:|---------:|-----|\n";
		constexpr size_t kMaxHotLines = 30;
		size_t shown = 0;
		for (const auto &hl : st.hot_lines) {
			if (shown >= kMaxHotLines) break;
			std::string loc = (hl.line > 0) ? std::format("`{}:{}`", hl.rel_file, hl.line) : hl.rel_file;
			std::string rtl_col = hl.rtl_snippet.empty() ? "-"
			                          : (hl.line > 0 ? std::format("`{}`", hl.rtl_snippet) : std::format("*{}*", hl.rtl_snippet));
			out << std::format("| {} | {} / {} | {:.2f} | {:.2f} | {} |\n",
			                   loc, hl.comb_cells, hl.ff_cells,
			                   hl.tog_per_cyc, hl.weighted_tog_per_cyc, rtl_col);
			++shown;
		}
		if (st.hot_lines.size() > shown) {
			out << std::format("\n*({} lower-activity RTL lines omitted)*\n", st.hot_lines.size() - shown);
		}
		out << "\n";
	}
	return out.str();
}

} // namespace verilog
