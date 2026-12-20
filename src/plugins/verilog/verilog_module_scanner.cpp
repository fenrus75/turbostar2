#include "plugins/verilog/verilog_module_scanner.h"

#include "fs_basics.h"
#include "mapped_file.h"
#include "plugins/verilog/vcd_parser.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctre.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>

namespace verilog
{

namespace
{

struct cached_sv_file {
	dev_t dev{0};
	ino_t ino{0};
	size_t size{0};
	time_t mtime_sec{0};
	long mtime_nsec{0};
	std::shared_ptr<const std::string> stripped;
	std::shared_ptr<const std::vector<std::string>> module_names;
};

constexpr size_t kMaxScannerCacheEntries = 512;

// Protects g_sv_scanner_cache across concurrent Verilog tool workers.
// Leaf mutex: never acquire other mutexes or run external I/O while holding this lock.
std::mutex g_sv_scanner_cache_mutex;
std::unordered_map<std::string, cached_sv_file> g_sv_scanner_cache;

bool stamp_matches(const cached_sv_file &entry, const mapped_file &mf) noexcept
{
	return entry.dev == mf.st_dev() && entry.ino == mf.st_ino() && entry.size == mf.size() &&
	       entry.mtime_sec == mf.mtime_sec() && entry.mtime_nsec == mf.mtime_nsec();
}

std::shared_ptr<const std::string> get_cached_stripped(std::string_view path, const mapped_file &mf)
{
	std::string key(path);
	{
		std::lock_guard<std::mutex> lock(g_sv_scanner_cache_mutex);
		auto it = g_sv_scanner_cache.find(key);
		if (it != g_sv_scanner_cache.end() && stamp_matches(it->second, mf) && it->second.stripped) {
			return it->second.stripped;
		}
	}

	auto stripped = std::make_shared<std::string>(verilog_module_scanner::strip_comments(mf.string_view()));

	{
		std::lock_guard<std::mutex> lock(g_sv_scanner_cache_mutex);
		if (g_sv_scanner_cache.size() >= kMaxScannerCacheEntries && !g_sv_scanner_cache.contains(key)) {
			g_sv_scanner_cache.clear();
		}
		auto &entry = g_sv_scanner_cache[key];
		if (!stamp_matches(entry, mf)) {
			entry.dev = mf.st_dev();
			entry.ino = mf.st_ino();
			entry.size = mf.size();
			entry.mtime_sec = mf.mtime_sec();
			entry.mtime_nsec = mf.mtime_nsec();
			entry.module_names.reset();
		}
		entry.stripped = stripped;
	}
	return stripped;
}

std::shared_ptr<const std::vector<std::string>> get_cached_module_names(std::string_view path, const mapped_file &mf)
{
	std::string key(path);
	{
		std::lock_guard<std::mutex> lock(g_sv_scanner_cache_mutex);
		auto it = g_sv_scanner_cache.find(key);
		if (it != g_sv_scanner_cache.end() && stamp_matches(it->second, mf) && it->second.module_names) {
			return it->second.module_names;
		}
	}

	auto clean = get_cached_stripped(path, mf);
	auto names = std::make_shared<std::vector<std::string>>();
	const char *start = clean->data();
	const char *end = clean->data() + clean->size();
	while (start < end) {
		auto match = ctre::search<R"(\bmodule\s+([a-zA-Z_][a-zA-Z_0-9]*)\b)">(start, end);
		if (!match) {
			break;
		}
		std::string mod_name = match.get<1>().to_string();
		if (mod_name != "endmodule" && mod_name != "begin" && mod_name != "task" && mod_name != "function") {
			names->push_back(std::move(mod_name));
		}
		start = match.data() + match.size();
	}

	{
		std::lock_guard<std::mutex> lock(g_sv_scanner_cache_mutex);
		if (g_sv_scanner_cache.size() >= kMaxScannerCacheEntries && !g_sv_scanner_cache.contains(key)) {
			g_sv_scanner_cache.clear();
		}
		auto &entry = g_sv_scanner_cache[key];
		if (!stamp_matches(entry, mf)) {
			entry.dev = mf.st_dev();
			entry.ino = mf.st_ino();
			entry.size = mf.size();
			entry.mtime_sec = mf.mtime_sec();
			entry.mtime_nsec = mf.mtime_nsec();
			entry.stripped = clean;
		}
		entry.module_names = names;
	}
	return names;
}

} // namespace

bool verilog_module_scanner::is_ignored_file(const std::filesystem::path &p)
{
	std::string fname = p.filename().string();
	if (fname.ends_with('~') || fname.ends_with(".bak") || fname.ends_with(".org") ||
	    fname.ends_with(".twoport") || fname.ends_with(".orig") || fname.starts_with(".#") ||
	    fname.starts_with('.')) {
		return true;
	}
	if (fname.starts_with("tb_") || fname.ends_with("_tb.sv") || fname.ends_with("_tb.v") ||
	    fname.ends_with("_props.sv") || fname.ends_with("_props.v") ||
	    fname.find("testbench") != std::string::npos) {
		return true;
	}
	for (const auto &part : p) {
		std::string s = part.string();
		if ((s.size() > 1 && s[0] == '.' && s != "..") || s == "build" ||
		    s == "obj_dir" || s == "tb" || s == "testbench" || s == "formal" || s == "templates") {
			return true;
		}
	}
	return false;
}

std::string verilog_module_scanner::strip_comments(std::string_view code)
{
	std::string out;
	out.reserve(code.size());
	bool in_line_comment = false;
	bool in_block_comment = false;
	bool in_string = false;

	for (size_t i = 0; i < code.size(); ++i) {
		char c = code[i];
		char next = (i + 1 < code.size()) ? code[i + 1] : '\0';

		if (in_line_comment) {
			if (c == '\n') {
				in_line_comment = false;
				out.push_back('\n');
			}
		} else if (in_block_comment) {
			if (c == '*' && next == '/') {
				in_block_comment = false;
				++i;
				out.push_back(' ');
			} else if (c == '\n') {
				out.push_back('\n');
			}
		} else if (in_string) {
			out.push_back(c);
			if (c == '\\' && next != '\0') {
				out.push_back(next);
				++i;
			} else if (c == '"') {
				in_string = false;
			}
		} else {
			if (c == '/' && next == '/') {
				in_line_comment = true;
				++i;
			} else if (c == '/' && next == '*') {
				in_block_comment = true;
				++i;
			} else if (c == '"') {
				in_string = true;
				out.push_back(c);
			} else {
				out.push_back(c);
			}
		}
	}
	return out;
}

std::vector<std::string> verilog_module_scanner::find_synthesizable_files(const std::filesystem::path &root)
{
	std::vector<std::string> sv_files;
	std::error_code ec;

	if (std::filesystem::is_regular_file(root, ec)) {
		// Check only filename rules for an explicitly passed single file (not ancestor dirs above root)
		if (!is_ignored_file(root.filename())) {
			auto ext = root.extension().string();
			if (ext == ".sv" || ext == ".v") {
				sv_files.push_back(root.string());
			}
		}
	} else if (std::filesystem::is_directory(root, ec)) {
		std::filesystem::recursive_directory_iterator it(
		    root, std::filesystem::directory_options::skip_permission_denied, ec);
		std::filesystem::recursive_directory_iterator end;
		while (!ec && it != end) {
			std::error_code entry_ec;
			if (it->is_directory(entry_ec) && !entry_ec) {
				std::string dname = it->path().filename().string();
				if ((dname.size() > 1 && dname[0] == '.' && dname != "..") ||
				    dname == "build" || dname == "obj_dir" || dname == "tb" ||
				    dname == "testbench" || dname == "formal" || dname == "templates" ||
				    dname == "subprojects" || dname == "node_modules") {
					it.disable_recursion_pending();
				}
			} else {
				entry_ec.clear();
				if (it->is_regular_file(entry_ec) && !entry_ec) {
					std::filesystem::path rel = std::filesystem::relative(it->path(), root, entry_ec);
					const std::filesystem::path &check_p = (!entry_ec && !rel.empty()) ? rel : it->path().filename();
					if (!is_ignored_file(check_p)) {
						auto ext = it->path().extension().string();
						if (ext == ".sv" || ext == ".v") {
							sv_files.push_back(it->path().string());
						}
					}
				}
			}
			it.increment(ec);
			if (ec) {
				ec.clear();
			}
		}
	}
	std::sort(sv_files.begin(), sv_files.end());
	order_sources_packages_first(sv_files);
	return sv_files;
}

std::vector<std::string> verilog_module_scanner::find_formal_files(const std::filesystem::path &root)
{
	std::vector<std::string> formal_files;
	std::error_code ec;
	std::filesystem::path formal_dir = root / "formal";
	if (!std::filesystem::is_directory(formal_dir, ec)) {
		return formal_files;
	}
	std::filesystem::recursive_directory_iterator it(
	    formal_dir, std::filesystem::directory_options::skip_permission_denied, ec);
	std::filesystem::recursive_directory_iterator end;
	while (!ec && it != end) {
		std::error_code entry_ec;
		if (it->is_regular_file(entry_ec) && !entry_ec) {
			const auto &p = it->path();
			std::string fname = p.filename().string();
			bool skip = fname.empty() || fname.starts_with('.') || fname.ends_with('~') ||
				    fname.ends_with(".bak") || fname.ends_with(".orig");
			auto ext = p.extension().string();
			if (!skip && (ext == ".sv" || ext == ".v")) {
				formal_files.push_back(p.string());
			}
		}
		it.increment(ec);
		if (ec) {
			ec.clear();
		}
	}
	std::sort(formal_files.begin(), formal_files.end());
	return formal_files;
}

std::vector<discovered_module> verilog_module_scanner::discover_modules_in_files(std::span<const std::string> files)
{
	std::vector<discovered_module> results;
	for (const auto &fpath : files) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf) {
			continue;
		}

		auto mod_names = get_cached_module_names(fpath, *mf);
		for (const auto &mod_name : *mod_names) {
			results.push_back({mod_name, fpath});
		}
	}
	return results;
}

std::vector<discovered_module> verilog_module_scanner::scan(const std::filesystem::path &root, std::vector<std::string> &out_all_files)
{
	out_all_files = find_synthesizable_files(root);
	if (out_all_files.empty()) {
		return {};
	}
	return discover_modules_in_files(out_all_files);
}

bool verilog_module_scanner::is_testbench_file(const std::filesystem::path &p)
{
	std::string fname = p.filename().string();
	if (fname.ends_with('~') || fname.ends_with(".bak") || fname.ends_with(".org") ||
	    fname.ends_with(".twoport") || fname.ends_with(".orig") || fname.starts_with(".#") ||
	    fname.starts_with('.')) {
		return false;
	}
	auto ext = p.extension().string();
	if (ext != ".sv" && ext != ".v") {
		return false;
	}
	for (const auto &part : p) {
		std::string s = part.string();
		if ((s.size() > 1 && s[0] == '.' && s != "..") || s == "build" ||
		    s == "obj_dir" || s == "templates") {
			return false;
		}
	}
	if (fname.starts_with("tb_") || fname.ends_with("_tb.sv") || fname.ends_with("_tb.v") ||
	    fname.find("testbench") != std::string::npos) {
		return true;
	}
	for (const auto &part : p.parent_path()) {
		std::string s = part.string();
		if (s == "tb" || s == "testbench") {
			return true;
		}
	}
	return false;
}

std::vector<std::string> verilog_module_scanner::find_testbench_files(const std::filesystem::path &root)
{
	std::vector<std::string> tb_files;
	std::error_code ec;

	if (std::filesystem::is_regular_file(root, ec)) {
		auto ext = root.extension().string();
		if (ext == ".sv" || ext == ".v") {
			tb_files.push_back(root.string());
		}
	} else if (std::filesystem::is_directory(root, ec)) {
		std::filesystem::recursive_directory_iterator it(
		    root, std::filesystem::directory_options::skip_permission_denied, ec);
		std::filesystem::recursive_directory_iterator end;
		while (!ec && it != end) {
			std::error_code entry_ec;
			if (it->is_directory(entry_ec) && !entry_ec) {
				std::string dname = it->path().filename().string();
				if ((dname.size() > 1 && dname[0] == '.' && dname != "..") ||
				    dname == "build" || dname == "obj_dir" || dname == "templates" ||
				    dname == "subprojects" || dname == "node_modules") {
					it.disable_recursion_pending();
				}
			} else {
				entry_ec.clear();
				if (it->is_regular_file(entry_ec) && !entry_ec) {
					std::filesystem::path rel = std::filesystem::relative(it->path(), root, entry_ec);
					const std::filesystem::path &check_p = (!entry_ec && !rel.empty()) ? rel : it->path().filename();
					if (is_testbench_file(check_p)) {
						tb_files.push_back(it->path().string());
					}
				}
			}
			it.increment(ec);
			if (ec) {
				ec.clear();
			}
		}
	}
	std::sort(tb_files.begin(), tb_files.end());
	return tb_files;
}

std::vector<std::string> verilog_module_scanner::stage_readmem_files(std::span<const std::string> source_files,
                                                                     const std::filesystem::path &work_dir,
                                                                     const std::filesystem::path &project_root)
{
	std::vector<std::string> staged;
	std::error_code ec;

	// Establish canonical sandbox boundary: never stage files outside project_root (or work_dir if unspecified).
	const std::filesystem::path effective_root = project_root.empty() ? work_dir : project_root;
	const std::filesystem::path canon_root = std::filesystem::weakly_canonical(effective_root, ec);
	if (ec || canon_root.empty()) {
		return staged;
	}

	auto accept_candidate = [&](const std::filesystem::path &cand) -> std::filesystem::path {
		std::error_code cec;
		std::filesystem::path canon_cand = std::filesystem::canonical(cand, cec);
		if (cec || !std::filesystem::is_regular_file(canon_cand, cec) || cec) {
			return {};
		}
		if (!fs_utils::is_path_within_root(canon_cand, canon_root)) {
			return {};
		}
		return canon_cand;
	};

	for (const auto &fpath : source_files) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		auto clean_ptr = get_cached_stripped(fpath, *mf);
		const std::string &clean_content = *clean_ptr;

		const char *start = clean_content.data();
		const char *end = clean_content.data() + clean_content.size();

		while (start < end) {
			auto match = ctre::search<R"re(\$(?:readmem[hb]|fopen)\s*\(\s*"([^"]+)")re">(start, end);
			if (!match) {
				break;
			}
			std::string untrusted_ref_file = match.get<1>().to_string();
			start = match.data() + match.size();

			if (untrusted_ref_file.empty() || untrusted_ref_file.find('\0') != std::string::npos) {
				continue;
			}
			std::filesystem::path ref_p(untrusted_ref_file);
			if (ref_p.empty() || ref_p.is_absolute()) {
				continue;
			}
			bool has_parent_ref = false;
			for (const auto &comp : ref_p) {
				if (comp == "..") {
					has_parent_ref = true;
					break;
				}
			}
			if (has_parent_ref) {
				continue;
			}

			std::filesystem::path dest_p = work_dir / ref_p;
			if (std::filesystem::exists(dest_p, ec)) {
				continue;
			}
			ec.clear();

			// Look for the referenced file next to the RTL/TB source file first, then directly
			// relative to canon_root (e.g. `src/cpu/decode/foo.hex` from any nesting depth),
			// then ancestor directories up to canon_root, then recursively in work_dir for bare filenames.
			std::filesystem::path src_dir = std::filesystem::weakly_canonical(std::filesystem::path(fpath).parent_path(), ec);
			ec.clear();
			std::filesystem::path found_p;
			if (!src_dir.empty() && fs_utils::is_path_within_root(src_dir, canon_root)) {
				found_p = accept_candidate(src_dir / ref_p);
			}
			if (found_p.empty()) {
				found_p = accept_candidate(canon_root / ref_p);
			}
			if (found_p.empty() && !src_dir.empty() && fs_utils::is_path_within_root(src_dir, canon_root)) {
				std::filesystem::path anc = src_dir.parent_path();
				for (int up = 0; up < 6 && !anc.empty() && found_p.empty() && fs_utils::is_path_within_root(anc, canon_root); ++up) {
					found_p = accept_candidate(anc / ref_p);
					if (anc == canon_root) {
						break;
					}
					anc = anc.parent_path();
				}
			}
			if (found_p.empty() && ref_p.filename() == ref_p) {
				std::filesystem::recursive_directory_iterator it(
				    work_dir, std::filesystem::directory_options::skip_permission_denied, ec);
				std::filesystem::recursive_directory_iterator end_it;
				while (!ec && it != end_it) {
					std::error_code entry_ec;
					if (it->is_regular_file(entry_ec) && !entry_ec && it->path().filename() == ref_p) {
						std::filesystem::path accepted = accept_candidate(it->path());
						if (!accepted.empty()) {
							found_p = std::move(accepted);
							break;
						}
					}
					it.increment(ec);
					if (ec) {
						ec.clear();
					}
				}
			}
			if (!found_p.empty()) {
				if (dest_p.has_parent_path()) {
					std::filesystem::create_directories(dest_p.parent_path(), ec);
				}
				// Remove any broken symlink at dest_p before symlinking/copying
				if (std::filesystem::is_symlink(dest_p, ec)) {
					std::filesystem::remove(dest_p, ec);
				}
				std::filesystem::path rel_target = std::filesystem::relative(found_p, dest_p.parent_path(), ec);
				if (!ec && !rel_target.empty()) {
					std::filesystem::create_symlink(rel_target, dest_p, ec);
				} else {
					ec.clear();
					std::filesystem::copy_file(found_p, dest_p, std::filesystem::copy_options::overwrite_existing, ec);
				}
				if (!ec) {
					staged.push_back(untrusted_ref_file);
				}
			}
		}
	}
	return staged;
}

std::string verilog_module_scanner::extract_dumpfile_path(const std::filesystem::path &testbench_file)
{
	std::string err;
	auto mf = mapped_file::get_cached(testbench_file.string(), err, /*populate=*/false);
	if (!mf) {
		return "";
	}
	auto clean_ptr = get_cached_stripped(testbench_file.string(), *mf);
	const std::string &clean_content = *clean_ptr;

	auto match = ctre::search<R"re(\$dumpfile\s*\(\s*"([^"]+)"\s*\))re">(clean_content);
	if (match) {
		std::string p = match.get<1>().to_string();
		if (!p.empty() && p.find("..") == std::string::npos) {
			return p;
		}
	}
	if (ctre::search<R"(\$(?:dumpfile|dumpvars)\b)">(clean_content)) {
		return "dump.vcd";
	}
	return "";
}

std::string verilog_module_scanner::resolve_vcd_path(const std::filesystem::path &project_root,
                                                     std::string_view requested_path,
                                                     std::string_view requested_instance)
{
	std::error_code ec;
	std::filesystem::path root = project_root.empty() ? std::filesystem::path(".") : project_root;

	if (!requested_path.empty()) {
		std::filesystem::path req_p(requested_path);
		if (std::filesystem::exists(req_p, ec) || std::filesystem::exists(root / req_p, ec)) {
			return std::string(requested_path);
		}
	}

	auto qualify_with_root = [&](const std::filesystem::path &rel_p) -> std::string {
		if (!std::filesystem::exists(rel_p, ec) && std::filesystem::exists(root / rel_p, ec)) {
			return (root / rel_p).string();
		}
		return rel_p.string();
	};

	// Discover the VCD path declared by $dumpfile("...") in the project's testbench file(s)
	std::string tb_dump = "dump.vcd";
	auto tbs = find_testbench_files(root);
	std::vector<std::string> candidate_vcds;
	auto add_candidate_vcd = [&](std::string_view vcd_rel) {
		if (vcd_rel.empty()) {
			return;
		}
		std::string q = qualify_with_root(vcd_rel);
		if (std::filesystem::exists(q, ec) && std::ranges::find(candidate_vcds, q) == candidate_vcds.end()) {
			candidate_vcds.push_back(std::move(q));
		}
	};

	add_candidate_vcd("dump.vcd");
	for (const auto &tb : tbs) {
		std::string extracted = extract_dumpfile_path(tb);
		if (!extracted.empty()) {
			if (tb_dump == "dump.vcd" || extracted != "dump.vcd") {
				if (tb_dump == "dump.vcd") {
					tb_dump = extracted;
				}
			}
			add_candidate_vcd(extracted);
		}
	}

	if (requested_path.empty()) {
		if (candidate_vcds.size() > 1) {
			std::ranges::stable_sort(candidate_vcds, [&](const std::string &a, const std::string &b) {
				if (!requested_instance.empty()) {
					bool a_match = std::filesystem::path(a).stem().string().find(requested_instance) != std::string::npos;
					bool b_match = std::filesystem::path(b).stem().string().find(requested_instance) != std::string::npos;
					if (a_match != b_match) {
						return a_match;
					}
				}
				std::error_code ec_a, ec_b;
				auto ta = std::filesystem::last_write_time(a, ec_a);
				auto tb_time = std::filesystem::last_write_time(b, ec_b);
				if (!ec_a && !ec_b && ta != tb_time) {
					return ta > tb_time;
				}
				return false;
			});
			if (!requested_instance.empty()) {
				for (const auto &cand : candidate_vcds) {
					vcd_parser vp;
					std::string err;
					if (vp.parse_header(cand, err) && resolve_vcd_instance_scope(vp, requested_instance, root).has_value()) {
						return cand;
					}
				}
			}
			return candidate_vcds.front();
		} else if (candidate_vcds.size() == 1) {
			return candidate_vcds.front();
		}
		return qualify_with_root(tb_dump);
	}

	// If the caller passed e.g. "sim/dump.vcd" when the testbench wrote "dump.vcd" in root, redirect to tb_dump
	std::filesystem::path req_p(requested_path);
	std::filesystem::path tb_p(tb_dump);
	if (req_p.filename() == tb_p.filename() && std::filesystem::exists(root / tb_p, ec)) {
		return qualify_with_root(tb_p);
	}
	std::filesystem::path sibling_p = tb_p.parent_path() / req_p.filename();
	if (!req_p.filename().empty() && std::filesystem::exists(root / sibling_p, ec)) {
		return qualify_with_root(sibling_p);
	}

	return std::string(requested_path);
}

std::string verilog_module_scanner::resolve_module_name(std::string_view requested_module,
                                                        std::string_view safe_file,
                                                        std::span<const std::string> all_sources)
{
	std::vector<discovered_module> file_mods;
	if (!safe_file.empty()) {
		std::string sf(safe_file);
		file_mods = discover_modules_in_files(std::span<const std::string>(&sf, 1));
		if (requested_module.empty() && !file_mods.empty()) {
			return file_mods.front().module_name;
		}
	}

	if (requested_module.empty()) {
		return "";
	}

	std::string req(requested_module);
	std::string leaf = req;
	if (req.ends_with(".sv") || req.ends_with(".v")) {
		leaf = std::filesystem::path(req).stem().string();
	} else if (auto pos = req.find_last_of("./"); pos != std::string::npos && pos + 1 < req.size()) {
		leaf = req.substr(pos + 1);
	}

	auto all_mods = discover_modules_in_files(all_sources);
	for (const auto &fm : file_mods) {
		bool exists = false;
		for (const auto &am : all_mods) {
			if (am.module_name == fm.module_name) {
				exists = true;
				break;
			}
		}
		if (!exists) {
			all_mods.push_back(fm);
		}
	}

	// 1. Exact match on declared module name
	for (const auto &m : all_mods) {
		if (m.module_name == req || m.module_name == leaf) {
			return m.module_name;
		}
	}

	// 2. Single declared module inside an explicitly specified file
	if (file_mods.size() == 1) {
		return file_mods.front().module_name;
	}

	// 3. Match on source filename or filename stem (e.g., "alu" or "alu.sv" -> "alu_mod" in sv/alu/alu.sv)
	for (const auto &m : all_mods) {
		std::filesystem::path src_p(m.source_file);
		if (src_p.stem().string() == req || src_p.stem().string() == leaf || src_p.filename().string() == req) {
			return m.module_name;
		}
	}

	// 4. Match on _mod suffix / prefix convention
	for (const auto &m : all_mods) {
		if (m.module_name == leaf + "_mod" || leaf == m.module_name + "_mod") {
			return m.module_name;
		}
	}

	// 5. Match on RTL submodule instance name (e.g. "cpu cpu8008(" -> "cpu", "alu_mod alu(" -> "alu_mod")
	auto is_known_module = [&](std::string_view cand) -> bool {
		for (const auto &m : all_mods) {
			if (m.module_name == cand) {
				return true;
			}
		}
		return false;
	};

	for (const auto &fpath : all_sources) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf) {
			continue;
		}
		auto clean_ptr = get_cached_stripped(fpath, *mf);
		const std::string &clean_content = *clean_ptr;

		const char *start = clean_content.data();
		const char *end = clean_content.data() + clean_content.size();
		while (start < end) {
			auto match = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s+([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(start, end);
			if (!match) {
				break;
			}
			std::string mod_type = match.get<1>().to_string();
			std::string inst_name = match.get<2>().to_string();
			if (is_known_module(mod_type) && (inst_name == req || inst_name == leaf)) {
				return mod_type;
			}
			start = match.data() + match.size();
		}

		start = clean_content.data();
		while (start < end) {
			auto match = ctre::search<R"re(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*#\s*\([^;]*?\)\s*([a-zA-Z_][a-zA-Z_0-9]*)\s*\()re">(start, end);
			if (!match) {
				break;
			}
			std::string mod_type = match.get<1>().to_string();
			std::string inst_name = match.get<2>().to_string();
			if (is_known_module(mod_type) && (inst_name == req || inst_name == leaf)) {
				return mod_type;
			}
			start = match.data() + match.size();
		}
	}

	return req;
}

namespace
{

constexpr bool is_sv_ident_char(char c) noexcept
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

constexpr std::string_view trim_sv(std::string_view s) noexcept
{
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string_view::npos) {
		return {};
	}
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

bool is_valid_sv_identifier(std::string_view s) noexcept
{
	if (s.empty()) {
		return false;
	}
	char first = s.front();
	if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
		return false;
	}
	for (char c : s) {
		if (!is_sv_ident_char(c)) {
			return false;
		}
	}
	static constexpr std::string_view keywords[] = {
		"module", "endmodule", "input", "output", "inout", "logic", "wire", "reg", "bit",
		"int", "integer", "byte", "shortint", "longint", "typedef", "enum", "struct", "union",
		"begin", "end", "always", "always_ff", "always_comb", "always_latch", "assign",
		"if", "else", "case", "casex", "casez", "endcase", "default", "for", "while",
		"function", "endfunction", "task", "endtask", "package", "endpackage", "parameter",
		"localparam", "posedge", "negedge", "or", "and", "signed", "unsigned", "var", "const"
	};
	for (auto kw : keywords) {
		if (s == kw) {
			return false;
		}
	}
	return true;
}

bool parse_verilog_int_literal(std::string_view raw_rhs, uint64_t &out_val) noexcept
{
	std::string clean;
	clean.reserve(raw_rhs.size());
	for (char c : trim_sv(raw_rhs)) {
		if (c != '_' && c != ' ' && c != '\t') {
			clean.push_back(c);
		}
	}
	if (clean.empty()) {
		return false;
	}
	if (clean == "'0") {
		out_val = 0;
		return true;
	}

	int base = 10;
	std::string_view digits = clean;

	if (auto tick = clean.find('\''); tick != std::string::npos) {
		std::string_view after = std::string_view(clean).substr(tick + 1);
		if (!after.empty() && (after.front() == 's' || after.front() == 'S')) {
			after.remove_prefix(1);
		}
		if (after.empty()) {
			return false;
		}
		char bch = after.front();
		after.remove_prefix(1);
		if (bch == 'b' || bch == 'B') {
			base = 2;
		} else if (bch == 'h' || bch == 'H') {
			base = 16;
		} else if (bch == 'd' || bch == 'D') {
			base = 10;
		} else if (bch == 'o' || bch == 'O') {
			base = 8;
		} else {
			return false;
		}
		digits = after;
	} else if (clean.starts_with("0x") || clean.starts_with("0X")) {
		base = 16;
		digits = std::string_view(clean).substr(2);
	}

	if (digits.empty()) {
		return false;
	}
	for (char c : digits) {
		if (base == 2 && (c != '0' && c != '1')) return false;
		if (base == 8 && (c < '0' || c > '7')) return false;
		if (base == 10 && (c < '0' || c > '9')) return false;
		if (base == 16 && !std::isxdigit(static_cast<unsigned char>(c))) return false;
	}

	try {
		out_val = std::stoull(std::string(digits), nullptr, base);
		return true;
	} catch (...) {
		return false;
	}
}

std::map<std::string, std::string> parse_enum_body(std::string_view body)
{
	std::map<std::string, std::string> val_to_label;
	uint64_t next_val = 0;
	bool next_valid = true;

	size_t pos = 0;
	while (pos <= body.size()) {
		size_t comma = body.find(',', pos);
		std::string_view item = (comma == std::string_view::npos)
			? body.substr(pos)
			: body.substr(pos, comma - pos);
		pos = (comma == std::string_view::npos) ? body.size() + 1 : comma + 1;

		item = trim_sv(item);
		if (item.empty()) {
			continue;
		}

		auto eq = item.find('=');
		if (eq == std::string_view::npos) {
			if (is_valid_sv_identifier(item) && next_valid) {
				val_to_label[std::format("0x{:x}", next_val)] = std::string(item);
				++next_val;
			} else {
				next_valid = false;
			}
		} else {
			std::string_view name = trim_sv(item.substr(0, eq));
			std::string_view rhs = trim_sv(item.substr(eq + 1));
			uint64_t parsed = 0;
			if (is_valid_sv_identifier(name) && parse_verilog_int_literal(rhs, parsed)) {
				val_to_label[std::format("0x{:x}", parsed)] = std::string(name);
				next_val = parsed + 1;
				next_valid = true;
			} else {
				next_valid = false;
			}
		}
	}

	return val_to_label;
}

std::vector<std::string> parse_declarator_list(std::string_view decl_text, bool in_port_list)
{
	std::vector<std::string> names;
	size_t pos = 0;
	bool first_item = true;

	while (pos < decl_text.size()) {
		int paren_depth = 0;
		size_t comma = std::string_view::npos;
		for (size_t i = pos; i < decl_text.size(); ++i) {
			char c = decl_text[i];
			if (c == '(' || c == '{' || c == '[') {
				++paren_depth;
			} else if (c == ')' || c == '}' || c == ']') {
				if (paren_depth > 0) --paren_depth;
			} else if (c == ',' && paren_depth == 0) {
				comma = i;
				break;
			}
		}

		std::string_view item = (comma == std::string_view::npos)
			? decl_text.substr(pos)
			: decl_text.substr(pos, comma - pos);
		pos = (comma == std::string_view::npos) ? decl_text.size() : comma + 1;

		item = trim_sv(item);
		if (item.empty()) {
			continue;
		}

		if (auto eq = item.find('='); eq != std::string_view::npos) {
			item = trim_sv(item.substr(0, eq));
		}
		while (item.starts_with('[')) {
			auto close_br = item.find(']');
			if (close_br == std::string_view::npos) break;
			item = trim_sv(item.substr(close_br + 1));
		}
		if (auto br = item.find('['); br != std::string_view::npos) {
			item = trim_sv(item.substr(0, br));
		}

		if (in_port_list && !first_item) {
			// In ANSI port lists (e.g. "output state_t s1, input logic clk"), a comma may start a new typed port
			if (!is_valid_sv_identifier(item)) {
				break;
			}
		}
		first_item = false;

		if (is_valid_sv_identifier(item)) {
			names.emplace_back(item);
		}
	}

	return names;
}

struct module_span {
	std::string name;
	size_t start_pos{0};
	size_t header_end_pos{0};
	size_t end_pos{0};
};

std::vector<module_span> find_module_spans(std::string_view clean)
{
	std::vector<module_span> spans;
	const char *base = clean.data();
	const char *start = base;
	const char *end = base + clean.size();

	while (start < end) {
		auto match = ctre::search<R"(\bmodule\s+(?:automatic\s+|static\s+)?([a-zA-Z_][a-zA-Z_0-9]*)\b)">(start, end);
		if (!match) {
			break;
		}
		std::string mod_name = match.get<1>().to_string();
		size_t mod_start = static_cast<size_t>(match.data() - base);
		size_t after_name = static_cast<size_t>((match.data() + match.size()) - base);

		auto end_match = ctre::search<R"(\bendmodule\b)">(base + after_name, end);
		size_t mod_end = end_match ? static_cast<size_t>((end_match.data() + end_match.size()) - base) : clean.size();

		// Find header semicolon ';'
		size_t semi = clean.find(';', after_name);
		size_t header_end = (semi != std::string_view::npos && semi < mod_end) ? semi : after_name;

		spans.push_back({std::move(mod_name), mod_start, header_end, mod_end});
		start = base + mod_end;
	}
	return spans;
}

} // namespace

std::map<std::string, std::map<std::string, std::string>> verilog_module_scanner::discover_enum_signal_labels(const std::filesystem::path &root)
{
	std::vector<std::string> files = find_synthesizable_files(root);
	auto tb_files = find_testbench_files(root);
	for (auto &tb : tb_files) {
		if (std::ranges::find(files, tb) == files.end()) {
			files.push_back(std::move(tb));
		}
	}
	// Also include SystemVerilog/Verilog header files (.svh, .vh) where package/shared typedef enums may reside
	std::error_code hdr_ec;
	if (std::filesystem::is_directory(root, hdr_ec)) {
		for (const auto &entry : std::filesystem::recursive_directory_iterator(
		         root, std::filesystem::directory_options::skip_permission_denied, hdr_ec)) {
			if (entry.is_regular_file(hdr_ec) && !is_ignored_file(entry.path())) {
				auto ext = entry.path().extension().string();
				if (ext == ".svh" || ext == ".vh") {
					std::string p_str = entry.path().string();
					if (std::ranges::find(files, p_str) == files.end()) {
						files.push_back(std::move(p_str));
					}
				}
			}
		}
	}
	if (files.empty()) {
		return {};
	}

	std::map<std::string, std::shared_ptr<const std::string>> cleaned_cache;
	auto get_clean = [&](const std::string &fpath, const mapped_file &mf) -> std::string_view {
		auto it = cleaned_cache.find(fpath);
		if (it != cleaned_cache.end()) {
			return *it->second;
		}
		auto [ins_it, _] = cleaned_cache.emplace(fpath, get_cached_stripped(fpath, mf));
		return *ins_it->second;
	};

	struct enum_signal_binding {
		std::string mod_name;
		std::string sig_name;
		std::map<std::string, std::string> labels;
	};

	// type_name -> (hex_val -> label)
	std::map<std::string, std::map<std::string, std::string>> enum_types;
	std::vector<enum_signal_binding> bindings;

	// Pass 1: Use mapped_file + ::memmem("enum") fast-path to locate enum declarations
	for (const auto &fpath : files) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf || !mf->is_open()) {
			continue;
		}
		std::string_view raw_sv = mf->string_view();
		if (raw_sv.size() < 4 || ::memmem(raw_sv.data(), raw_sv.size(), "enum", 4) == nullptr) {
			continue;
		}

		std::string_view clean = get_clean(fpath, *mf);
		auto mod_spans = find_module_spans(clean);
		auto enclosing_mod = [&](size_t pos) -> std::string {
			for (const auto &ms : mod_spans) {
				if (pos >= ms.start_pos && pos < ms.end_pos) {
					return ms.name;
				}
			}
			return "";
		};

		const char *base = clean.data();
		const char *cur = base;
		const char *end = base + clean.size();

		while (cur < end) {
			auto match = ctre::search<R"(\benum\b)">(cur, end);
			if (!match) {
				break;
			}
			size_t enum_pos = static_cast<size_t>(match.data() - base);
			size_t after_enum = static_cast<size_t>((match.data() + match.size()) - base);

			// Check if preceded by 'typedef'
			bool is_typedef = false;
			size_t prev = enum_pos;
			while (prev > 0 && (clean[prev - 1] == ' ' || clean[prev - 1] == '\t' || clean[prev - 1] == '\r' || clean[prev - 1] == '\n')) {
				--prev;
			}
			if (prev >= 7 && clean.substr(prev - 7, 7) == "typedef" && (prev == 7 || !is_sv_ident_char(clean[prev - 8]))) {
				is_typedef = true;
			}

			size_t open_brace = clean.find('{', after_enum);
			size_t semi_before = clean.find(';', after_enum);
			if (open_brace == std::string_view::npos || (semi_before != std::string_view::npos && semi_before < open_brace)) {
				cur = base + after_enum;
				continue;
			}
			size_t close_brace = clean.find('}', open_brace + 1);
			if (close_brace == std::string_view::npos) {
				break;
			}
			size_t semi_after = clean.find(';', close_brace + 1);
			if (semi_after == std::string_view::npos) {
				break;
			}

			std::string_view body = clean.substr(open_brace + 1, close_brace - open_brace - 1);
			std::string_view tail = trim_sv(clean.substr(close_brace + 1, semi_after - close_brace - 1));
			auto val_map = parse_enum_body(body);

			if (!val_map.empty() && !tail.empty()) {
				if (is_typedef) {
					if (is_valid_sv_identifier(tail)) {
						enum_types[std::string(tail)] = std::move(val_map);
					}
				} else {
					std::string mod = enclosing_mod(enum_pos);
					for (auto &sig : parse_declarator_list(tail, false)) {
						bindings.push_back({mod, std::move(sig), val_map});
					}
				}
			}

			cur = base + semi_after + 1;
		}
	}

	if (enum_types.empty() && bindings.empty()) {
		return {};
	}

	// Pass 2: Find signal declarations using discovered typedef enum types (filtered via ::memmem)
	if (!enum_types.empty()) {
		for (const auto &fpath : files) {
			std::string err;
			auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
			if (!mf || !mf->is_open()) {
				continue;
			}
			std::string_view raw_sv = mf->string_view();

			bool has_any_type = false;
			for (const auto &[tname, _] : enum_types) {
				if (raw_sv.size() >= tname.size() && ::memmem(raw_sv.data(), raw_sv.size(), tname.data(), tname.size()) != nullptr) {
					has_any_type = true;
					break;
				}
			}
			if (!has_any_type) {
				continue;
			}

			std::string_view clean = get_clean(fpath, *mf);
			auto mod_spans = find_module_spans(clean);

			for (const auto &[tname, val_map] : enum_types) {
				size_t search_pos = 0;
				while (search_pos < clean.size()) {
					size_t hit = clean.find(tname, search_pos);
					if (hit == std::string_view::npos) {
						break;
					}
					size_t after_hit = hit + tname.size();
					search_pos = after_hit;

					// Verify identifier word boundaries
					if ((hit > 0 && is_sv_ident_char(clean[hit - 1])) ||
					    (after_hit < clean.size() && is_sv_ident_char(clean[after_hit]))) {
						continue;
					}

					// Check preceding non-whitespace character to skip `typedef enum { ... } state_t;`
					size_t prev = hit;
					while (prev > 0 && (clean[prev - 1] == ' ' || clean[prev - 1] == '\t' || clean[prev - 1] == '\r' || clean[prev - 1] == '\n')) {
						--prev;
					}
					if (prev > 0 && (clean[prev - 1] == '}' || clean[prev - 1] == '.' ||
					                 (clean[prev - 1] == ':' && (prev < 2 || clean[prev - 2] != ':')))) {
						continue;
					}

					// Skip casts like `state_t'(...)`
					size_t next = after_hit;
					while (next < clean.size() && (clean[next] == ' ' || clean[next] == '\t' || clean[next] == '\r' || clean[next] == '\n')) {
						++next;
					}
					if (next >= clean.size() || clean[next] == '\'' || clean[next] == ';' || clean[next] == '(' || clean[next] == ')') {
						continue;
					}

					std::string mod_name;
					bool in_port_list = false;
					for (const auto &ms : mod_spans) {
						if (hit >= ms.start_pos && hit < ms.end_pos) {
							mod_name = ms.name;
							in_port_list = (hit < ms.header_end_pos);
							break;
						}
					}

					size_t decl_end = clean.find(';', next);
					if (in_port_list) {
						size_t close_paren = clean.find(')', next);
						if (close_paren != std::string_view::npos && (decl_end == std::string_view::npos || close_paren < decl_end)) {
							decl_end = close_paren;
						}
					}
					if (decl_end == std::string_view::npos) {
						continue;
					}

					std::string_view decl_text = clean.substr(next, decl_end - next);
					for (auto &sig : parse_declarator_list(decl_text, in_port_list)) {
						bindings.push_back({mod_name, std::move(sig), val_map});
					}
					search_pos = decl_end + 1;
				}
			}
		}
	}

	if (bindings.empty()) {
		return {};
	}

	// Pass 3: Resolve module instance names (e.g. `sequencer_mod sequencer(` -> `sequencer`) using ::memmem
	std::set<std::string> target_mods;
	for (const auto &b : bindings) {
		if (!b.mod_name.empty()) {
			target_mods.insert(b.mod_name);
		}
	}

	std::map<std::string, std::set<std::string>> mod_instances;
	if (!target_mods.empty()) {
		for (const auto &fpath : files) {
			std::string err;
			auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
			if (!mf || !mf->is_open()) {
				continue;
			}
			std::string_view raw_sv = mf->string_view();

			bool has_any_mod = false;
			for (const auto &mname : target_mods) {
				if (raw_sv.size() >= mname.size() && ::memmem(raw_sv.data(), raw_sv.size(), mname.data(), mname.size()) != nullptr) {
					has_any_mod = true;
					break;
				}
			}
			if (!has_any_mod) {
				continue;
			}

			std::string_view clean = get_clean(fpath, *mf);
			const char *start = clean.data();
			const char *end = clean.data() + clean.size();

			while (start < end) {
				auto match = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s+([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(start, end);
				if (!match) {
					break;
				}
				std::string mod_type = match.get<1>().to_string();
				std::string inst_name = match.get<2>().to_string();
				if (target_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
					mod_instances[mod_type].insert(inst_name);
				}
				start = match.data() + match.size();
			}

			start = clean.data();
			while (start < end) {
				auto match = ctre::search<R"re(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*#\s*\([^;]*?\)\s*([a-zA-Z_][a-zA-Z_0-9]*)\s*\()re">(start, end);
				if (!match) {
					break;
				}
				std::string mod_type = match.get<1>().to_string();
				std::string inst_name = match.get<2>().to_string();
				if (target_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
					mod_instances[mod_type].insert(inst_name);
				}
				start = match.data() + match.size();
			}
		}
	}

	// Build final signal pattern -> label map
	std::map<std::string, std::map<std::string, std::string>> result;
	std::map<std::string, std::map<std::string, std::string>> bare_sig_map;
	std::set<std::string> conflicting_bare_sigs;

	for (const auto &b : bindings) {
		if (!b.mod_name.empty()) {
			result[std::format("*{}.{}", b.mod_name, b.sig_name)] = b.labels;
			for (const auto &inst : mod_instances[b.mod_name]) {
				result[std::format("*{}.{}", inst, b.sig_name)] = b.labels;
			}
		}
		auto it = bare_sig_map.find(b.sig_name);
		if (it == bare_sig_map.end()) {
			bare_sig_map[b.sig_name] = b.labels;
		} else if (it->second != b.labels) {
			conflicting_bare_sigs.insert(b.sig_name);
		}
	}

	for (auto &[sig_name, labels] : bare_sig_map) {
		if (!conflicting_bare_sigs.contains(sig_name)) {
			result[sig_name] = std::move(labels);
		}
	}

	return result;
}

namespace
{

std::vector<discovered_instantiation> extract_instantiated_mods_from_text(std::string_view raw_text,
                                                             const std::set<std::string> &known_mods,
                                                             std::string_view self_mod,
                                                             bool prefer_dut_instance = false)
{
	// Blank out string literals ("...") so text inside $display("...") cannot match module instantiations
	std::string scrubbed(raw_text);
	bool in_str = false;
	for (size_t i = 0; i < scrubbed.size(); ++i) {
		char c = scrubbed[i];
		if (in_str) {
			if (c == '\\' && i + 1 < scrubbed.size()) {
				scrubbed[i] = ' ';
				scrubbed[++i] = ' ';
				continue;
			}
			if (c == '"') {
				in_str = false;
			} else if (c != '\n') {
				scrubbed[i] = ' ';
			}
		} else if (c == '"') {
			in_str = true;
		}
	}
	std::string_view text(scrubbed);

	auto is_dut_inst_name = [](std::string_view inst) -> bool {
		return inst == "dut" || inst == "uut" || inst == "u_dut" || inst == "i_dut" ||
		       inst == "DUT" || inst == "UUT" ||
		       inst.starts_with("dut_") || inst.starts_with("uut_");
	};

	struct hit_entry {
		size_t offset;
		std::string mod_type;
		std::string inst_name;
		bool is_dut;
	};
	std::vector<hit_entry> hits;

	const char *base = text.data();
	const char *start = base;
	const char *end = base + text.size();

	while (start < end) {
		auto match = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s+([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(start, end);
		if (!match) {
			break;
		}
		std::string mod_type = match.get<1>().to_string();
		std::string inst_name = match.get<2>().to_string();
		if (mod_type != self_mod && known_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
			bool is_dut = is_dut_inst_name(inst_name);
			hits.push_back({static_cast<size_t>(match.data() - base), std::move(mod_type), std::move(inst_name), is_dut});
		}
		start = match.data() + match.size();
	}

	start = base;
	while (start < end) {
		auto match = ctre::search<R"re(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*#\s*\([^;]*?\)\s*([a-zA-Z_][a-zA-Z_0-9]*)\s*\()re">(start, end);
		if (!match) {
			break;
		}
		std::string mod_type = match.get<1>().to_string();
		std::string inst_name = match.get<2>().to_string();
		if (mod_type != self_mod && known_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
			bool is_dut = is_dut_inst_name(inst_name);
			hits.push_back({static_cast<size_t>(match.data() - base), std::move(mod_type), std::move(inst_name), is_dut});
		}
		start = match.data() + match.size();
	}

	std::sort(hits.begin(), hits.end(), [](const hit_entry &a, const hit_entry &b) {
		return a.offset < b.offset;
	});

	bool has_explicit_dut = false;
	if (prefer_dut_instance) {
		for (const auto &h : hits) {
			if (h.is_dut) {
				has_explicit_dut = true;
				break;
			}
		}
	}

	std::vector<discovered_instantiation> ordered;
	std::set<std::pair<std::string, std::string>> seen;
	for (auto &h : hits) {
		if (has_explicit_dut && !h.is_dut) {
			continue;
		}
		if (seen.emplace(h.mod_type, h.inst_name).second) {
			ordered.push_back({std::move(h.mod_type), std::move(h.inst_name)});
		}
	}
	return ordered;
}

} // namespace

std::vector<discovered_instantiation> verilog_module_scanner::discover_instantiations(const std::filesystem::path &source_file,
                                                                                      std::span<const std::string> all_rtl_sources,
                                                                                      bool include_all_instantiations)
{
	auto all_mods = discover_modules_in_files(all_rtl_sources);
	std::set<std::string> known_mods;
	for (const auto &m : all_mods) {
		known_mods.insert(m.module_name);
	}
	if (known_mods.empty()) {
		return {};
	}

	std::string err;
	auto mf = mapped_file::get_cached(source_file.string(), err, /*populate=*/false);
	if (!mf || !mf->is_open()) {
		return {};
	}
	std::string_view raw_sv = mf->string_view();
	bool any_hit = false;
	for (const auto &mname : known_mods) {
		if (raw_sv.size() >= mname.size() && ::memmem(raw_sv.data(), raw_sv.size(), mname.data(), mname.size()) != nullptr) {
			any_hit = true;
			break;
		}
	}
	if (!any_hit) {
		return {};
	}

	const bool prefer_dut = !include_all_instantiations && is_testbench_file(source_file);
	auto clean_ptr = get_cached_stripped(source_file.string(), *mf);
	const std::string &clean = *clean_ptr;
	auto spans = find_module_spans(clean);
	if (spans.empty()) {
		auto hits = extract_instantiated_mods_from_text(clean, known_mods, "", prefer_dut);
		return hits;
	}

	std::vector<discovered_instantiation> result;
	std::set<std::pair<std::string, std::string>> seen;
	for (const auto &ms : spans) {
		std::string_view body = std::string_view(clean).substr(ms.header_end_pos, ms.end_pos - ms.header_end_pos);
		for (auto &sub : extract_instantiated_mods_from_text(body, known_mods, ms.name, prefer_dut)) {
			if (seen.emplace(sub.module_name, sub.instance_name).second) {
				result.push_back(std::move(sub));
			}
		}
	}
	return result;
}

std::vector<std::string> verilog_module_scanner::discover_instantiated_modules(const std::filesystem::path &source_file,
                                                                               std::span<const std::string> all_rtl_sources,
                                                                               bool include_all_instantiations)
{
	std::vector<std::string> result;
	std::set<std::string> seen;
	for (auto &inst : discover_instantiations(source_file, all_rtl_sources, include_all_instantiations)) {
		if (seen.insert(inst.module_name).second) {
			result.push_back(std::move(inst.module_name));
		}
	}
	return result;
}

std::vector<std::string> verilog_module_scanner::discover_submodule_hierarchy(std::string_view root_module,
                                                                              std::span<const std::string> all_rtl_sources)
{
	if (root_module.empty()) {
		return {};
	}

	auto all_mods = discover_modules_in_files(all_rtl_sources);
	std::set<std::string> known_mods;
	for (const auto &m : all_mods) {
		known_mods.insert(m.module_name);
	}
	known_mods.insert(std::string(root_module));

	// Build adjacency map: parent_module -> ordered child_modules
	std::map<std::string, std::vector<std::string>> children_map;
	for (const auto &fpath : all_rtl_sources) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf || !mf->is_open()) {
			continue;
		}
		auto clean_ptr = get_cached_stripped(fpath, *mf);
		const std::string &clean = *clean_ptr;
		auto spans = find_module_spans(clean);
		for (const auto &ms : spans) {
			std::string_view body = std::string_view(clean).substr(ms.header_end_pos, ms.end_pos - ms.header_end_pos);
			auto subs = extract_instantiated_mods_from_text(body, known_mods, ms.name);
			auto &vec = children_map[ms.name];
			for (auto &s : subs) {
				if (std::find(vec.begin(), vec.end(), s.module_name) == vec.end()) {
					vec.push_back(std::move(s.module_name));
				}
			}
		}
	}

	std::vector<std::string> post_order;
	std::set<std::string> visited;
	auto dfs = [&](auto &self, const std::string &mod) -> void {
		if (!visited.insert(mod).second) {
			return;
		}
		auto it = children_map.find(mod);
		if (it != children_map.end()) {
			for (const auto &child : it->second) {
				self(self, child);
			}
		}
		post_order.push_back(mod);
	};

	dfs(dfs, std::string(root_module));
	return post_order;
}

namespace
{

struct file_package_info {
	std::vector<std::string> declared_packages;
	std::vector<std::string> imported_packages;
};

file_package_info inspect_file_packages(std::string_view fpath)
{
	file_package_info info;
	std::string err;
	auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
	if (!mf) {
		return info;
	}
	auto clean = get_cached_stripped(fpath, *mf);
	if (!clean || clean->empty()) {
		return info;
	}

	// Fast pre-check: skip regex scanning when neither `package` nor `import` appears.
	if (clean->find("package") != std::string::npos) {
		const char *start = clean->data();
		const char *end = clean->data() + clean->size();
		while (start < end) {
			auto match = ctre::search<R"(\bpackage\s+(?:automatic\s+|static\s+)?([a-zA-Z_][a-zA-Z_0-9]*)\b)">(start, end);
			if (!match) {
				break;
			}
			std::string pkg_name = match.get<1>().to_string();
			if (pkg_name != "endpackage") {
				info.declared_packages.push_back(std::move(pkg_name));
			}
			start = match.data() + match.size();
		}
	}

	if (!info.declared_packages.empty() && clean->find("import") != std::string::npos) {
		const char *start = clean->data();
		const char *end = clean->data() + clean->size();
		while (start < end) {
			auto match = ctre::search<R"(\bimport\s+([a-zA-Z_][a-zA-Z_0-9]*)\s*::)">(start, end);
			if (!match) {
				break;
			}
			info.imported_packages.push_back(match.get<1>().to_string());
			start = match.data() + match.size();
		}
	}

	return info;
}

} // namespace

void verilog_module_scanner::order_sources_packages_first(std::vector<std::string> &files)
{
	if (files.size() <= 1) {
		return;
	}

	std::vector<std::string> pkg_files;
	std::vector<std::string> other_files;
	std::map<std::string, size_t> pkg_name_to_idx;
	std::vector<std::vector<std::string>> pkg_imports;

	for (const auto &f : files) {
		file_package_info pinfo = inspect_file_packages(f);
		std::string fname = std::filesystem::path(f).filename().string();
		const bool looks_like_pkg_name =
		    fname.ends_with("_pkg.sv") || fname.ends_with("_pkg.v") || fname.ends_with(".svh") || fname.ends_with(".vh");
		if (!pinfo.declared_packages.empty() || looks_like_pkg_name) {
			size_t idx = pkg_files.size();
			pkg_files.push_back(f);
			for (const auto &pname : pinfo.declared_packages) {
				pkg_name_to_idx.try_emplace(pname, idx);
			}
			pkg_imports.push_back(std::move(pinfo.imported_packages));
		} else {
			other_files.push_back(f);
		}
	}

	if (pkg_files.empty()) {
		return;
	}

	// Topologically sort package files so imported packages appear before importers,
	// breaking ties by original (sorted) index for determinism.
	const size_t n = pkg_files.size();
	std::vector<std::set<size_t>> adj(n);
	std::vector<size_t> indeg(n, 0);
	for (size_t i = 0; i < n; ++i) {
		for (const auto &imp : pkg_imports[i]) {
			auto it = pkg_name_to_idx.find(imp);
			if (it != pkg_name_to_idx.end() && it->second != i) {
				if (adj[it->second].insert(i).second) {
					++indeg[i];
				}
			}
		}
	}

	std::set<size_t> ready;
	for (size_t i = 0; i < n; ++i) {
		if (indeg[i] == 0) {
			ready.insert(i);
		}
	}

	std::vector<std::string> ordered;
	ordered.reserve(files.size());
	std::vector<bool> emitted(n, false);
	while (!ready.empty()) {
		size_t cur = *ready.begin();
		ready.erase(ready.begin());
		emitted[cur] = true;
		ordered.push_back(std::move(pkg_files[cur]));
		for (size_t nxt : adj[cur]) {
			if (indeg[nxt] > 0 && --indeg[nxt] == 0) {
				ready.insert(nxt);
			}
		}
	}
	// If any cycle exists among packages, append remaining package files deterministically.
	for (size_t i = 0; i < n; ++i) {
		if (!emitted[i]) {
			ordered.push_back(std::move(pkg_files[i]));
		}
	}
	for (auto &f : other_files) {
		ordered.push_back(std::move(f));
	}
	files = std::move(ordered);
}

std::vector<std::string> verilog_module_scanner::collect_hierarchy_sources(
    std::string_view root_module,
    std::span<const std::string> all_rtl_sources,
    std::span<const discovered_module> discovered_mods)
{
	std::vector<std::string> hier = discover_submodule_hierarchy(root_module, all_rtl_sources);
	std::set<std::string> needed_mods(hier.begin(), hier.end());
	if (!root_module.empty()) {
		needed_mods.insert(std::string(root_module));
	}

	std::set<std::string> files_with_any_module;
	std::set<std::string> files_with_needed_module;
	for (const auto &dm : discovered_mods) {
		files_with_any_module.insert(dm.source_file);
		if (needed_mods.contains(dm.module_name)) {
			files_with_needed_module.insert(dm.source_file);
		}
	}

	// If the requested root module was not found in discovered_mods, return empty so callers
	// (such as git_equiv) can distinguish "module not found" from a valid hierarchy.
	if (files_with_needed_module.empty()) {
		return {};
	}

	std::vector<std::string> result;
	std::set<std::string> seen;
	for (const auto &src : all_rtl_sources) {
		const bool is_needed_mod_file = files_with_needed_module.contains(src);
		const bool is_moduleless_file = !files_with_any_module.contains(src);
		const bool has_pkg = !is_needed_mod_file && !is_moduleless_file && !inspect_file_packages(src).declared_packages.empty();
		if ((is_needed_mod_file || is_moduleless_file || has_pkg) && seen.insert(src).second) {
			result.push_back(src);
		}
	}

	order_sources_packages_first(result);
	return result;
}

std::vector<module_port_info> verilog_module_scanner::extract_module_ports(std::string_view module_name,
                                                                           std::span<const std::string> all_rtl_sources)
{
	if (module_name.empty()) {
		return {};
	}

	auto tokenize_sv = [](std::string_view clean_sv) -> std::vector<std::string> {
		std::vector<std::string> toks;
		size_t i = 0;
		const size_t n = clean_sv.size();
		while (i < n) {
			char c = clean_sv[i];
			if (c == '"') {
				++i;
				while (i < n) {
					if (clean_sv[i] == '\\' && i + 1 < n) {
						i += 2;
						continue;
					}
					if (clean_sv[i] == '"') {
						++i;
						break;
					}
					++i;
				}
				continue;
			}
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {
				size_t start = i++;
				while (i < n) {
					char cc = clean_sv[i];
					if ((cc >= 'a' && cc <= 'z') || (cc >= 'A' && cc <= 'Z') ||
					    (cc >= '0' && cc <= '9') || cc == '_' || cc == '$') {
						++i;
					} else {
						break;
					}
				}
				toks.emplace_back(clean_sv.substr(start, i - start));
			} else if (c == '(' || c == ')' || c == '[' || c == ']' || c == '#' || c == ',' || c == ';' || c == '=') {
				toks.emplace_back(1, c);
				++i;
			} else {
				++i;
			}
		}
		return toks;
	};

	for (const auto &fpath : all_rtl_sources) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf || !mf->is_open()) {
			continue;
		}
		std::string_view raw_sv = mf->string_view();
		if (raw_sv.size() < module_name.size() ||
		    ::memmem(raw_sv.data(), raw_sv.size(), module_name.data(), module_name.size()) == nullptr) {
			continue;
		}

		auto clean_ptr = get_cached_stripped(fpath, *mf);
		const std::string &clean = *clean_ptr;
		auto toks = tokenize_sv(clean);
		for (size_t i = 0; i + 1 < toks.size(); ++i) {
			if (toks[i] != "module") {
				continue;
			}
			size_t name_idx = i + 1;
			if (name_idx < toks.size() && (toks[name_idx] == "automatic" || toks[name_idx] == "static")) {
				++name_idx;
			}
			if (name_idx >= toks.size() || toks[name_idx] != module_name) {
				continue;
			}

			size_t idx = name_idx + 1;
			// Skip optional #( ... ) parameter list
			if (idx + 1 < toks.size() && toks[idx] == "#" && toks[idx + 1] == "(") {
				idx += 2;
				int pdepth = 1;
				while (idx < toks.size() && pdepth > 0) {
					if (toks[idx] == "(") ++pdepth;
					else if (toks[idx] == ")") --pdepth;
					++idx;
				}
			}

			// Match port list ( ... )
			size_t port_open = std::string::npos;
			size_t port_close = std::string::npos;
			if (idx < toks.size() && toks[idx] == "(") {
				port_open = idx++;
				int pdepth = 1;
				while (idx < toks.size() && pdepth > 0) {
					if (toks[idx] == "(") ++pdepth;
					else if (toks[idx] == ")") {
						--pdepth;
						if (pdepth == 0) {
							port_close = idx;
						}
					}
					++idx;
				}
			}

			bool is_ansi = false;
			if (port_open != std::string::npos && port_close != std::string::npos) {
				for (size_t k = port_open + 1; k < port_close; ++k) {
					if (toks[k] == "input" || toks[k] == "output" || toks[k] == "inout") {
						is_ansi = true;
						break;
					}
				}
			}

			std::vector<module_port_info> ports;
			std::set<std::string> seen_ports;
			auto try_extract_port = [&](size_t &k, const std::string &dir) {
				if (dir.empty() || !is_valid_sv_identifier(toks[k])) {
					return;
				}
				const std::string &cand = toks[k];
				size_t next_k = k + 1;
				while (next_k < toks.size() && toks[next_k] == "[") {
					int bdepth = 1;
					++next_k;
					while (next_k < toks.size() && bdepth > 0) {
						if (toks[next_k] == "[") ++bdepth;
						else if (toks[next_k] == "]") --bdepth;
						++next_k;
					}
				}
				if (next_k < toks.size()) {
					const std::string &nt = toks[next_k];
					if (nt == "," || nt == ")" || nt == ";" || nt == "=") {
						if (seen_ports.insert(cand).second) {
							ports.push_back({cand, dir});
						}
						if (nt == "=") {
							// Skip default value expression until ',' or ')' or ';' at depth 0
							int pd = 0;
							int bd = 0;
							size_t skip_k = next_k + 1;
							while (skip_k < toks.size()) {
								if (toks[skip_k] == "(") ++pd;
								else if (toks[skip_k] == ")") {
									if (pd == 0) break;
									--pd;
								} else if (toks[skip_k] == "[") ++bd;
								else if (toks[skip_k] == "]") --bd;
								else if (pd == 0 && bd == 0 && (toks[skip_k] == "," || toks[skip_k] == ";")) {
									break;
								}
								++skip_k;
							}
							k = skip_k - 1;
						}
					}
				}
			};

			if (is_ansi && port_open != std::string::npos && port_close != std::string::npos) {
				std::string current_dir;
				int pdepth = 0;
				int bdepth = 0;
				for (size_t k = port_open + 1; k < port_close; ++k) {
					if (toks[k] == "(") ++pdepth;
					else if (toks[k] == ")") --pdepth;
					else if (toks[k] == "[") ++bdepth;
					else if (toks[k] == "]") --bdepth;
					else if (pdepth == 0 && bdepth == 0) {
						if (toks[k] == "input" || toks[k] == "output" || toks[k] == "inout") {
							current_dir = toks[k];
						} else {
							try_extract_port(k, current_dir);
						}
					}
				}
			} else {
				std::string current_dir;
				bool in_port_decl = false;
				int pdepth = 0;
				int bdepth = 0;
				for (size_t k = idx; k < toks.size() && toks[k] != "endmodule"; ++k) {
					if (toks[k] == "input" || toks[k] == "output" || toks[k] == "inout") {
						in_port_decl = true;
						current_dir = toks[k];
						pdepth = 0;
						bdepth = 0;
						continue;
					}
					if (!in_port_decl) {
						continue;
					}
					if (toks[k] == ";") {
						in_port_decl = false;
						continue;
					}
					if (toks[k] == "(") ++pdepth;
					else if (toks[k] == ")") --pdepth;
					else if (toks[k] == "[") ++bdepth;
					else if (toks[k] == "]") --bdepth;
					else if (pdepth == 0 && bdepth == 0) {
						try_extract_port(k, current_dir);
					}
				}
			}

			return ports;
		}
	}

	return {};
}

std::optional<resolved_vcd_instance> verilog_module_scanner::resolve_vcd_instance_scope(
	const vcd_parser &parser,
	std::string_view requested_instance,
	const std::filesystem::path &project_root)
{
	std::string_view req_sv = trim_sv(requested_instance);
	if (req_sv.empty()) {
		return std::nullopt;
	}
	std::string req(req_sv);

	// Collect all unique VCD scopes in declaration order (including ancestor prefixes)
	std::vector<std::string> vcd_scopes;
	std::set<std::string> seen_scopes;
	std::map<std::string, std::set<std::string>> scope_signals;
	auto add_scope_with_ancestors = [&](std::string_view sc) {
		if (sc.empty()) {
			return;
		}
		size_t pos = 0;
		while (pos < sc.size()) {
			size_t dot = sc.find('.', pos);
			std::string prefix(sc.substr(0, dot == std::string_view::npos ? sc.size() : dot));
			if (seen_scopes.insert(prefix).second) {
				vcd_scopes.push_back(std::move(prefix));
			}
			if (dot == std::string_view::npos) {
				break;
			}
			pos = dot + 1;
		}
	};
	for (const auto &sig : parser.get_signals()) {
		add_scope_with_ancestors(sig.scope);
		if (!sig.scope.empty()) {
			scope_signals[sig.scope].insert(sig.short_name);
		}
	}
	if (vcd_scopes.empty()) {
		return std::nullopt;
	}

	std::filesystem::path root = project_root.empty() ? std::filesystem::path(".") : project_root;
	auto rtl_files = find_synthesizable_files(root);
	auto tb_files = find_testbench_files(root);
	std::vector<std::string> all_files = rtl_files;
	for (const auto &tb : tb_files) {
		if (std::ranges::find(all_files, tb) == all_files.end()) {
			all_files.push_back(tb);
		}
	}

	auto all_mods = discover_modules_in_files(all_files);
	std::set<std::string> known_mods;
	for (const auto &m : all_mods) {
		known_mods.insert(m.module_name);
	}

	// Build (parent_mod, inst_name) -> child_mod_type and inst_name -> child_mod_type maps
	std::map<std::pair<std::string, std::string>, std::string> scoped_inst_to_mod;
	std::map<std::string, std::string> inst_to_mod;
	for (const auto &fpath : all_files) {
		std::string err;
		auto mf = mapped_file::get_cached(fpath, err, /*populate=*/false);
		if (!mf || !mf->is_open()) {
			continue;
		}
		auto clean_ptr = get_cached_stripped(fpath, *mf);
		const std::string &clean = *clean_ptr;
		auto spans = find_module_spans(clean);
		for (const auto &ms : spans) {
			std::string_view body = std::string_view(clean).substr(ms.header_end_pos, ms.end_pos - ms.header_end_pos);
			const char *base = body.data();
			const char *start = base;
			const char *end = base + body.size();
			while (start < end) {
				auto match = ctre::search<R"(\b([a-zA-Z_][a-zA-Z_0-9]*)\s+([a-zA-Z_][a-zA-Z_0-9]*)\s*\()">(start, end);
				if (!match) {
					break;
				}
				std::string mod_type = match.get<1>().to_string();
				std::string inst_name = match.get<2>().to_string();
				if (mod_type != ms.name && known_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
					scoped_inst_to_mod.try_emplace({ms.name, inst_name}, mod_type);
					inst_to_mod.try_emplace(inst_name, mod_type);
				}
				start = match.data() + match.size();
			}
			start = base;
			while (start < end) {
				auto match = ctre::search<R"re(\b([a-zA-Z_][a-zA-Z_0-9]*)\s*#\s*\([^;]*?\)\s*([a-zA-Z_][a-zA-Z_0-9]*)\s*\()re">(start, end);
				if (!match) {
					break;
				}
				std::string mod_type = match.get<1>().to_string();
				std::string inst_name = match.get<2>().to_string();
				if (mod_type != ms.name && known_mods.contains(mod_type) && is_valid_sv_identifier(inst_name)) {
					scoped_inst_to_mod.try_emplace({ms.name, inst_name}, mod_type);
					inst_to_mod.try_emplace(inst_name, mod_type);
				}
				start = match.data() + match.size();
			}
		}
	}

	auto last_segment = [](std::string_view sc) -> std::string {
		auto pos = sc.rfind('.');
		return std::string(pos == std::string_view::npos ? sc : sc.substr(pos + 1));
	};

	// Infer module type for each VCD scope
	std::map<std::string, std::string> scope_to_mod;
	for (const auto &sc : vcd_scopes) {
		std::string cur_mod;
		size_t pos = 0;
		bool first = true;
		while (pos < sc.size()) {
			size_t dot = sc.find('.', pos);
			std::string seg(sc.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos));
			if (first) {
				first = false;
				if (known_mods.contains(seg)) {
					cur_mod = seg;
				} else if (auto it = inst_to_mod.find(seg); it != inst_to_mod.end()) {
					cur_mod = it->second;
				}
			} else {
				if (!cur_mod.empty()) {
					if (auto it = scoped_inst_to_mod.find({cur_mod, seg}); it != scoped_inst_to_mod.end()) {
						cur_mod = it->second;
					} else if (auto git = inst_to_mod.find(seg); git != inst_to_mod.end()) {
						cur_mod = git->second;
					} else if (known_mods.contains(seg)) {
						cur_mod = seg;
					} else {
						cur_mod.clear();
					}
				} else if (auto git = inst_to_mod.find(seg); git != inst_to_mod.end()) {
					cur_mod = git->second;
				} else if (known_mods.contains(seg)) {
					cur_mod = seg;
				}
			}
			if (dot == std::string_view::npos) {
				break;
			}
			pos = dot + 1;
		}
		if (cur_mod.empty() && !rtl_files.empty()) {
			std::string leaf_seg = last_segment(sc);
			std::string resolved = resolve_module_name(leaf_seg, "", rtl_files);
			if (resolved != leaf_seg || known_mods.contains(resolved)) {
				cur_mod = std::move(resolved);
			}
		}
		if (!cur_mod.empty()) {
			scope_to_mod[sc] = std::move(cur_mod);
		}
	}

	auto iequals = [](std::string_view a, std::string_view b) -> bool {
		if (a.size() != b.size()) return false;
		for (size_t i = 0; i < a.size(); ++i) {
			if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
				return false;
			}
		}
		return true;
	};

	std::vector<std::string> matched_scopes;

	// 1. Direct VCD instance scope match (exact or dot-suffix match, e.g. "alu" or "cpu8008.alu")
	std::string dot_req = "." + req;
	for (const auto &sc : vcd_scopes) {
		if (sc == req || sc.ends_with(dot_req)) {
			matched_scopes.push_back(sc);
		}
	}
	if (matched_scopes.empty()) {
		for (const auto &sc : vcd_scopes) {
			if (iequals(sc, req) || (sc.size() > dot_req.size() && iequals(std::string_view(sc).substr(sc.size() - dot_req.size()), dot_req))) {
				matched_scopes.push_back(sc);
			}
		}
	}

	// 2. RTL module name match (e.g. "register", "alu_mod", "alu8", or "sv/alu/alu.sv")
	std::string target_mod = resolve_module_name(req, "", rtl_files);
	if (matched_scopes.empty() && !target_mod.empty()) {
		for (const auto &sc : vcd_scopes) {
			auto it = scope_to_mod.find(sc);
			if (it != scope_to_mod.end() && (it->second == target_mod || iequals(it->second, target_mod))) {
				matched_scopes.push_back(sc);
			}
		}
		// Fallback when testbench is not on disk: match VCD scope whose signals contain the RTL module's ports
		if (matched_scopes.empty()) {
			auto cand_ports = extract_module_ports(target_mod, rtl_files);
			if (!cand_ports.empty()) {
				for (const auto &sc : vcd_scopes) {
					const auto &sigs = scope_signals[sc];
					if (sigs.empty()) continue;
					size_t matched_port_cnt = 0;
					for (const auto &p : cand_ports) {
						if (sigs.contains(p.name)) {
							++matched_port_cnt;
						}
					}
					if (matched_port_cnt == cand_ports.size() ||
					    (cand_ports.size() >= 2 && matched_port_cnt * 2 >= cand_ports.size())) {
						matched_scopes.push_back(sc);
						scope_to_mod[sc] = target_mod;
					}
				}
			}
		}
	}

	if (matched_scopes.empty()) {
		return std::nullopt;
	}

	resolved_vcd_instance result;
	result.scope = matched_scopes.front();
	if (matched_scopes.size() > 1) {
		result.other_scopes.assign(matched_scopes.begin() + 1, matched_scopes.end());
	}

	if (auto it = scope_to_mod.find(result.scope); it != scope_to_mod.end()) {
		result.module_name = it->second;
	} else if (!target_mod.empty()) {
		result.module_name = target_mod;
	}

	if (!result.module_name.empty()) {
		result.ports = extract_module_ports(result.module_name, rtl_files);
		if (result.ports.empty()) {
			result.ports = extract_module_ports(result.module_name, all_files);
		}
	}

	return result;
}

} // namespace verilog
