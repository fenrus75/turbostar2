#include "plugins/verilog/vcd_parser_cache.h"
#include "fs_utils.h"
#include "mapped_file.h"
#include "plugins/verilog/vcd_parser.h"
#include <format>
#include <set>

namespace verilog
{

vcd_parser_cache &vcd_parser_cache::get_instance()
{
	static vcd_parser_cache instance;
	return instance;
}

std::shared_ptr<const vcd_parser> vcd_parser_cache::get_or_parse(std::string_view safe_path, std::string &out_error)
{
	std::error_code ec;
	auto mtime = std::filesystem::last_write_time(safe_path, ec);
	if (ec) {
		out_error = std::format("Failed to stat VCD file '{}': {}", safe_path, ec.message());
		return nullptr;
	}

	auto file_size = std::filesystem::file_size(safe_path, ec);
	if (ec) {
		out_error = std::format("Failed to get size of VCD file '{}': {}", safe_path, ec.message());
		return nullptr;
	}

	// 1. Fast cache lookup under lock
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto it = entries_.begin(); it != entries_.end(); ++it) {
			if (it->path == safe_path) {
				if (it->mtime == mtime && it->file_size == file_size) {
					// Cache hit! Promote to front (MRU)
					auto entry = *it;
					if (it != entries_.begin()) {
						entries_.erase(it);
						entries_.insert(entries_.begin(), entry);
					}
					return entry.parser;
				}
				// Stale entry found for this path - erase it
				entries_.erase(it);
				break;
			}
		}
	}

	// 2. Cache miss: Parse file outside lock to avoid blocking other threads.
	// Open via mapped_file so compressed VCDs (.vcd.zst / .vcd.gz) work transparently.
	mapped_file mf;
	std::string map_err;
	if (!mf.open(safe_path, map_err, /*populate=*/true)) {
		out_error = std::format("Failed to open VCD file '{}': {}", safe_path, map_err);
		return nullptr;
	}
	auto new_parser = std::make_shared<vcd_parser>();
	if (!new_parser->parse_all_buffer(mf.string_view(), out_error, safe_path)) {
		return nullptr;
	}

	// 3. Insert newly parsed parser into cache under lock
	{
		std::lock_guard<std::mutex> lock(mutex_);
		// Re-check and remove any existing entry for this path
		for (auto it = entries_.begin(); it != entries_.end(); ++it) {
			if (it->path == safe_path) {
				entries_.erase(it);
				break;
			}
		}
		entries_.insert(entries_.begin(), {std::string(safe_path), mtime, file_size, new_parser});
		while (entries_.size() > max_entries) {
			entries_.pop_back();
		}
	}

	return new_parser;
}

void vcd_parser_cache::clear()
{
	std::lock_guard<std::mutex> lock(mutex_);
	entries_.clear();
	comment_only_mtimes_.clear();
}

void vcd_parser_cache::record_comment_only_edit(std::string_view safe_sv_path)
{
	std::error_code ec;
	auto canon = std::filesystem::weakly_canonical(safe_sv_path, ec);
	std::string key = ec ? std::string(safe_sv_path) : canon.string();
	ec.clear();
	auto mtime = std::filesystem::last_write_time(safe_sv_path, ec);
	if (ec) {
		return;
	}
	auto &inst = get_instance();
	std::lock_guard<std::mutex> lock(inst.mutex_);
	inst.comment_only_mtimes_[std::move(key)] = mtime;
}

size_t vcd_parser_cache::size() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return entries_.size();
}

std::string vcd_parser_cache::check_stale_rtl_warning(std::string_view safe_vcd_path, std::string_view display_vcd_path)
{
	if (safe_vcd_path.ends_with(".previous.vcd") || safe_vcd_path.ends_with(".lastpass.vcd")) {
		return "";
	}
	std::error_code ec;
	auto vcd_mtime = std::filesystem::last_write_time(safe_vcd_path, ec);
	if (ec) {
		return "";
	}

	std::filesystem::path vcd_p(safe_vcd_path);
	std::filesystem::path parent_dir = vcd_p.parent_path();
	if (parent_dir.empty()) {
		parent_dir = ".";
	}

	// Establish canonical project root boundary so parent_parent climbs never escape the workspace
	std::filesystem::path canon_proj;
	{
		std::string proj_str = fs_utils::get_project_dir();
		if (!proj_str.empty()) {
			std::error_code pec;
			canon_proj = std::filesystem::weakly_canonical(std::filesystem::path(proj_str), pec);
			if (pec) {
				canon_proj.clear();
			}
		}
	}

	std::set<std::filesystem::path> seen_roots;
	std::vector<std::filesystem::path> scan_dirs;
	auto try_add_root = [&](const std::filesystem::path &cand, bool enforce_project_bound) {
		std::error_code dec;
		if (!std::filesystem::is_directory(cand, dec) || dec) {
			return;
		}
		std::filesystem::path canon = std::filesystem::weakly_canonical(cand, dec);
		if (dec || canon.empty()) {
			return;
		}
		if (enforce_project_bound && !canon_proj.empty() && !fs_utils::is_path_within_root(canon, canon_proj)) {
			return;
		}
		// Skip if already covered by an existing root in scan_dirs (or identical)
		for (const auto &existing : seen_roots) {
			if (existing == canon) {
				return;
			}
		}
		seen_roots.insert(canon);
		scan_dirs.push_back(std::move(canon));
	};

	// If the VCD lives inside a dedicated output subdir (wave/, sim/, tb/, etc.) inside the project,
	// prefer scanning the enclosing parent directory (which already covers parent_dir and sibling sv/rtl/src)
	bool added_parent_parent = false;
	if (parent_dir.has_parent_path()) {
		auto parent_parent = parent_dir.parent_path();
		std::string pdir_name = parent_dir.filename().string();
		if (pdir_name == "wave" || pdir_name == "waves" || pdir_name == "sim" ||
		    pdir_name == "tb" || pdir_name == "testbench" || pdir_name == "vcd") {
			size_t before = scan_dirs.size();
			try_add_root(parent_parent, /*enforce_project_bound=*/true);
			added_parent_parent = (scan_dirs.size() > before);
		}
		if (!added_parent_parent) {
			for (const auto *sub : {"sv", "rtl", "src"}) {
				try_add_root(parent_parent / sub, /*enforce_project_bound=*/true);
			}
		}
	}
	if (!added_parent_parent) {
		// parent_dir is walked to depth <= 2, which already covers parent_dir/{sv,rtl,src}
		try_add_root(parent_dir, /*enforce_project_bound=*/false);
	}

	std::filesystem::file_time_type newest_mtime = vcd_mtime;
	std::string newest_rtl;

	for (const auto &dir : scan_dirs) {
		std::error_code iter_ec;
		std::filesystem::recursive_directory_iterator it(
			dir, std::filesystem::directory_options::skip_permission_denied, iter_ec);
		std::filesystem::recursive_directory_iterator end;
		while (!iter_ec && it != end) {
			std::error_code entry_ec;
			if (it.depth() > 2) {
				it.disable_recursion_pending();
			} else if (it->is_directory(entry_ec) && !entry_ec) {
				std::string dname = it->path().filename().string();
				if (dname.starts_with(".") || dname == "build" || dname == "subprojects") {
					it.disable_recursion_pending();
				}
			} else {
				entry_ec.clear();
				if (it->is_regular_file(entry_ec) && !entry_ec) {
					auto ext = it->path().extension().string();
					if (ext == ".sv" || ext == ".v") {
						auto f_mtime = it->last_write_time(entry_ec);
						if (!entry_ec && f_mtime > newest_mtime) {
							bool is_comment_only = false;
							{
								std::error_code cec;
								auto canon = std::filesystem::weakly_canonical(it->path(), cec);
								std::string key = cec ? it->path().string() : canon.string();
								auto &inst = get_instance();
								std::lock_guard<std::mutex> lock(inst.mutex_);
								auto mit = inst.comment_only_mtimes_.find(key);
								if (mit != inst.comment_only_mtimes_.end() && mit->second == f_mtime) {
									is_comment_only = true;
								}
							}
							if (!is_comment_only) {
								newest_mtime = f_mtime;
								newest_rtl = it->path().filename().string();
							}
						}
					}
				}
			}
			it.increment(iter_ec);
			if (iter_ec) {
				iter_ec.clear();
			}
		}
	}

	if (!newest_rtl.empty()) {
		std::string shown_vcd = display_vcd_path.empty() ? vcd_p.filename().string() : std::string(display_vcd_path);
		return std::format("> [!WARNING] Stale VCD: RTL source file `{}` was modified more recently than `{}`. Re-run simulation to update the waveform.\n\n",
		                   newest_rtl, shown_vcd);
	}
	return "";
}

} // namespace verilog
