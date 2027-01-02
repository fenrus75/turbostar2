#include "plugins/verilog/verilog_compile_tool.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cmath>
#include <format>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <span>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "fs_utils.h"
#include "mapped_file.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/nextpnr_timing_analyzer.h"
#include "plugins/verilog/verilog_design_vfs.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/yosys_netlist_reader.h"
#include "plugins/verilog/yosys_ooc_synthesizer.h"

namespace tools
{

namespace fs = std::filesystem;

namespace
{

size_t count_log_lines(std::string_view text) noexcept
{
	if (text.empty()) {
		return 0;
	}
	size_t lines = static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
	if (text.back() != '\n') {
		++lines;
	}
	return lines;
}

bool write_compile_log(agentlib::tool_context &ctx, const std::string &safe_out_path, const std::string &content,
                       std::string &out_err)
{
	if (safe_out_path.find("://") != std::string::npos) {
		if (safe_out_path.starts_with("file://")) {
			std::string disk_path = safe_out_path.substr(7);
			std::string dir_note;
			fs_utils::ensure_parent_directory_exists(disk_path, dir_note);
			std::ofstream ofs(disk_path, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open()) {
				out_err = "Failed to open log file for writing: " + disk_path;
				return false;
			}
			ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
			return true;
		}

		auto *vfs = ctx.fs_security.get_vfs();
		if (vfs != nullptr) {
			std::string desc = vfs->write_file(safe_out_path, content.data(), content.size());
			if (!desc.empty()) {
				return true;
			}
		}

		if (safe_out_path.starts_with("tmp://")) {
			std::string rel = safe_out_path.substr(6);
			fs::path disk_tmp = fs::path(fs_utils::get_project_tmp_dir()) / rel;
			std::error_code ec;
			if (disk_tmp.has_parent_path()) {
				fs::create_directories(disk_tmp.parent_path(), ec);
			}
			std::ofstream ofs(disk_tmp, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open()) {
				out_err = "Failed to write temporary log file: " + disk_tmp.string();
				return false;
			}
			ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
			return true;
		}

		out_err = "Failed to write log to VFS URI: " + safe_out_path;
		return false;
	}

	std::string dir_note;
	fs_utils::ensure_parent_directory_exists(safe_out_path, dir_note);
	std::ofstream ofs(safe_out_path, std::ios::binary | std::ios::trunc);
	if (!ofs.is_open()) {
		out_err = "Failed to open log file for writing: " + safe_out_path;
		return false;
	}
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	return true;
}

struct parsed_verilator_diagnostics {
	std::vector<std::string> errors;
	std::vector<std::string> correctness_warnings;
	std::vector<std::string> style_warnings;
	std::map<std::string, std::vector<std::string>> style_by_code;
};

constexpr std::string_view extract_verilator_warning_code(std::string_view line) noexcept
{
	constexpr std::string_view prefix = "%Warning-";
	if (!line.starts_with(prefix)) {
		return "";
	}
	std::string_view rest = line.substr(prefix.size());
	size_t colon = rest.find(':');
	if (colon == std::string_view::npos || colon == 0) {
		return "";
	}
	return rest.substr(0, colon);
}

constexpr bool is_verilator_style_code(std::string_view code) noexcept
{
	return code == "EOFNEWLINE" || code == "UNUSEDSIGNAL" || code == "UNUSEDPARAM" ||
	       code == "UNUSED" || code == "UNUSEDGENVAR" || code == "PINCONNECTEMPTY" ||
	       code == "PINNOCONNECT" || code == "DECLFILENAME" || code == "VARHIDDEN" ||
	       code == "DEFPARAM" || code == "INCABSPATH" || code == "TIMESCALEMOD";
}

parsed_verilator_diagnostics parse_verilator_output(std::string_view raw_out)
{
	parsed_verilator_diagnostics res;
	std::set<std::string> seen_err;
	std::set<std::string> seen_warn;

	std::istringstream iss{std::string(raw_out)};
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		// Suppress diagnostics originating inside Yosys's Xilinx unisim cell library stubs
		const bool is_vendor_lib =
		    line.find("/xilinx/cells_sim.v:") != std::string::npos ||
		    line.find("/xilinx/cells_xtra.v:") != std::string::npos;
		if (is_vendor_lib) {
			continue;
		}
		if (line.starts_with("%Error")) {
			if (line.find("Exiting due to") == std::string::npos && seen_err.insert(line).second) {
				res.errors.push_back(line);
			}
		} else if (line.starts_with("%Warning")) {
			if (seen_warn.insert(line).second) {
				std::string_view code = extract_verilator_warning_code(line);
				if (is_verilator_style_code(code)) {
					res.style_warnings.push_back(line);
					res.style_by_code[std::string(code)].push_back(line);
				} else {
					res.correctness_warnings.push_back(line);
				}
			}
		}
	}
	return res;
}

std::string format_categorized_warnings(const parsed_verilator_diagnostics &v_diag,
                                        std::span<const std::string> yosys_warnings,
                                        std::span<const std::string> pnr_warnings,
                                        std::string_view log_file)
{
	std::string out;
	size_t corr_total = v_diag.correctness_warnings.size() + yosys_warnings.size() + pnr_warnings.size();

	if (corr_total > 0) {
		out += std::format("\n## Correctness & Synthesis Warnings ({})\n\n", corr_total);
		size_t shown = 0;
		constexpr size_t max_corr_shown = 20;
		for (const auto &w : v_diag.correctness_warnings) {
			if (shown >= max_corr_shown) break;
			out += std::format("- [Verilator] `{}`\n", w);
			++shown;
		}
		for (const auto &w : yosys_warnings) {
			if (shown >= max_corr_shown) break;
			out += std::format("- [Yosys] `{}`\n", w);
			++shown;
		}
		for (const auto &w : pnr_warnings) {
			if (shown >= max_corr_shown) break;
			out += std::format("- [nextpnr] `{}`\n", w);
			++shown;
		}
		if (corr_total > shown) {
			out += std::format("- *(...and {} more correctness/synthesis warning(s) in `{}`)*\n",
			                   corr_total - shown, log_file);
		}
	}

	if (!v_diag.style_by_code.empty()) {
		out += std::format("\n## Style & Unused Resource Notes ({})\n\n", v_diag.style_warnings.size());
		for (const auto &[code, items] : v_diag.style_by_code) {
			if (items.empty()) continue;
			if (items.size() == 1) {
				out += std::format("- **`{}`** (1): `{}`\n", code, items.front());
			} else {
				out += std::format("- **`{}`** ({} occurrences) — e.g. `{}` *(+{} more in `{}`)*\n",
				                   code, items.size(), items.front(), items.size() - 1, log_file);
			}
		}
	}

	return out;
}

struct parsed_yosys_diagnostics {
	std::vector<std::string> errors;
	std::vector<std::string> warnings;
	std::vector<std::string> latch_notes;
	std::vector<yosys_scc_entry> scc_entries;
	bool check_pass_clean{false};
	std::string stat_block;
};

parsed_yosys_diagnostics parse_yosys_output(std::string_view raw_out, std::string_view target_mod)
{
	parsed_yosys_diagnostics res;
	res.scc_entries = verilog_compile_tool::parse_yosys_scc_entries(raw_out);
	std::set<std::string> seen_err;
	std::set<std::string> seen_warn;

	std::istringstream iss{std::string(raw_out)};
	std::string line;
	bool in_stat_block = false;
	bool in_check_pass = false;
	std::string target_header = std::format("=== {} ===", target_mod);
	std::vector<std::string> stat_lines;

	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}

		if (line.find("Executing CHECK pass") != std::string::npos) {
			in_check_pass = true;
		} else if (in_check_pass && line.find("Found and reported 0 problems.") != std::string::npos) {
			res.check_pass_clean = true;
			in_check_pass = false;
		} else if (in_check_pass && line.find("Executing ") != std::string::npos) {
			in_check_pass = false;
		}

		if (line.starts_with("ERROR:")) {
			if (seen_err.insert(line).second) {
				res.errors.push_back(line);
			}
		} else if (line.starts_with("Warning:")) {
			if (seen_warn.insert(line).second) {
				res.warnings.push_back(line);
			}
		}

		if (line.find("Latch inferred for signal") != std::string::npos &&
		    line.find("No latch inferred") == std::string::npos) {
			std::string trimmed = line;
			while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
				trimmed.erase(trimmed.begin());
			}
			if (!trimmed.empty() && res.latch_notes.size() < 10) {
				res.latch_notes.push_back(trimmed);
			}
		}

		if (line == target_header || line == "=== design hierarchy ===") {
			in_stat_block = (line == target_header);
			if (in_stat_block) {
				stat_lines.clear();
			}
		} else if (in_stat_block) {
			if (line.starts_with("===") || (line.size() > 2 && std::isdigit(static_cast<unsigned char>(line[0])) && line.find('.') != std::string::npos)) {
				in_stat_block = false;
			} else if (!line.empty()) {
				stat_lines.push_back(line);
				if (res.latch_notes.empty() &&
				    (line.find("$dlatch") != std::string::npos || line.find("$_DLATCH_") != std::string::npos)) {
					std::string trimmed = line;
					while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
						trimmed.erase(trimmed.begin());
					}
					if (!trimmed.empty()) {
						res.latch_notes.push_back("Netlist cell: " + trimmed);
					}
				}
			}
		}
	}

	if (!stat_lines.empty()) {
		std::ostringstream oss;
		for (const auto &sl : stat_lines) {
			oss << sl << "\n";
		}
		res.stat_block = oss.str();
	}

	return res;
}

struct parsed_pnr_diagnostics {
	std::vector<std::string> errors;
	std::vector<std::string> warnings;
	std::vector<std::string> utilization;
};

parsed_pnr_diagnostics parse_nextpnr_output(std::string_view raw_out)
{
	parsed_pnr_diagnostics res;
	std::set<std::string> seen_err;
	std::set<std::string> seen_warn;

	std::istringstream iss{std::string(raw_out)};
	std::string line;
	bool in_util = false;

	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}

		if (line.starts_with("ERROR:") || line.find("ERROR:") != std::string::npos) {
			if (seen_err.insert(line).second) {
				res.errors.push_back(line);
			}
		} else if (line.starts_with("Warning:") || line.find("Warning:") != std::string::npos) {
			if (seen_warn.insert(line).second) {
				res.warnings.push_back(line);
			}
		}

		if (line.find("Device utilisation:") != std::string::npos) {
			in_util = true;
			continue;
		}
		if (in_util) {
			size_t colon = line.find("Info:");
			std::string payload = (colon != std::string::npos) ? line.substr(colon + 5) : line;
			while (!payload.empty() && (payload.front() == ' ' || payload.front() == '\t')) {
				payload.erase(payload.begin());
			}
			if (payload.empty()) {
				in_util = false;
			} else if (payload.find(':') != std::string::npos && payload.find('/') != std::string::npos) {
				res.utilization.push_back(payload);
			} else {
				in_util = false;
			}
		}
	}

	return res;
}

} // namespace

verilog_compile_tool::verilog_compile_tool(verilog_compile_args args)
	: agentlib::llm_tool_action("Compiling and verifying Verilog/SystemVerilog design"),
	  args_(std::move(args))
{
}

void verilog_compile_tool::parse_iverilog_output(/* untrusted */ std::string_view output,
                                                 std::vector<std::string> &out_errors,
                                                 std::vector<std::string> &out_warnings)
{
	std::string s(output);
	std::istringstream iss(s);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty() || line.starts_with("Process exited with code")) {
			continue;
		}
		if (line.find("error:") != std::string::npos || line.find("syntax error") != std::string::npos ||
		    line.find("sorry:") != std::string::npos || line.find("Unable to bind") != std::string::npos) {
			out_errors.push_back(line);
		} else if (line.find("warning:") != std::string::npos) {
			out_warnings.push_back(line);
		}
	}
}

std::vector<std::string> verilog_compile_tool::parse_verible_lint_output(/* untrusted */ std::string_view output)
{
	std::vector<std::string> findings;
	std::string s(output);
	std::istringstream iss(s);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty() || line.starts_with("Process exited with code")) {
			continue;
		}
		// Verible emits lines like: path/file.sv:12:5: message [Style: rule-name]
		if (line.find(':') != std::string::npos &&
		    (line.find("[Style:") != std::string::npos || line.find("syntax error") != std::string::npos ||
		     line.find("error:") != std::string::npos || line.find("warning:") != std::string::npos)) {
			findings.push_back(line);
		}
	}
	return findings;
}

std::vector<std::string> verilog_compile_tool::parse_svlint_output(/* untrusted */ std::string_view output)
{
	std::vector<std::string> findings;
	std::string s(output);
	std::istringstream iss(s);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty() || line.starts_with("Process exited with code")) {
			continue;
		}
		// svlint emits lines starting with "Fail", "Error", or "Warning" (or "path:line:col: ...")
		if (line.starts_with("Fail") || line.starts_with("Error") || line.starts_with("Warning") ||
		    (line.find("fail:") != std::string::npos) || (line.find("error:") != std::string::npos)) {
			findings.push_back(line);
		}
	}
	return findings;
}

std::string verilog_compile_tool::format_style_diagnostics_markdown(const parsed_style_diagnostics &diag,
                                                                    std::string_view log_uri,
                                                                    size_t max_items)
{
	if (diag.tools_ran.empty()) {
		return "\n## Style Lint\n\n*Style linting skipped: neither `verible-verilog-lint` nor `svlint` was found in PATH.*\n";
	}
	std::string tools_list;
	for (size_t i = 0; i < diag.tools_ran.size(); ++i) {
		if (i > 0) tools_list += ", ";
		tools_list += diag.tools_ran[i];
	}
	std::string md = std::format("\n## Style Lint ({} — {} finding(s))\n\n", tools_list, diag.findings.size());
	if (diag.findings.empty()) {
		md += "*No style issues reported.*\n";
		return md;
	}
	const size_t show = std::min(diag.findings.size(), max_items);
	for (size_t i = 0; i < show; ++i) {
		md += std::format("- `{}`\n", diag.findings[i]);
	}
	if (diag.findings.size() > show) {
		md += std::format("\n*... and {} more style finding(s) in `{}`.*\n", diag.findings.size() - show, log_uri);
	}
	return md;
}

std::vector<yosys_scc_entry> verilog_compile_tool::parse_yosys_scc_entries(/* untrusted */ std::string_view raw_output)
{
	std::vector<yosys_scc_entry> entries;
	std::set<std::string> seen_lines;
	std::string fallback_summary;
	bool fallback_post_techmap = false;
	bool fallback_abc9_internal = false;
	bool saw_post_techmap_stage = false;
	bool in_abc9_pass = false;
	std::string abc9_pass_prefix;

	std::istringstream iss{std::string(raw_output)};
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}

		// Track whether synthesis has entered techmap/simplemap/abc9 and whether we are
		// currently inside Yosys's internal ABC9 sub-passes (e.g. "21.46.8. Executing SCC pass").
		const size_t exec_pos = line.find("Executing ");
		if (exec_pos != std::string::npos) {
			if (line.find("Executing ABC9 pass") != std::string::npos ||
			    line.find("Executing ABC9.") != std::string::npos) {
				saw_post_techmap_stage = true;
				in_abc9_pass = true;
				abc9_pass_prefix.clear();
				// Extract hierarchical pass prefix (e.g. "21.46.") so sub-passes stay inside ABC9.
				size_t p = 0;
				while (p < exec_pos && (line[p] == ' ' || line[p] == '\t')) {
					++p;
				}
				size_t end_p = p;
				while (end_p < exec_pos && (std::isdigit(static_cast<unsigned char>(line[end_p])) || line[end_p] == '.')) {
					++end_p;
				}
				if (end_p > p) {
					abc9_pass_prefix = line.substr(p, end_p - p);
				}
			} else {
				if (line.find("Executing ABC ") != std::string::npos ||
				    line.find("Executing SIMPLEMAP") != std::string::npos ||
				    line.find("Executing TECHMAP") != std::string::npos ||
				    line.find("Executing DFFLEGALIZE") != std::string::npos) {
					saw_post_techmap_stage = true;
				}
				if (in_abc9_pass) {
					const bool is_subpass = !abc9_pass_prefix.empty() && line.find(abc9_pass_prefix) != std::string::npos;
					if (!is_subpass ||
					    line.find("Executing CHECK") != std::string::npos ||
					    line.find("Executing STAT") != std::string::npos ||
					    line.find("Executing WRITE_JSON") != std::string::npos) {
						in_abc9_pass = false;
						abc9_pass_prefix.clear();
					}
				}
			}
		} else if (line.find("map_luts") != std::string::npos) {
			saw_post_techmap_stage = true;
		}

		if (line.find("Executing SCC pass") != std::string::npos ||
		    line.find("Generating RTLIL representation") != std::string::npos ||
		    line.find("SCC_BREAKER") != std::string::npos) {
			continue;
		}

		std::string trimmed = line;
		while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
			trimmed.erase(trimmed.begin());
		}
		while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
			trimmed.pop_back();
		}
		if (trimmed.empty()) {
			continue;
		}

		const size_t scc_pos = trimmed.find("Found an SCC:");
		if (scc_pos != std::string::npos) {
			if (!seen_lines.insert(trimmed).second) {
				continue;
			}
			yosys_scc_entry entry;
			entry.is_post_techmap = saw_post_techmap_stage;
			entry.from_abc9_internal = in_abc9_pass;
			std::istringstream cell_ss(trimmed.substr(scc_pos + std::string_view("Found an SCC:").size()));
			std::string cname;
			while (cell_ss >> cname) {
				entry.cells.push_back(std::move(cname));
			}
			if (entry.cells.empty()) {
				entry.raw_note = trimmed;
			}
			entries.push_back(std::move(entry));
			continue;
		}

		if (trimmed.find("Found logic loop") != std::string::npos) {
			if (!seen_lines.insert(trimmed).second) {
				continue;
			}
			yosys_scc_entry entry;
			entry.is_post_techmap = saw_post_techmap_stage;
			entry.from_abc9_internal = in_abc9_pass;
			entry.raw_note = trimmed;
			entries.push_back(std::move(entry));
			continue;
		}

		// Record summary lines ("Found N SCCs in module ...") only as a fallback when no
		// "Found an SCC:" line was emitted (e.g. quiet mode), avoiding 3x overcounting.
		const size_t found_pos = trimmed.find("Found ");
		if (fallback_summary.empty() && found_pos != std::string::npos &&
		    (trimmed.find("SCC", found_pos) != std::string::npos ||
		     trimmed.find("scc", found_pos) != std::string::npos)) {
			const size_t num_pos = found_pos + 6;
			if (num_pos < trimmed.size() && trimmed[num_pos] >= '1' && trimmed[num_pos] <= '9') {
				fallback_summary = trimmed;
				fallback_post_techmap = saw_post_techmap_stage;
				fallback_abc9_internal = in_abc9_pass;
			}
		}
	}

	if (entries.empty() && !fallback_summary.empty()) {
		yosys_scc_entry fallback;
		fallback.is_post_techmap = fallback_post_techmap;
		fallback.from_abc9_internal = fallback_abc9_internal;
		fallback.raw_note = std::move(fallback_summary);
		entries.push_back(std::move(fallback));
	}
	return entries;
}

scc_attribution verilog_compile_tool::attribute_scc_from_yosys_json(/* untrusted */ const nlohmann::json &top_module_json,
                                                                    std::span<const std::string> scc_cells,
                                                                    std::string_view working_dir,
                                                                    bool is_post_techmap,
                                                                    size_t max_locations,
                                                                    size_t max_signals)
{
	scc_attribution res;
	res.is_post_techmap = is_post_techmap;
	res.total_cells = scc_cells.size();

	if (!top_module_json.is_object() || !top_module_json.contains("cells") || !top_module_json["cells"].is_object()) {
		return res;
	}

	// 1. Build bit -> canonical (shortest-hierarchy) public RTL net name map (hide_name == 0, non-internal '$' nets).
	// Flattened Yosys netlists emit one netname per hierarchical port alias on the same electrical wire bit;
	// keeping the shortest hierarchical name per bit avoids filling the top-signals list with 6 aliases of one bus.
	std::unordered_map<int, std::string> bit_to_net;
	if (top_module_json.contains("netnames") && top_module_json["netnames"].is_object()) {
		for (const auto &[raw_net, net_obj] : top_module_json["netnames"].items()) {
			if (!net_obj.is_object()) {
				continue;
			}
			const int hide_name = net_obj.contains("hide_name") && net_obj["hide_name"].is_number_integer()
			                      ? net_obj["hide_name"].get<int>()
			                      : 0;
			if (hide_name != 0 || raw_net.empty() || raw_net.front() == '$') {
				continue;
			}
			std::string clean_net = (raw_net.front() == '\\') ? raw_net.substr(1) : raw_net;
			if (clean_net.empty() || clean_net.front() == '$') {
				continue;
			}
			if (!net_obj.contains("bits") || !net_obj["bits"].is_array()) {
				continue;
			}
			for (const auto &bit_val : net_obj["bits"]) {
				if (bit_val.is_number_integer()) {
					const int b = bit_val.get<int>();
					auto it = bit_to_net.find(b);
					if (it == bit_to_net.end() || clean_net.size() < it->second.size() ||
					    (clean_net.size() == it->second.size() && clean_net < it->second)) {
						bit_to_net[b] = clean_net;
					}
				}
			}
		}
	}

	// 2. Prepare fast lookup set for requested SCC cell names (tolerant of optional leading '\').
	std::unordered_set<std::string> wanted_cells;
	wanted_cells.reserve(scc_cells.size() * 2);
	for (const auto &c : scc_cells) {
		wanted_cells.insert(c);
		if (!c.empty() && c.front() == '\\') {
			wanted_cells.insert(c.substr(1));
		}
	}

	std::map<std::string, size_t> loc_counts;
	std::map<std::string, size_t> net_counts;
	std::map<std::string, size_t> type_counts;

	for (const auto &[cname, cobj] : top_module_json["cells"].items()) {
		if (!cobj.is_object()) {
			continue;
		}
		bool matched = false;
		if (!wanted_cells.empty()) {
			matched = wanted_cells.contains(cname);
		} else if (cobj.contains("attributes") && cobj["attributes"].is_object() &&
		           cobj["attributes"].contains("scc")) {
			matched = true;
		}
		if (!matched) {
			continue;
		}

		++res.matched_cells;
		if (cobj.contains("type") && cobj["type"].is_string()) {
			const std::string ctype = cobj["type"].get<std::string>();
			if (!ctype.empty()) {
				++type_counts[ctype];
			}
		}

		// Extract unique non-library RTL source locations for this cell.
		if (cobj.contains("attributes") && cobj["attributes"].is_object() &&
		    cobj["attributes"].contains("src") && cobj["attributes"]["src"].is_string()) {
			const std::string raw_src = cobj["attributes"]["src"].get<std::string>();
			std::set<std::string> cell_locs;
			size_t start = 0;
			while (start <= raw_src.size()) {
				const size_t bar = raw_src.find('|', start);
				const std::string_view seg = (bar == std::string::npos)
				                             ? std::string_view(raw_src).substr(start)
				                             : std::string_view(raw_src).substr(start, bar - start);
				if (!seg.empty() &&
				    !verilog::yosys_netlist_reader::is_library_source(seg) &&
				    seg.find("/share/yosys/") == std::string_view::npos &&
				    seg.find("techmap") == std::string_view::npos) {
					std::string cleaned = verilog::yosys_netlist_reader::clean_src_location(seg);
					if (!cleaned.empty() && !verilog::yosys_netlist_reader::is_library_source(cleaned)) {
						std::string disp = verilog::yosys_netlist_reader::clean_display_location(cleaned, working_dir);
						if (!disp.empty()) {
							cell_locs.insert(std::move(disp));
						}
					}
				}
				if (bar == std::string::npos) {
					break;
				}
				start = bar + 1;
			}
			for (const auto &loc : cell_locs) {
				++loc_counts[loc];
			}
		}

		// Collect unique public RTL nets connected to this cell.
		if (cobj.contains("connections") && cobj["connections"].is_object()) {
			std::set<std::string> cell_nets;
			for (const auto &[pname, bits] : cobj["connections"].items()) {
				(void)pname;
				if (!bits.is_array()) {
					continue;
				}
				for (const auto &bval : bits) {
					if (!bval.is_number_integer()) {
						continue;
					}
					auto it = bit_to_net.find(bval.get<int>());
					if (it != bit_to_net.end()) {
						cell_nets.insert(it->second);
					}
				}
			}
			for (const auto &n : cell_nets) {
				++net_counts[n];
			}
		}
	}

	if (res.total_cells == 0) {
		res.total_cells = res.matched_cells;
	}

	// Rank RTL signals by number of SCC cells touching them.
	std::vector<std::pair<std::string, size_t>> ranked_nets(net_counts.begin(), net_counts.end());
	std::sort(ranked_nets.begin(), ranked_nets.end(), [](const auto &a, const auto &b) {
		return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
	});
	const size_t n_sigs = std::min(ranked_nets.size(), max_signals);
	for (size_t i = 0; i < n_sigs; ++i) {
		res.rtl_signals.push_back(ranked_nets[i].first);
	}

	std::string primary_sig_hint;
	if (!res.rtl_signals.empty()) {
		const auto &top_sig = res.rtl_signals.front();
		const size_t dot = top_sig.rfind('.');
		primary_sig_hint = (dot != std::string::npos) ? top_sig.substr(dot + 1) : top_sig;
	}

	// Rank RTL source locations by SCC cell count and attach 1-line source snippets.
	std::vector<std::pair<std::string, size_t>> ranked_locs(loc_counts.begin(), loc_counts.end());
	std::sort(ranked_locs.begin(), ranked_locs.end(), [](const auto &a, const auto &b) {
		return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
	});
	const size_t n_locs = std::min(ranked_locs.size(), max_locations);
	for (size_t i = 0; i < n_locs; ++i) {
		scc_location_hit hit;
		hit.location = ranked_locs[i].first;
		hit.cell_count = ranked_locs[i].second;
		hit.snippet = verilog::yosys_netlist_reader::extract_source_snippet(
		    hit.location, primary_sig_hint, working_dir, 1);
		res.rtl_locations.push_back(std::move(hit));
	}

	// Rank cell types (top 6 by count, PLUS always include any sequential/blackbox cell types
	// such as TRELLIS_FF, SB_DFF*, $dff*, DP16KD, MULT18X18* even if they fall below the top 6).
	auto is_ff_cell_type = [](std::string_view t) noexcept -> bool {
		return t.find("TRELLIS_FF") != std::string_view::npos ||
		       t.find("SB_DFF") != std::string_view::npos ||
		       t.find("_DFF") != std::string_view::npos ||
		       t.find("_SDFF") != std::string_view::npos ||
		       t.find("_ADFF") != std::string_view::npos ||
		       t.find("$dff") != std::string_view::npos ||
		       t.find("$adff") != std::string_view::npos ||
		       t.find("$sdff") != std::string_view::npos ||
		       t.find("$aldff") != std::string_view::npos ||
		       t.starts_with("DFF");
	};
	auto is_sequential_or_box_cell_type = [&](std::string_view t) noexcept -> bool {
		if (is_ff_cell_type(t)) {
			return true;
		}
		return t.find("DP16KD") != std::string_view::npos ||
		       t.find("DPR16X4") != std::string_view::npos ||
		       t.find("SB_RAM") != std::string_view::npos ||
		       t.find("MULT18X18") != std::string_view::npos ||
		       t.find("SB_MAC") != std::string_view::npos ||
		       t.find("RAM") != std::string_view::npos ||
		       t.find("DSP") != std::string_view::npos;
	};

	std::vector<std::pair<std::string, size_t>> ranked_types(type_counts.begin(), type_counts.end());
	std::sort(ranked_types.begin(), ranked_types.end(), [](const auto &a, const auto &b) {
		return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
	});
	for (const auto &[ctype, cnt] : ranked_types) {
		if (is_ff_cell_type(ctype)) {
			res.ff_cell_count += cnt;
		}
	}
	const size_t n_types = std::min<size_t>(ranked_types.size(), 6);
	for (size_t i = 0; i < n_types; ++i) {
		res.cell_types.push_back(ranked_types[i]);
	}
	for (size_t i = n_types; i < ranked_types.size(); ++i) {
		if (is_sequential_or_box_cell_type(ranked_types[i].first)) {
			res.cell_types.push_back(ranked_types[i]);
		}
	}

	return res;
}

std::string verilog_compile_tool::format_scc_diagnostics_markdown(std::span<const yosys_scc_entry> entries,
                                                                  std::span<const scc_attribution> attributions,
                                                                  std::string_view log_uri,
                                                                  bool check_pass_clean)
{
	std::string out;
	for (size_t i = 0; i < entries.size(); ++i) {
		const auto &entry = entries[i];
		const scc_attribution *attr = (i < attributions.size()) ? &attributions[i] : nullptr;
		const bool is_post_techmap = (attr != nullptr && attr->matched_cells > 0) ? attr->is_post_techmap : entry.is_post_techmap;
		const size_t total_cells = (attr != nullptr && attr->total_cells > 0) ? attr->total_cells : entry.cells.size();
		const bool is_downgraded_abc9 = entry.from_abc9_internal && check_pass_clean;

		const std::string stage_label = is_downgraded_abc9
		                                    ? "post-techmap / abc9 internal — final `check` pass reported 0 problems"
		                                    : (is_post_techmap ? "post-techmap / abc9" : "RTL combinational cycle");
		const std::string heading = is_downgraded_abc9 ? "ABC9-Internal SCC Note" : "Combinational Loop";

		if (total_cells > 0) {
			out += std::format("- **{} #{}** ({} cell(s), **{}**):\n",
			                   heading, i + 1, total_cells, stage_label);
		} else {
			out += std::format("- **{} #{}** (**{}**): `{}`\n",
			                   heading, i + 1, stage_label, entry.raw_note);
		}

		if (attr != nullptr && attr->ff_cell_count > 0) {
			out += std::format("  - *False-loop hint*: SCC passes through {} legalized FF cell(s) — "
			                   "likely a false `abc9` box-level loop rather than a real RTL combinational loop.\n",
			                   attr->ff_cell_count);
		} else if (is_post_techmap) {
			out += "  - *Stage note*: Detected after cell/FF legalization (pre-`abc9` / `map_luts`); "
			       "check synchronous-reset/clock-enable mux feedback, carry-chain boxes, or false combinational paths through legalized registers.\n";
		}

		if (attr != nullptr && attr->matched_cells > 0) {
			if (!attr->rtl_locations.empty()) {
				out += "  - **Top RTL locations**:\n";
				for (const auto &hit : attr->rtl_locations) {
					if (!hit.snippet.empty()) {
						out += std::format("    - `{}` ({} cell(s)) — `{}`\n", hit.location, hit.cell_count, hit.snippet);
					} else {
						out += std::format("    - `{}` ({} cell(s))\n", hit.location, hit.cell_count);
					}
				}
			}
			if (!attr->rtl_signals.empty()) {
				out += "  - **Involved RTL signals**: ";
				for (size_t s = 0; s < attr->rtl_signals.size(); ++s) {
					if (s > 0) {
						out += ", ";
					}
					out += std::format("`{}`", attr->rtl_signals[s]);
				}
				out += "\n";
			}
			if (!attr->cell_types.empty()) {
				out += "  - **SCC cell types**: ";
				for (size_t t = 0; t < attr->cell_types.size(); ++t) {
					if (t > 0) {
						out += ", ";
					}
					out += std::format("`{}` ({})", attr->cell_types[t].first, attr->cell_types[t].second);
				}
				out += "\n";
			}
		} else if (!entry.cells.empty()) {
			const size_t preview = std::min<size_t>(entry.cells.size(), 5);
			out += "  - **Sample SCC cells**: ";
			for (size_t c = 0; c < preview; ++c) {
				if (c > 0) {
					out += ", ";
				}
				out += std::format("`{}`", entry.cells[c]);
			}
			if (entry.cells.size() > preview) {
				out += std::format(" *(+{} more in `{}`)*", entry.cells.size() - preview, log_uri);
			}
			out += "\n";
		}
	}
	return out;
}

bool verilog_compile_tool::validate_runtime(const agentlib::tool_context & /*ctx*/, std::string & /*out_error*/) const
{
	return true;
}

std::string verilog_compile_tool::execute(agentlib::tool_context &ctx)
{
	if (ctx.doc_provider) {
		ctx.doc_provider->save_all_documents();
	}

	std::string target_label = args_.requested_module.empty() ? "top module" : args_.requested_module;
	const bool wait_is_default = !args_.wait_sec.has_value();
	const int effective_wait = args_.wait_sec.has_value() ? *args_.wait_sec : ctx.default_wait_sec();

	auto self_args = args_;
	auto fs_sec = ctx.fs_security;
	const bool is_cli = ctx.is_cli_mode;

	auto run_res = agentlib::background_task_manager::get_instance().run_with_wait(
		"vlint", "verilog_compile", target_label, effective_wait, wait_is_default, ctx,
		[self_args, fs_sec, is_cli](agentlib::background_task_handle &handle, std::string &out_result, std::string &out_summary) -> bool {
			agentlib::tool_context worker_ctx;
			worker_ctx.fs_security = fs_sec;
			worker_ctx.is_cli_mode = is_cli;
			verilog_compile_tool worker_tool(self_args);
			bool ok = true;
			out_result = worker_tool.execute_with_handle(worker_ctx, handle, ok, out_summary);
			return ok;
		});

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

std::string verilog_compile_tool::execute_with_handle(agentlib::tool_context &ctx,
                                                      agentlib::background_task_handle &handle,
                                                      bool &out_ok,
                                                      std::string &out_summary)
{
	out_ok = false;
	handle.set_stage(args_.lint_only ? "Verilator lint" : (args_.synth_only ? "Lint & Yosys synthesis" : "Lint, synthesis & PnR"));
	std::string project_root = ctx.fs_security.get_working_directory().string();
	if (project_root.empty()) {
		project_root = ".";
	}

	verilog::fpga_target_config cfg;
	std::string load_err;
	verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);

	auto sys_tools = verilog::fpga_project_settings::detect_system_tools();
	auto pcfs = verilog::fpga_project_settings::scan_pcf_files(project_root);

	if (cfg.target.empty() && sys_tools.available_targets.size() == 1) {
		cfg.target = sys_tools.available_targets.front();
	}
	if (cfg.pcf_file.empty() && pcfs.size() == 1) {
		cfg.pcf_file = pcfs.front();
	}

	// Gather synthesizable RTL files
	fs::path scan_root;
	if (!cfg.sv_path.empty()) {
		scan_root = fs::path(project_root) / cfg.sv_path;
	} else {
		scan_root = fs::path(project_root);
	}

	std::vector<std::string> sources = verilog::verilog_module_scanner::find_synthesizable_files(scan_root);
	for (const auto &extra : verilog::fpga_project_settings::expand_extra_sources(project_root, cfg.extra_sources)) {
		if (std::find(sources.begin(), sources.end(), extra) == sources.end()) {
			sources.push_back(extra);
		}
	}
	if (!args_.safe_file.empty() && std::find(sources.begin(), sources.end(), args_.safe_file) == sources.end()) {
		sources.push_back(args_.safe_file);
	}

	if (sources.empty()) {
		set_failure(ctx, "No synthesizable RTL source files found");
		return "Error: No synthesizable SystemVerilog/Verilog source files found in workspace.";
	}

	// Resolve target module name
	std::string target_mod;
	if (!args_.requested_module.empty()) {
		target_mod = verilog::verilog_module_scanner::resolve_module_name(args_.requested_module, args_.safe_file, sources);
		if (target_mod.empty()) {
			target_mod = args_.requested_module;
		}
	} else if (!cfg.top_module.empty()) {
		target_mod = cfg.top_module;
	} else {
		std::string resolved_main = verilog::verilog_module_scanner::resolve_module_name("main", "", sources);
		if (!resolved_main.empty() && resolved_main == "main") {
			target_mod = resolved_main;
		} else {
			std::string resolved_top = verilog::verilog_module_scanner::resolve_module_name("top", "", sources);
			if (!resolved_top.empty() && resolved_top == "top") {
				target_mod = resolved_top;
			} else {
				auto mods = verilog::verilog_module_scanner::discover_modules_in_files(sources);
				target_mod = mods.empty() ? "main" : mods.front().module_name;
			}
		}
	}

	bool is_top_module = cfg.top_module.empty() || (target_mod == cfg.top_module);

	// Filter RTL sources to the transitive submodule hierarchy of target_mod (plus any package files)
	// so compiling a leaf module does not parse or emit warnings from unrelated modules in the workspace.
	auto all_mods = verilog::verilog_module_scanner::discover_modules_in_files(sources);
	std::vector<std::string> active_sources =
	    verilog::verilog_module_scanner::collect_hierarchy_sources(target_mod, sources, all_mods);
	if (active_sources.empty()) {
		if (!args_.safe_file.empty()) {
			std::set<std::string> files_with_any_module;
			for (const auto &dm : all_mods) {
				files_with_any_module.insert(dm.source_file);
			}
			active_sources.push_back(args_.safe_file);
			for (const auto &src : sources) {
				if (!files_with_any_module.contains(src) && src != args_.safe_file) {
					active_sources.push_back(src);
				}
			}
			verilog::verilog_module_scanner::order_sources_packages_first(active_sources);
		} else {
			active_sources = sources;
		}
	}

	std::string scope_summary;
	if (active_sources.size() == sources.size()) {
		scope_summary = std::format("`{}` ({} RTL file{} in hierarchy)",
		                            target_mod, active_sources.size(), active_sources.size() == 1 ? "" : "s");
	} else {
		scope_summary = std::format("`{}` ({} of {} workspace RTL files in module hierarchy)",
		                            target_mod, active_sources.size(), sources.size());
	}

	std::string target_mod_src = args_.safe_file.empty() ? target_mod : args_.safe_file;
	for (const auto &dm : all_mods) {
		if (dm.module_name == target_mod) {
			target_mod_src = dm.source_file;
			break;
		}
	}
	const std::string display_log_uri =
	    (args_.requested_output_file == "tmp://synthesis.log")
	        ? std::string("system://verilog/synthesis.log")
	        : args_.requested_output_file;
	auto persist_compile_logs = [&](const std::string &content, std::string &log_err) -> std::string {
		write_compile_log(ctx, args_.safe_output_file, content, log_err);
		return verilog::verilog_design_vfs::write_sidecar(project_root, target_mod_src, "synthesis.log", content);
	};

	std::string verilator_bin = !sys_tools.verilator_path.empty() ? sys_tools.verilator_path : fs_utils::find_executable("verilator");
	std::string iverilog_bin = !sys_tools.iverilog_path.empty() ? sys_tools.iverilog_path : fs_utils::find_executable("iverilog");
	std::string yosys_bin = !sys_tools.yosys_path.empty() ? sys_tools.yosys_path : fs_utils::find_executable("yosys");
	std::string verible_bin = !sys_tools.verible_lint_path.empty() ? sys_tools.verible_lint_path : fs_utils::find_executable("verible-verilog-lint");
	std::string svlint_bin = !sys_tools.svlint_path.empty() ? sys_tools.svlint_path : fs_utils::find_executable("svlint");

	if (args_.lint_only && verilator_bin.empty() && iverilog_bin.empty()) {
		set_failure(ctx, "verilator/iverilog not found in PATH");
		return "Error: Neither `verilator` nor `iverilog` was found in system PATH (required for `lint_only=true`).";
	}
	if (!args_.lint_only && yosys_bin.empty()) {
		set_failure(ctx, "yosys not found in PATH");
		return "Error: `yosys` executable was not found in system PATH.";
	}

	std::string combined_raw_log;
	auto t_total_start = std::chrono::steady_clock::now();

	const auto include_dirs = verilog::fpga_project_settings::collect_include_dirs(
	    project_root, cfg.sv_path, active_sources);
	std::string shell_inc_flags;
	for (const auto &inc : include_dirs) {
		shell_inc_flags += " -I" + fs_utils::escape_shell_arg(inc);
	}

	// =========================================================================
	// Stage 1: Semantic / Syntax Lint (Verilator primary, iverilog fallback)
	// =========================================================================
	parsed_verilator_diagnostics v_diag;
	bool verilator_ran = false;
	std::string lint_tool_name = "Verilator";
	if (!verilator_bin.empty()) {
		verilator_ran = true;
		std::string v_xc7_libs;
		if (verilog::fpga_project_settings::is_xc7_target(cfg.target)) {
			for (const auto &lib : verilog::fpga_project_settings::find_yosys_xilinx_cell_libs(yosys_bin)) {
				v_xc7_libs += " -v " + fs_utils::escape_shell_arg(lib);
			}
		}
		std::string v_cmd = std::format("{} --lint-only -Wall --Wno-fatal -Wno-DECLFILENAME -Wno-EOFNEWLINE --timing{}{} --top-module {}",
		                                fs_utils::escape_shell_arg(verilator_bin),
		                                shell_inc_flags,
		                                v_xc7_libs,
		                                fs_utils::escape_shell_arg(target_mod));
		for (const auto &src : active_sources) {
			v_cmd += " " + fs_utils::escape_shell_arg(src);
		}
		std::string v_out = fs_utils::execute_command_sync(v_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
		combined_raw_log += "================================================================================\n";
		combined_raw_log += "=== Stage 1: Verilator Lint (" + target_mod + ")\n";
		combined_raw_log += "=== Command: " + v_cmd + "\n";
		combined_raw_log += "================================================================================\n";
		combined_raw_log += v_out.empty() ? "(clean — no output)\n\n" : (v_out + "\n");

		v_diag = parse_verilator_output(v_out);
	} else if (!iverilog_bin.empty()) {
		verilator_ran = true;
		lint_tool_name = "Icarus Verilog";
		std::string iv_cmd = std::format("{} -g2012 -tnull -Wall{} -s {}",
		                                 fs_utils::escape_shell_arg(iverilog_bin),
		                                 shell_inc_flags,
		                                 fs_utils::escape_shell_arg(target_mod));
		for (const auto &src : active_sources) {
			iv_cmd += " " + fs_utils::escape_shell_arg(src);
		}
		std::string iv_out = fs_utils::execute_command_sync(iv_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
		combined_raw_log += "================================================================================\n";
		combined_raw_log += "=== Stage 1: Icarus Verilog Lint (" + target_mod + ")\n";
		combined_raw_log += "=== Command: " + iv_cmd + "\n";
		combined_raw_log += "================================================================================\n";
		combined_raw_log += iv_out.empty() ? "(clean — no output)\n\n" : (iv_out + "\n");

		parse_iverilog_output(iv_out, v_diag.errors, v_diag.correctness_warnings);
	}

	if (!v_diag.errors.empty()) {
		std::string log_err;
		std::string sidecar_uri = persist_compile_logs(combined_raw_log, log_err);
		size_t total_lines = count_log_lines(combined_raw_log);

		std::string out = std::format("# Verilog Compile Report: `{}`\n\n", target_mod);
		out += std::format("- **Status**: **FAILED** ({} Syntax / Elaboration Error)\n", lint_tool_name);
		out += std::format("- **Target Scope**: {}\n", scope_summary);
		out += std::format("- **Full Log**: `{}` (per-module: `{}`, {} lines, {} bytes)\n\n",
		                   display_log_uri, sidecar_uri, total_lines, combined_raw_log.size());
		out += "## Errors\n\n";
		for (const auto &e : v_diag.errors) {
			out += std::format("- `{}`\n", e);
		}
		out += format_categorized_warnings(v_diag, {}, {}, display_log_uri);
		if (args_.style) {
			out += "\n*Style lint skipped because syntax/elaboration errors were found.*\n";
		}
		out += std::format("\n> **Tip**: Inspect full context with `fs_read_lines(path=\"{}\", start_line=1, end_line=100)`.\n",
		                   sidecar_uri);
		set_failure(ctx, std::format("{} lint failed", lint_tool_name));
		return out;
	}

	// =========================================================================
	// Stage 1b: Optional Style Lint (Verible / svlint — only after clean Stage 1)
	// =========================================================================
	parsed_style_diagnostics style_diag;
	if (args_.style && !handle.is_cancelled()) {
		handle.set_stage("Style lint");
		if (!verible_bin.empty()) {
			style_diag.tools_ran.push_back("verible-verilog-lint");
			std::string vb_cmd = fs_utils::escape_shell_arg(verible_bin);
			fs::path verible_cfg = fs::path(project_root) / ".rules.verible_lint";
			std::error_code cfg_ec;
			if (fs::is_regular_file(verible_cfg, cfg_ec)) {
				vb_cmd += " --rules_config " + fs_utils::escape_shell_arg(verible_cfg.string());
			}
			for (const auto &src : active_sources) {
				vb_cmd += " " + fs_utils::escape_shell_arg(src);
			}
			std::string vb_out = fs_utils::execute_command_sync(vb_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
			combined_raw_log += "================================================================================\n";
			combined_raw_log += "=== Stage 1b: verible-verilog-lint (" + target_mod + ")\n";
			combined_raw_log += "=== Command: " + vb_cmd + "\n";
			combined_raw_log += "================================================================================\n";
			combined_raw_log += vb_out.empty() ? "(clean — no output)\n\n" : (vb_out + "\n");
			auto vb_findings = parse_verible_lint_output(vb_out);
			style_diag.findings.insert(style_diag.findings.end(), vb_findings.begin(), vb_findings.end());
		}
		if (!svlint_bin.empty() && !handle.is_cancelled()) {
			style_diag.tools_ran.push_back("svlint");
			std::string sv_cmd = fs_utils::escape_shell_arg(svlint_bin);
			fs::path svlint_cfg = fs::path(project_root) / ".svlint.toml";
			std::error_code cfg_ec;
			if (fs::is_regular_file(svlint_cfg, cfg_ec)) {
				sv_cmd += " --config " + fs_utils::escape_shell_arg(svlint_cfg.string());
			}
			for (const auto &src : active_sources) {
				sv_cmd += " " + fs_utils::escape_shell_arg(src);
			}
			std::string sv_out = fs_utils::execute_command_sync(sv_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
			combined_raw_log += "================================================================================\n";
			combined_raw_log += "=== Stage 1b: svlint (" + target_mod + ")\n";
			combined_raw_log += "=== Command: " + sv_cmd + "\n";
			combined_raw_log += "================================================================================\n";
			combined_raw_log += sv_out.empty() ? "(clean — no output)\n\n" : (sv_out + "\n");
			auto sv_findings = parse_svlint_output(sv_out);
			style_diag.findings.insert(style_diag.findings.end(), sv_findings.begin(), sv_findings.end());
		}
	}

	if (args_.lint_only) {
		auto t_total_end = std::chrono::steady_clock::now();
		double elapsed_s = std::chrono::duration<double>(t_total_end - t_total_start).count();
		std::string log_err;
		std::string sidecar_uri = persist_compile_logs(combined_raw_log, log_err);
		size_t total_lines = count_log_lines(combined_raw_log);

		std::string out = std::format("# Verilog Lint Report: `{}`\n\n", target_mod);
		out += std::format("- **Status**: **PASSED** ({}, {:.2f}s)\n",
		                   args_.style ? "Lint + Style" : "Lint Only", elapsed_s);
		out += std::format("- **Target Scope**: {}\n", scope_summary);
		out += std::format("- **Diagnostics Summary**: {} correctness warning(s), {} style/unused note(s)\n",
		                   v_diag.correctness_warnings.size(), v_diag.style_warnings.size());
		out += std::format("- **Full Log**: `fs_read_lines(path=\"{}\")` ({} lines, {} bytes)\n",
		                   sidecar_uri, total_lines, combined_raw_log.size());

		if (!v_diag.correctness_warnings.empty() || !v_diag.style_warnings.empty()) {
			out += format_categorized_warnings(v_diag, {}, {}, display_log_uri);
		} else {
			out += "\n*No lint warnings or errors reported.*\n";
		}

		if (args_.style) {
			out += format_style_diagnostics_markdown(style_diag, sidecar_uri);
		}

		out_ok = true;
		out_summary = args_.style ? "Lint + style check complete" : "Lint passed";
		set_success(ctx, out_summary);
		return out;
	}

	// =========================================================================
	// Stage 2: Yosys Synthesis
	// =========================================================================
	std::string tmp_dir = fs_utils::get_project_tmp_dir();
	if (!verilog::fpga_project_settings::is_valid_verilog_identifier(target_mod)) {
		set_failure(ctx, "Invalid target module identifier");
		return std::format("Error: Invalid target module identifier '{}'", target_mod);
	}

	fs::path synth_json = fs::path(tmp_dir) / std::format("compile_{}_synth.json", target_mod);
	std::error_code ec_rm;
	fs::remove(synth_json, ec_rm);

	std::string safe_synth_json;
	std::string path_err;
	if (!verilog::fpga_project_settings::quote_yosys_path(synth_json.string(), safe_synth_json, path_err)) {
		set_failure(ctx, path_err);
		return std::format("Error: {}", path_err);
	}

	std::string safe_yosys_args;
	if (!cfg.yosys_synth_args.empty()) {
		std::string ys_err;
		if (!verilog::fpga_project_settings::format_safe_yosys_args(cfg.yosys_synth_args, safe_yosys_args, ys_err)) {
			set_failure(ctx, std::format("Invalid yosys_synth_args: {}", ys_err));
			return std::format("Error: Invalid `yosys_synth_args` in project configuration: {}", ys_err);
		}
	}

	const auto file_pragmas = verilog::fpga_project_settings::parse_synth_pragmas_for_module(target_mod, active_sources);
	const bool effective_no_flatten = args_.no_flatten.value_or(file_pragmas.no_flatten.value_or(cfg.no_flatten));
	const bool effective_no_abc9 = args_.no_abc9.value_or(file_pragmas.no_abc9.value_or(cfg.no_abc9));
	std::string quoted_liberty_file;
	double clock_period_ps = (cfg.freq_mhz > 0.0) ? (1e6 / cfg.freq_mhz) : 0.0;
	if (verilog::fpga_project_settings::is_asic_target(cfg.target)) {
		std::string lib_path =
		    verilog::fpga_project_settings::resolve_asic_liberty_file(cfg.target, cfg.liberty_file);
		if (lib_path.empty()) {
			set_failure(ctx, "ASIC Liberty .lib not found");
			return std::format(
			    "Error: No standard-cell Liberty (.lib) file found for ASIC target `{}`. "
			    "Install the PDK (e.g. via `ciel` into `~/.ciel/` or set `$PDK_ROOT`) or set `fpga.liberty_file` in `turbostar.json`.",
			    cfg.target);
		}
		std::string qlib_err;
		if (!verilog::fpga_project_settings::quote_yosys_path(lib_path, quoted_liberty_file, qlib_err)) {
			set_failure(ctx, qlib_err);
			return std::format("Error: {}", qlib_err);
		}
	}
	std::string synth_pass = verilog::fpga_project_settings::build_yosys_fpga_synth_script({
	    .target = cfg.target,
	    .top_module = target_mod,
	    .quoted_out_json = safe_synth_json,
	    .safe_yosys_args = safe_yosys_args,
	    .quoted_liberty_file = quoted_liberty_file,
	    .clock_period_ps = clock_period_ps,
	    .no_flatten = effective_no_flatten,
	    .no_abc9 = effective_no_abc9,
	    .run_check = true,
	});
	if (synth_pass.empty()) {
		synth_pass = std::format("synth -top {}; check; stat; write_json {}", target_mod, safe_synth_json);
	}
	const bool use_slang = verilog::fpga_project_settings::yosys_supports_slang(yosys_bin);
	const std::string yosys_inc_flags = verilog::fpga_project_settings::format_yosys_include_flags(include_dirs);
	std::string yosys_file_args;
	for (const auto &src : active_sources) {
		std::string quoted_src;
		std::string qerr;
		if (!verilog::fpga_project_settings::quote_yosys_path(src, quoted_src, qerr)) {
			set_failure(ctx, qerr);
			return std::format("Error: {}", qerr);
		}
		yosys_file_args += " " + quoted_src;
	}
	const std::string_view xc7_pre_read = verilog::fpga_project_settings::yosys_xilinx_pre_read_cmd(cfg.target);
	const std::string xc7_slang_flags = verilog::fpga_project_settings::yosys_xilinx_slang_flags(cfg.target, yosys_bin);
	const std::string xc7_real_setparam =
	    use_slang ? verilog::fpga_project_settings::yosys_xilinx_real_param_setparam_cmd(cfg.target, active_sources)
	              : std::string{};
	const std::string yosys_read_cmd =
	    use_slang
	        ? std::format("{}read_slang --single-unit{}{}{} --top {}{}",
	                      xc7_pre_read, effective_no_flatten ? " --keep-hierarchy" : "", yosys_inc_flags,
	                      xc7_slang_flags, target_mod, yosys_file_args)
	        : std::format("read_verilog -sv{}{}", yosys_inc_flags, yosys_file_args);
	const std::string yosys_module_flag(
	    use_slang ? verilog::fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{});

	std::string y_out;
	bool ran_ooc = false;
	if (effective_no_flatten) {
		verilog::yosys_ooc_result ooc_res;
		verilog::yosys_ooc_synthesizer::synthesize(
		    verilog::yosys_ooc_options{
		        .yosys_bin = yosys_bin,
		        .use_slang = use_slang,
		        .yosys_inc_flags = yosys_inc_flags,
		        .source_files = active_sources,
		        .target = cfg.target,
		        .top_module = target_mod,
		        .out_json_path = synth_json.string(),
		        .safe_yosys_args = safe_yosys_args,
		        .quoted_liberty_file = quoted_liberty_file,
		        .clock_period_ps = clock_period_ps,
		        .no_abc9 = effective_no_abc9,
		        .run_check = true,
		        .timeout_sec = args_.timeout_sec,
		        .min_ooc_cells = 10,
		        .cache_dir = "",
		        .is_cancelled = [&handle]() { return handle.is_cancelled(); },
		        .on_progress = [&handle](int64_t done, int64_t total, std::string_view stage) {
			        handle.set_progress(done, total, stage);
		        },
		    },
		    ooc_res);
		if (ooc_res.used_ooc) {
			ran_ooc = true;
			y_out = ooc_res.combined_log;
			combined_raw_log += "================================================================================\n";
			combined_raw_log += std::format("=== Stage 2: Parallel OOC Yosys Synthesis ({}, {} submodules, {} cached)\n",
			                                target_mod, ooc_res.total_submodules, ooc_res.cache_hits);
			if (!ooc_res.failed_module.empty()) {
				combined_raw_log += std::format("=== Failed Submodule: {}\n", ooc_res.failed_module);
			}
			combined_raw_log += "================================================================================\n";
			combined_raw_log += y_out + "\n";
		}
	}

	if (!ran_ooc) {
		std::string yosys_cmd = std::format("{}{} -p {}",
		                                    fs_utils::escape_shell_arg(yosys_bin),
		                                    yosys_module_flag,
		                                    fs_utils::escape_shell_arg(std::format("{}; {}{}", yosys_read_cmd, xc7_real_setparam, synth_pass)));

		y_out = fs_utils::execute_command_sync(yosys_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
		combined_raw_log += "================================================================================\n";
		combined_raw_log += "=== Stage 2: Yosys Synthesis (" + target_mod + ")\n";
		combined_raw_log += "=== Command: " + yosys_cmd + "\n";
		combined_raw_log += "================================================================================\n";
		combined_raw_log += y_out + "\n";
	}

	parsed_yosys_diagnostics y_diag = parse_yosys_output(y_out, target_mod);
	bool yosys_ok = fs::exists(synth_json) && y_diag.errors.empty();

	// =========================================================================
	// Stage 2b: On-demand Combinational Loop (SCC) RTL Attribution
	// =========================================================================
	// Only runs when Yosys actually emitted an SCC warning/error, so clean builds pay zero cost.
	// For post-techmap/abc9 SCCs, the final synth_json has already remapped cells to LUTs, so we
	// stop synth_<target> right before map_luts (preserving exact pre-abc9 cell names and src tags)
	// and strip non-top library modules before write_json.
	std::vector<scc_attribution> scc_attributions;
	if (!y_diag.scc_entries.empty() && !handle.is_cancelled()) {
		fs::path scc_json = fs::path(tmp_dir) / std::format("compile_{}_scc.json", target_mod);
		fs::remove(scc_json, ec_rm);
		std::string safe_scc_json;
		std::string scc_path_err;
		if (verilog::fpga_project_settings::quote_yosys_path(scc_json.string(), safe_scc_json, scc_path_err)) {
			auto run_scc_dump = [&](std::string_view yosys_script) -> nlohmann::json {
				fs::remove(scc_json, ec_rm);
				std::string cmd = std::format("{}{} -q -p {}",
				                              fs_utils::escape_shell_arg(yosys_bin),
				                              yosys_module_flag,
				                              fs_utils::escape_shell_arg(std::format("{}; {}", yosys_read_cmd, yosys_script)));
				std::string scc_out = fs_utils::execute_command_sync(
				    cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
				combined_raw_log += "================================================================================\n";
				combined_raw_log += "=== Stage 2b: Yosys SCC Attribution Dump (" + target_mod + ")\n";
				combined_raw_log += "=== Command: " + cmd + "\n";
				combined_raw_log += "================================================================================\n";
				combined_raw_log += scc_out.empty() ? "(clean)\n\n" : (scc_out + "\n");

				nlohmann::json mod_json;
				if (fs::exists(scc_json)) {
					mapped_file mf;
					std::string map_err;
					if (mf.open(scc_json.string(), map_err, /*populate=*/true)) {
						try {
							nlohmann::json root = nlohmann::json::parse(mf.string_view());
							if (root.contains("modules") && root["modules"].is_object() &&
							    root["modules"].contains(target_mod) && root["modules"][target_mod].is_object()) {
								mod_json = std::move(root["modules"][target_mod]);
							}
						} catch (...) {
						}
					}
					fs::remove(scc_json, ec_rm);
				}
				return mod_json;
			};

			bool any_rtl_scc = false;
			bool any_post_techmap_scc = false;
			for (const auto &entry : y_diag.scc_entries) {
				if (entry.is_post_techmap) {
					any_post_techmap_scc = true;
				} else {
					any_rtl_scc = true;
				}
			}

			nlohmann::json rtl_mod_json;
			if (any_rtl_scc) {
				std::string rtl_script = std::format(
				    "hierarchy -top {}; proc; opt; flatten; opt; scc -set_attr scc 1; select -module {}; write_json -selected -noscopeinfo {}",
				    target_mod, target_mod, safe_scc_json);
				rtl_mod_json = run_scc_dump(rtl_script);
			}

			nlohmann::json post_mod_json;
			bool post_dump_attempted = false;
			auto ensure_post_mod_json = [&]() -> const nlohmann::json & {
				if (!post_dump_attempted) {
					post_dump_attempted = true;
					std::string post_script;
					const std::string opt_args = !safe_yosys_args.empty() ? safe_yosys_args : "-abc9";
					if (cfg.target == "ice40") {
						post_script = std::format("synth_ice40 {} -top {} -run :map_luts; select -module {}; write_json -selected -noscopeinfo {}",
						                          opt_args, target_mod, target_mod, safe_scc_json);
					} else if (cfg.target == "ecp5") {
						post_script = std::format("synth_ecp5 {} -top {} -run :map_luts; select -module {}; write_json -selected -noscopeinfo {}",
						                          opt_args, target_mod, target_mod, safe_scc_json);
					} else if (cfg.target == "xc7" || cfg.target == "artix7" || cfg.target == "xilinx") {
						post_script = std::format("synth_xilinx -family xc7 {} -top {} -run :map_luts; select -module {}; write_json -selected -noscopeinfo {}",
						                          opt_args, target_mod, target_mod, safe_scc_json);
					} else {
						post_script = std::format("synth -top {} -run :fine; select -module {}; write_json -selected -noscopeinfo {}",
						                          target_mod, target_mod, safe_scc_json);
					}
					post_mod_json = run_scc_dump(post_script);
				}
				return post_mod_json;
			};

			if (any_post_techmap_scc) {
				(void)ensure_post_mod_json();
			}

			scc_attributions.reserve(y_diag.scc_entries.size());
			for (const auto &entry : y_diag.scc_entries) {
				scc_attribution attr;
				if (!entry.is_post_techmap && rtl_mod_json.is_object()) {
					attr = attribute_scc_from_yosys_json(
					    rtl_mod_json, entry.cells, project_root, /*is_post_techmap=*/false);
				}
				if (attr.matched_cells == 0) {
					const auto &pjson = ensure_post_mod_json();
					if (pjson.is_object()) {
						attr = attribute_scc_from_yosys_json(
						    pjson, entry.cells, project_root, /*is_post_techmap=*/true);
					}
				}
				scc_attributions.push_back(std::move(attr));
			}
		}
	}

	if (!yosys_ok) {
		std::string log_err;
		std::string sidecar_uri = persist_compile_logs(combined_raw_log, log_err);
		size_t total_lines = count_log_lines(combined_raw_log);

		std::string out = std::format("# Verilog Compile Report: `{}`\n\n", target_mod);
		out += "- **Status**: **FAILED** (Yosys Synthesis Error)\n";
		out += std::format("- **Full Log**: `{}` (per-module: `{}`, {} lines, {} bytes)\n\n",
		                   display_log_uri, sidecar_uri, total_lines, combined_raw_log.size());
		if (!y_diag.errors.empty()) {
			out += "## Synthesis Errors\n\n";
			for (const auto &e : y_diag.errors) {
				out += std::format("- `{}`\n", e);
			}
		}
		if (!y_diag.scc_entries.empty()) {
			out += "\n## Combinational Loops Detected\n\n";
			out += format_scc_diagnostics_markdown(y_diag.scc_entries, scc_attributions, sidecar_uri);
		}
		if (!y_diag.warnings.empty()) {
			out += std::format("\n## Synthesis Warnings ({})\n\n", y_diag.warnings.size());
			size_t shown = std::min<size_t>(15, y_diag.warnings.size());
			for (size_t i = 0; i < shown; ++i) {
				out += std::format("- `{}`\n", y_diag.warnings[i]);
			}
		}
		out += std::format("\n> **Tip**: Search warnings/errors with `fs_grep_files(path=\"{}\", pattern=\"ERROR|Warning\", is_regex=true)` or read with `fs_read_lines(path=\"{}\")`.\n",
		                   sidecar_uri, sidecar_uri);
		set_failure(ctx, "Yosys synthesis failed");
		return out;
	}

	// =========================================================================
	// Stage 3: nextpnr Place-and-Route (when compiling top module and !synth_only)
	// =========================================================================
	bool run_pnr = !args_.synth_only && is_top_module;
	bool pnr_ran = false;
	bool pnr_ok = true;
	std::string pnr_skip_guidance;
	std::string xdc_hints_md;
	std::string multi_seed_summary_md;
	fs::path requested_fasm_file;
	std::string fasm_output_path;
	bool bitstream_ran = false;
	bool bitstream_ok = true;
	std::string bitstream_output_path;
	uintmax_t bitstream_size_bytes = 0;
	std::vector<std::string> bitstream_errors;
	int winning_seed = args_.seed;
	parsed_pnr_diagnostics p_diag;
	std::map<std::string, std::pair<double, double>> domain_fmax; // domain -> (achieved_mhz, constraint_mhz)

	if (run_pnr) {
		std::vector<std::string> missing;
		if (!verilog::fpga_project_settings::is_complete(cfg, missing)) {
			pnr_skip_guidance = verilog::fpga_project_settings::format_guidance(project_root, cfg, sys_tools, pcfs);
		} else {
			const bool is_xc7_target = verilog::fpga_project_settings::is_xc7_target(cfg.target);
			const bool use_himbaechel_xc7 = is_xc7_target && !sys_tools.nextpnr_himbaechel_xilinx_path.empty();
			std::string pnr_tool_name = (cfg.target == "ice40") ? "nextpnr-ice40" :
			                            (cfg.target == "ecp5") ? "nextpnr-ecp5" :
			                            use_himbaechel_xc7 ? "nextpnr-himbaechel" :
			                            is_xc7_target ? "nextpnr-xilinx" : "nextpnr-generic";
			std::string pnr_bin = (cfg.target == "ice40") ? sys_tools.nextpnr_ice40_path :
			                      (cfg.target == "ecp5") ? sys_tools.nextpnr_ecp5_path :
			                      use_himbaechel_xc7 ? sys_tools.nextpnr_himbaechel_xilinx_path :
			                      is_xc7_target ? sys_tools.nextpnr_xilinx_path : sys_tools.nextpnr_generic_path;
			if (pnr_bin.empty()) {
				pnr_bin = fs_utils::find_executable(pnr_tool_name);
			}
			std::string xc7_chipdb;
			if (is_xc7_target && !use_himbaechel_xc7 && !pnr_bin.empty()) {
				xc7_chipdb = verilog::fpga_project_settings::find_xilinx_chipdb(cfg.device, project_root);
			}
			if (pnr_bin.empty()) {
				pnr_skip_guidance = std::format("> **Note**: `{}` is not installed in PATH; skipped physical place-and-route.\n", pnr_tool_name);
			} else if (is_xc7_target && !use_himbaechel_xc7 && xc7_chipdb.empty()) {
				pnr_skip_guidance = std::format(
				    "> **Note**: No `nextpnr-xilinx` chipdb (`.bin`) found for device `{}` (place e.g. `xc7a100t.bin` in `~/.local/share/nextpnr-xilinx/`); skipped physical place-and-route.\n",
				    cfg.device.empty() ? "xc7a100t" : cfg.device);
			} else {
				pnr_ran = true;
				const bool want_fasm = is_xc7_target && (args_.emit_fasm || args_.emit_bitstream);
				fs::path final_asc_file = fs::path(tmp_dir) / std::format("compile_{}_out.asc", target_mod);
				fs::path final_cfg_file = fs::path(tmp_dir) / std::format("compile_{}_out.config", target_mod);
				std::string himb_dev;
				if (want_fasm) {
					fs::path fasm_dir = fs::path(project_root) / "build";
					std::error_code fasm_ec;
					fs::create_directories(fasm_dir, fasm_ec);
					requested_fasm_file = fasm_dir / std::format("{}.fasm", target_mod);
				}

				// Build seed-independent base nextpnr arguments
				std::string base_pnr_args = "--json " + fs_utils::escape_shell_arg(synth_json.string());
				if (cfg.target == "ice40") {
					base_pnr_args += " --placer heap";
					if (!cfg.device.empty()) {
						std::string safe_dev;
						std::string dev_err;
						if (!verilog::fpga_project_settings::format_safe_device_flag(cfg.device, safe_dev, dev_err)) {
							set_failure(ctx, std::format("Invalid device: {}", dev_err));
							return std::format("Error: Invalid `device` in project configuration: {}", dev_err);
						}
						base_pnr_args += " " + safe_dev;
					} else {
						base_pnr_args += " --hx8k";
					}
					if (!cfg.package.empty()) {
						std::string safe_pkg;
						std::string pkg_err;
						if (!verilog::fpga_project_settings::format_safe_package_flag(cfg.package, safe_pkg, pkg_err)) {
							set_failure(ctx, std::format("Invalid package: {}", pkg_err));
							return std::format("Error: Invalid `package` in project configuration: {}", pkg_err);
						}
						base_pnr_args += " " + safe_pkg;
					}
					if (!cfg.pcf_file.empty()) {
						std::string safe_pcf;
						std::string pcf_err;
						if (!ctx.fs_security.validate_access(cfg.pcf_file, agentlib::access_type::read, safe_pcf, pcf_err) ||
						    !fs_utils::is_regular_file(safe_pcf)) {
							set_failure(ctx, std::format("Invalid pcf_file: {}", pcf_err.empty() ? "not a regular file" : pcf_err));
							return std::format("Error: Invalid `pcf_file` in project configuration: {}",
							                   pcf_err.empty() ? cfg.pcf_file : pcf_err);
						}
						base_pnr_args += " --pcf " + fs_utils::escape_shell_arg(safe_pcf);
					}
					if (cfg.freq_mhz > 0.0) {
						base_pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				} else if (cfg.target == "ecp5") {
					if (!cfg.device.empty()) {
						std::string safe_dev;
						std::string dev_err;
						if (!verilog::fpga_project_settings::format_safe_device_flag(cfg.device, safe_dev, dev_err)) {
							set_failure(ctx, std::format("Invalid device: {}", dev_err));
							return std::format("Error: Invalid `device` in project configuration: {}", dev_err);
						}
						base_pnr_args += " " + safe_dev;
					} else {
						base_pnr_args += " --25k";
					}
					if (!cfg.package.empty()) {
						std::string safe_pkg;
						std::string pkg_err;
						if (!verilog::fpga_project_settings::format_safe_package_flag(cfg.package, safe_pkg, pkg_err)) {
							set_failure(ctx, std::format("Invalid package: {}", pkg_err));
							return std::format("Error: Invalid `package` in project configuration: {}", pkg_err);
						}
						base_pnr_args += " " + safe_pkg;
					}
					if (!cfg.pcf_file.empty()) {
						std::string safe_pcf;
						std::string pcf_err;
						if (!ctx.fs_security.validate_access(cfg.pcf_file, agentlib::access_type::read, safe_pcf, pcf_err) ||
						    !fs_utils::is_regular_file(safe_pcf)) {
							set_failure(ctx, std::format("Invalid pcf_file: {}", pcf_err.empty() ? "not a regular file" : pcf_err));
							return std::format("Error: Invalid `pcf_file` in project configuration: {}",
							                   pcf_err.empty() ? cfg.pcf_file : pcf_err);
						}
						base_pnr_args += " --lpf " + fs_utils::escape_shell_arg(safe_pcf);
					}
					if (cfg.freq_mhz > 0.0) {
						base_pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				} else if (is_xc7_target) {
					himb_dev = verilog::fpga_project_settings::resolve_himbaechel_xilinx_device(cfg.device, cfg.package);
					if (use_himbaechel_xc7) {
						base_pnr_args += " --device " + fs_utils::escape_shell_arg(himb_dev);
						if (!cfg.pcf_file.empty()) {
							std::string safe_pcf;
							std::string pcf_err;
							if (!ctx.fs_security.validate_access(cfg.pcf_file, agentlib::access_type::read, safe_pcf, pcf_err) ||
							    !fs_utils::is_regular_file(safe_pcf)) {
								set_failure(ctx, std::format("Invalid pcf_file: {}", pcf_err.empty() ? "not a regular file" : pcf_err));
								return std::format("Error: Invalid `pcf_file` in project configuration: {}",
								                   pcf_err.empty() ? cfg.pcf_file : pcf_err);
							}
							base_pnr_args += " -o " + fs_utils::escape_shell_arg("xdc=" + safe_pcf);
						} else {
							fs::path auto_pins = fs::path(tmp_dir) / std::format("compile_{}_autopins.py", target_mod);
							if (verilog::fpga_project_settings::generate_himbaechel_autopins_script(auto_pins.string())) {
								base_pnr_args += " --pre-pack " + fs_utils::escape_shell_arg(auto_pins.string());
							}
						}
					} else {
						base_pnr_args += " --chipdb " + fs_utils::escape_shell_arg(xc7_chipdb);
						if (!cfg.pcf_file.empty()) {
							std::string safe_pcf;
							std::string pcf_err;
							if (!ctx.fs_security.validate_access(cfg.pcf_file, agentlib::access_type::read, safe_pcf, pcf_err) ||
							    !fs_utils::is_regular_file(safe_pcf)) {
								set_failure(ctx, std::format("Invalid pcf_file: {}", pcf_err.empty() ? "not a regular file" : pcf_err));
								return std::format("Error: Invalid `pcf_file` in project configuration: {}",
								                   pcf_err.empty() ? cfg.pcf_file : pcf_err);
							}
							base_pnr_args += " --xdc " + fs_utils::escape_shell_arg(safe_pcf);
						} else {
							fs::path auto_xdc = fs::path(tmp_dir) / std::format("compile_{}_auto.xdc", target_mod);
							if (verilog::fpga_project_settings::generate_default_xilinx_xdc(
							        synth_json.string(), target_mod, auto_xdc.string())) {
								base_pnr_args += " --xdc " + fs_utils::escape_shell_arg(auto_xdc.string());
							}
						}
					}
					if (cfg.freq_mhz > 0.0) {
						base_pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				} else if (cfg.target == "generic") {
					base_pnr_args += " --uarch example";
					if (cfg.freq_mhz > 0.0) {
						base_pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				}

				std::string safe_extra_pnr;
				if (!cfg.nextpnr_args.empty()) {
					std::string cli_err;
					if (!verilog::fpga_project_settings::format_safe_cli_args(cfg.nextpnr_args, safe_extra_pnr, cli_err)) {
						set_failure(ctx, std::format("Invalid nextpnr_args: {}", cli_err));
						return std::format("Error: Invalid `nextpnr_args` in project configuration: {}", cli_err);
					}
				}
				const int num_seeds = std::clamp(args_.seeds, 1, 8);
				if (cfg.target == "ice40" || cfg.target == "ecp5" || use_himbaechel_xc7) {
					const size_t host_workers = std::max<size_t>(1, fs_utils::get_max_parallel_jobs());
					const size_t per_seed_threads =
					    std::clamp<size_t>(host_workers / static_cast<size_t>(num_seeds), 1, 16);
					if (safe_extra_pnr.find("--threads") == std::string::npos) {
						base_pnr_args += std::format(" --threads {}", per_seed_threads);
					}
					if (safe_extra_pnr.find("--parallel-refine") == std::string::npos) {
						base_pnr_args += " --parallel-refine";
					}
				}
				if (!safe_extra_pnr.empty()) {
					base_pnr_args += " " + safe_extra_pnr;
				}

				struct pnr_seed_run {
					int seed{1};
					bool ok{false};
					bool timing_pass{true};
					double score{-1.0};
					double worst_ach{0.0};
					double worst_con{0.0};
					std::string worst_dom;
					fs::path out_file;
					fs::path timing_json;
					std::string cmd;
					std::string raw_out;
					parsed_pnr_diagnostics diag;
					std::map<std::string, std::pair<double, double>> domain_fmax;
				};

				auto run_one_seed = [&](int seed_val, bool emit_progress) -> pnr_seed_run {
					pnr_seed_run res;
					res.seed = seed_val;
					std::error_code ec_local;
					res.timing_json = fs::path(tmp_dir) / std::format("compile_{}_s{}_timing.json", target_mod, seed_val);
					fs::remove(res.timing_json, ec_local);

					std::string seed_args = base_pnr_args;
					if (cfg.target == "ice40") {
						res.out_file = (num_seeds == 1)
						                   ? final_asc_file
						                   : (fs::path(tmp_dir) / std::format("compile_{}_s{}.asc", target_mod, seed_val));
						seed_args += " --asc " + fs_utils::escape_shell_arg(res.out_file.string());
					} else if (cfg.target == "ecp5") {
						res.out_file = (num_seeds == 1)
						                   ? final_cfg_file
						                   : (fs::path(tmp_dir) / std::format("compile_{}_s{}.config", target_mod, seed_val));
						seed_args += " --textcfg " + fs_utils::escape_shell_arg(res.out_file.string());
					} else if (want_fasm) {
						res.out_file = (num_seeds == 1)
						                   ? requested_fasm_file
						                   : (fs::path(tmp_dir) / std::format("compile_{}_s{}.fasm", target_mod, seed_val));
						if (use_himbaechel_xc7) {
							seed_args += " -o " + fs_utils::escape_shell_arg("fasm=" + res.out_file.string());
						} else {
							seed_args += " --fasm " + fs_utils::escape_shell_arg(res.out_file.string());
						}
					}

					res.cmd = std::format("{} {} --seed {} --report {}",
					                      fs_utils::escape_shell_arg(pnr_bin), seed_args, seed_val,
					                      fs_utils::escape_shell_arg(res.timing_json.string()));
					auto last_pnr_emit = std::chrono::steady_clock::now() - std::chrono::seconds(1);
					res.raw_out = fs_utils::execute_command_sync(
					    res.cmd,
					    args_.timeout_sec,
					    [&handle]() { return handle.is_cancelled(); },
					    [&handle, &last_pnr_emit, emit_progress](std::string_view line) {
						    if (!emit_progress) return;
						    std::string status = verilog::nextpnr_timing_analyzer::parse_nextpnr_progress_line(line);
						    if (status.empty()) return;
						    auto now = std::chrono::steady_clock::now();
						    if (now - last_pnr_emit < std::chrono::milliseconds(250)) return;
						    last_pnr_emit = now;
						    handle.set_progress(0, 1, std::format("PnR: {}", status));
					    });

					res.diag = parse_nextpnr_output(res.raw_out);
					res.ok = fs::exists(res.timing_json, ec_local) && res.diag.errors.empty();
					if (!res.ok && res.diag.errors.empty()) {
						if (res.raw_out.find("Command timed out after ") != std::string::npos) {
							res.diag.errors.push_back(std::format("nextpnr timed out after {}s (raise timeout_sec if needed)", args_.timeout_sec));
						} else if (res.raw_out.find("Command cancelled") != std::string::npos) {
							res.diag.errors.push_back("nextpnr was cancelled");
						} else {
							res.diag.errors.push_back(std::format("nextpnr exited without writing timing report (see {})", args_.requested_output_file));
						}
					}

					if (fs::exists(res.timing_json, ec_local)) {
						mapped_file mf;
						std::string map_err;
						if (mf.open(res.timing_json.string(), map_err, /*populate=*/true)) {
							try {
								nlohmann::json tj = nlohmann::json::parse(mf.string_view());
								if (tj.contains("fmax") && tj["fmax"].is_object()) {
									for (const auto &[dom, f_obj] : tj["fmax"].items()) {
										if (f_obj.is_object() && f_obj.contains("achieved") && f_obj["achieved"].is_number()) {
											double ach = f_obj["achieved"].get<double>();
											double con = (f_obj.contains("constraint") && f_obj["constraint"].is_number())
											             ? f_obj["constraint"].get<double>()
											             : cfg.freq_mhz;
											res.domain_fmax[dom] = {ach, con};
										}
									}
								}
							} catch (...) {
							}
						}
					}

					// Score by worst-case clock ratio (achieved/constraint) across all domains
					double worst_ratio = std::numeric_limits<double>::infinity();
					for (const auto &[dom, fpair] : res.domain_fmax) {
						const double ach = fpair.first;
						const double con = fpair.second;
						if (con > 0.0 && ach < con) {
							res.timing_pass = false;
						}
						const double ratio = (con > 0.0) ? (ach / con) : ach;
						if (ratio < worst_ratio) {
							worst_ratio = ratio;
							res.worst_dom = dom;
							res.worst_ach = ach;
							res.worst_con = con;
						}
					}
					if (std::isfinite(worst_ratio)) {
						res.score = worst_ratio;
					}
					return res;
				};

				std::vector<pnr_seed_run> seed_runs;
				if (num_seeds == 1) {
					seed_runs.push_back(run_one_seed(args_.seed, /*emit_progress=*/true));
				} else {
					handle.set_progress(0, num_seeds, std::format("PnR: running {} seeds ({}..{}) in parallel",
					                                              num_seeds, args_.seed, args_.seed + num_seeds - 1));
					std::vector<std::future<pnr_seed_run>> futs;
					futs.reserve(static_cast<size_t>(num_seeds));
					for (int i = 0; i < num_seeds; ++i) {
						const int s = args_.seed + i;
						futs.push_back(std::async(std::launch::async, [&, s]() {
							return run_one_seed(s, /*emit_progress=*/false);
						}));
					}
					for (auto &f : futs) {
						seed_runs.push_back(f.get());
					}
				}

				// Pick winning seed: passing PnR > passing timing > highest score > lowest seed
				size_t best_idx = 0;
				for (size_t i = 1; i < seed_runs.size(); ++i) {
					const auto &a = seed_runs[best_idx];
					const auto &b = seed_runs[i];
					bool b_better = false;
					if (b.ok != a.ok) {
						b_better = b.ok;
					} else if (b.timing_pass != a.timing_pass) {
						b_better = b.timing_pass;
					} else if (b.score != a.score) {
						b_better = b.score > a.score;
					}
					if (b_better) {
						best_idx = i;
					}
				}

				const auto &winner = seed_runs[best_idx];
				winning_seed = winner.seed;
				p_diag = winner.diag;
				domain_fmax = winner.domain_fmax;
				pnr_ok = winner.ok;

				// Promote winning seed's output artifact to canonical path & clean up losing seed temps
				if (num_seeds > 1) {
					fs::path canonical_out;
					if (cfg.target == "ice40") canonical_out = final_asc_file;
					else if (cfg.target == "ecp5") canonical_out = final_cfg_file;
					else if (want_fasm) canonical_out = requested_fasm_file;

					if (!canonical_out.empty() && !winner.out_file.empty() && fs::exists(winner.out_file, ec_rm)) {
						fs::remove(canonical_out, ec_rm);
						ec_rm.clear();
						fs::rename(winner.out_file, canonical_out, ec_rm);
						if (ec_rm) {
							ec_rm.clear();
							fs::copy_file(winner.out_file, canonical_out, fs::copy_options::overwrite_existing, ec_rm);
							fs::remove(winner.out_file, ec_rm);
						}
					}
					for (size_t i = 0; i < seed_runs.size(); ++i) {
						if (i != best_idx && !seed_runs[i].out_file.empty()) {
							fs::remove(seed_runs[i].out_file, ec_rm);
						}
					}

					// Build compact Multi-Seed PnR Summary table
					multi_seed_summary_md = std::format("## Multi-Seed PnR Summary ({} seeds, winner: Seed {})\n\n",
					                                    num_seeds, winning_seed);
					multi_seed_summary_md += "| Seed | Status | Worst Clock Domain | Achieved | Target | Winner |\n";
					multi_seed_summary_md += "| ---: | :--- | :--- | ---: | ---: | :---: |\n";
					for (size_t i = 0; i < seed_runs.size(); ++i) {
						const auto &r = seed_runs[i];
						std::string st = !r.ok ? "FAIL" : (r.timing_pass ? "PASS" : "TIMING");
						std::string dom_col = r.worst_dom.empty() ? "—" : std::format("`{}`", r.worst_dom);
						std::string ach_col = r.worst_dom.empty() ? "—" : std::format("{:.2f} MHz", r.worst_ach);
						std::string con_col = (r.worst_con > 0.0) ? std::format("{:.1f} MHz", r.worst_con) : "—";
						multi_seed_summary_md += std::format("| {} | {} | {} | {} | {} | {} |\n",
						                                     r.seed, st, dom_col, ach_col, con_col,
						                                     (i == best_idx) ? "**YES**" : "");
					}
				}

				for (const auto &r : seed_runs) {
					combined_raw_log += "================================================================================\n";
					combined_raw_log += std::format("=== Stage 3: nextpnr Place-and-Route ({}, Seed {})\n", target_mod, r.seed);
					combined_raw_log += "=== Command: " + r.cmd + "\n";
					combined_raw_log += "================================================================================\n";
					combined_raw_log += r.raw_out + "\n";
				}
				if (is_xc7_target) {
					xdc_hints_md = verilog::fpga_project_settings::format_xdc_unsupported_hints(winner.raw_out);
					if (!requested_fasm_file.empty() && fs::exists(requested_fasm_file, ec_rm)) {
						fasm_output_path = requested_fasm_file.string();
					}
				}

				// =========================================================================
				// Stage 4: Optional Post-FASM Hook & Bitstream Packing (`emit_bitstream`)
				// =========================================================================
				if (pnr_ok && args_.emit_bitstream) {
					bitstream_ran = true;
					fs::path bit_dir = fs::path(project_root) / "build";
					std::error_code bit_ec;
					fs::create_directories(bit_dir, bit_ec);

					if (is_xc7_target) {
						if (fasm_output_path.empty() || !fs::is_regular_file(fasm_output_path, bit_ec)) {
							bitstream_ok = false;
							bitstream_errors.push_back("nextpnr did not produce a `.fasm` file for XC7 bitstream packing.");
						}

						// 4a. Optional board-specific post_fasm_script hook (fail-closed)
						if (bitstream_ok && !cfg.post_fasm_script.empty()) {
							std::string safe_script;
							std::string script_err;
							if (!ctx.fs_security.validate_access(cfg.post_fasm_script, agentlib::access_type::read, safe_script, script_err) ||
							    !fs_utils::is_regular_file(safe_script) ||
							    !fs_utils::is_path_within_root(safe_script, project_root)) {
								bitstream_ok = false;
								bitstream_errors.push_back(std::format(
								    "Invalid `post_fasm_script` (`{}`): {}", cfg.post_fasm_script,
								    script_err.empty() ? "must be a regular file inside the workspace" : script_err));
							} else {
								handle.set_progress(0, 1, "Bitstream: running post_fasm_script");
								std::string hook_cmd = std::format(
								    "cd {} && PART={} bash {} {} && printf '\\n__TURBOSTAR_OK__\\n'",
								    fs_utils::escape_shell_arg(project_root),
								    fs_utils::escape_shell_arg(himb_dev),
								    fs_utils::escape_shell_arg(safe_script),
								    fs_utils::escape_shell_arg(fasm_output_path));
								std::string hook_out = fs_utils::execute_command_sync(
								    hook_cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
								combined_raw_log += "================================================================================\n";
								combined_raw_log += "=== Stage 4a: post_fasm_script (" + cfg.post_fasm_script + ")\n";
								combined_raw_log += "=== Command: " + hook_cmd + "\n";
								combined_raw_log += "================================================================================\n";
								combined_raw_log += hook_out + "\n";
								if (hook_out.find("__TURBOSTAR_OK__") == std::string::npos) {
									bitstream_ok = false;
									std::string snippet = hook_out;
									if (snippet.size() > 600) snippet = snippet.substr(snippet.size() - 600);
									bitstream_errors.push_back(std::format(
									    "`post_fasm_script` (`{}`) failed (aborted before bitstream packing): {}",
									    cfg.post_fasm_script, snippet));
								}
							}
						}

						// 4b. fasm2frames + xc7frames2bit
						if (bitstream_ok) {
							const std::string &f2f = sys_tools.fasm2frames_path;
							const std::string &f2b = sys_tools.xc7frames2bit_path;
							const std::string db_root = !cfg.prjxray_db.empty() ? cfg.prjxray_db : sys_tools.prjxray_db_dir;
							std::string family_db;
							std::string part_yaml;
							if (f2f.empty()) {
								bitstream_ok = false;
								bitstream_errors.push_back("`fasm2frames` not found (install Project X-Ray or set `PRJXRAY_DIR`).");
							}
							if (f2b.empty()) {
								bitstream_ok = false;
								bitstream_errors.push_back("`xc7frames2bit` not found in PATH.");
							}
							if (db_root.empty() ||
							    !verilog::fpga_project_settings::resolve_prjxray_family_db(db_root, himb_dev, family_db, part_yaml)) {
								bitstream_ok = false;
								bitstream_errors.push_back(std::format(
								    "Project X-Ray database `part.yaml` not found for `{}` (db_root: `{}`; set `fpga.prjxray_db` or `$PRJXRAY_DB`).",
								    himb_dev, db_root.empty() ? "<unset>" : db_root));
							}

							if (bitstream_ok) {
								fs::path frames_file = fs::path(tmp_dir) / std::format("compile_{}.frames", target_mod);
								fs::path bit_file = bit_dir / std::format("{}.bit", target_mod);
								fs::remove(frames_file, bit_ec);
								fs::remove(bit_file, bit_ec);

								handle.set_progress(0, 1, "Bitstream: fasm2frames");
								std::string f2f_cmd;
								if (f2f.ends_with(".py")) {
									const std::string prjxray_root = fs::path(f2f).parent_path().parent_path().string();
									const std::string args_tail = std::format(
									    "{} --part {} --db-root {} {} {}",
									    fs_utils::escape_shell_arg(f2f),
									    fs_utils::escape_shell_arg(himb_dev),
									    fs_utils::escape_shell_arg(family_db),
									    fs_utils::escape_shell_arg(fasm_output_path),
									    fs_utils::escape_shell_arg(frames_file.string()));
									f2f_cmd = std::format(
									    "if PYTHONPATH={} python3 -c 'import fasm' >/dev/null 2>&1; then "
									    "PYTHONPATH={} python3 {}; "
									    "elif command -v uv >/dev/null 2>&1; then "
									    "PYTHONPATH={} uv run --with fasm --with simplejson --with pyyaml --with intervaltree python3 {}; "
									    "else echo 'ERROR: python3 fasm module and uv are both missing' >&2; exit 1; fi && printf '\\n__TURBOSTAR_OK__\\n'",
									    fs_utils::escape_shell_arg(prjxray_root),
									    fs_utils::escape_shell_arg(prjxray_root), args_tail,
									    fs_utils::escape_shell_arg(prjxray_root), args_tail);
								} else {
									f2f_cmd = std::format(
									    "{} --part {} --db-root {} {} {} && printf '\\n__TURBOSTAR_OK__\\n'",
									    fs_utils::escape_shell_arg(f2f),
									    fs_utils::escape_shell_arg(himb_dev),
									    fs_utils::escape_shell_arg(family_db),
									    fs_utils::escape_shell_arg(fasm_output_path),
									    fs_utils::escape_shell_arg(frames_file.string()));
								}
								std::string f2f_out = fs_utils::execute_command_sync(
								    f2f_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
								combined_raw_log += "================================================================================\n";
								combined_raw_log += "=== Stage 4b: fasm2frames (" + himb_dev + ")\n";
								combined_raw_log += "=== Command: " + f2f_cmd + "\n";
								combined_raw_log += "================================================================================\n";
								combined_raw_log += f2f_out + "\n";
								if (f2f_out.find("__TURBOSTAR_OK__") == std::string::npos || !fs::is_regular_file(frames_file, bit_ec)) {
									bitstream_ok = false;
									bitstream_errors.push_back(std::format("`fasm2frames` failed (see `{}` for details).", args_.requested_output_file));
								} else {
									handle.set_progress(0, 1, "Bitstream: xc7frames2bit");
									std::string f2b_cmd = std::format(
									    "{} --part_file {} --part_name {} --frm_file {} --output_file {} && printf '\\n__TURBOSTAR_OK__\\n'",
									    fs_utils::escape_shell_arg(f2b),
									    fs_utils::escape_shell_arg(part_yaml),
									    fs_utils::escape_shell_arg(himb_dev),
									    fs_utils::escape_shell_arg(frames_file.string()),
									    fs_utils::escape_shell_arg(bit_file.string()));
									std::string f2b_out = fs_utils::execute_command_sync(
									    f2b_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
									combined_raw_log += "================================================================================\n";
									combined_raw_log += "=== Stage 4c: xc7frames2bit (" + himb_dev + ")\n";
									combined_raw_log += "=== Command: " + f2b_cmd + "\n";
									combined_raw_log += "================================================================================\n";
									combined_raw_log += f2b_out + "\n";
									if (f2b_out.find("__TURBOSTAR_OK__") == std::string::npos || !fs::is_regular_file(bit_file, bit_ec)) {
										bitstream_ok = false;
										bitstream_errors.push_back(std::format("`xc7frames2bit` failed (see `{}` for details).", args_.requested_output_file));
									} else {
										bitstream_output_path = bit_file.string();
										bitstream_size_bytes = fs::file_size(bit_file, bit_ec);
									}
								}
							}
						}
					} else if (cfg.target == "ice40") {
						if (sys_tools.icepack_path.empty()) {
							bitstream_ok = false;
							bitstream_errors.push_back("`icepack` not found in PATH for iCE40 bitstream packing.");
						} else {
							fs::path bin_file = bit_dir / std::format("{}.bin", target_mod);
							std::string cmd = std::format("{} {} {} && printf '\\n__TURBOSTAR_OK__\\n'",
							                              fs_utils::escape_shell_arg(sys_tools.icepack_path),
							                              fs_utils::escape_shell_arg(final_asc_file.string()),
							                              fs_utils::escape_shell_arg(bin_file.string()));
							std::string pack_out = fs_utils::execute_command_sync(
							    cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
							combined_raw_log += "=== Stage 4: icepack ===\n" + pack_out + "\n";
							if (pack_out.find("__TURBOSTAR_OK__") == std::string::npos || !fs::is_regular_file(bin_file, bit_ec)) {
								bitstream_ok = false;
								bitstream_errors.push_back("`icepack` failed to pack iCE40 bitstream.");
							} else {
								bitstream_output_path = bin_file.string();
								bitstream_size_bytes = fs::file_size(bin_file, bit_ec);
							}
						}
					} else if (cfg.target == "ecp5") {
						if (sys_tools.ecppack_path.empty()) {
							bitstream_ok = false;
							bitstream_errors.push_back("`ecppack` not found in PATH for ECP5 bitstream packing.");
						} else {
							fs::path bit_file = bit_dir / std::format("{}.bit", target_mod);
							std::string cmd = std::format("{} {} {} && printf '\\n__TURBOSTAR_OK__\\n'",
							                              fs_utils::escape_shell_arg(sys_tools.ecppack_path),
							                              fs_utils::escape_shell_arg(final_cfg_file.string()),
							                              fs_utils::escape_shell_arg(bit_file.string()));
							std::string pack_out = fs_utils::execute_command_sync(
							    cmd, std::min(args_.timeout_sec, 120), [&handle]() { return handle.is_cancelled(); });
							combined_raw_log += "=== Stage 4: ecppack ===\n" + pack_out + "\n";
							if (pack_out.find("__TURBOSTAR_OK__") == std::string::npos || !fs::is_regular_file(bit_file, bit_ec)) {
								bitstream_ok = false;
								bitstream_errors.push_back("`ecppack` failed to pack ECP5 bitstream.");
							} else {
								bitstream_output_path = bit_file.string();
								bitstream_size_bytes = fs::file_size(bit_file, bit_ec);
							}
						}
					} else {
						bitstream_ok = false;
						bitstream_errors.push_back(std::format("`emit_bitstream=true` is not supported for target `{}`.", cfg.target));
					}
				}
			}
		}
	}

	auto t_total_end = std::chrono::steady_clock::now();
	double elapsed_s = std::chrono::duration<double>(t_total_end - t_total_start).count();

	std::string log_err;
	std::string sidecar_uri = persist_compile_logs(combined_raw_log, log_err);
	size_t total_lines = count_log_lines(combined_raw_log);

	std::string stages_str;
	if (verilator_ran) {
		stages_str += "Verilator Lint";
	}
	if (!stages_str.empty()) {
		stages_str += " + ";
	}
	stages_str += "Yosys Synthesis";
	if (pnr_ran) {
		stages_str += " + nextpnr Place-and-Route";
	}
	if (bitstream_ran) {
		stages_str += " + Bitstream Pack";
	}

	const bool all_ok = pnr_ok && bitstream_ok;
	const std::string status_label = !pnr_ok          ? "FAILED (nextpnr Place-and-Route)"
	                                 : !bitstream_ok  ? "FAILED (Bitstream Pack / Post-FASM)"
	                                                  : "PASSED";
	std::string out = std::format("# Verilog Compile Report: `{}`\n\n", target_mod);
	out += std::format("- **Status**: **{}** ({}, {:.2f}s)\n", status_label, stages_str, elapsed_s);
	out += std::format("- **Target Scope**: {}\n", scope_summary);
	out += std::format("- **Full Log**: `fs_read_lines(path=\"{}\")` ({} lines, {} bytes; latest also at `{}`)\n",
	                   sidecar_uri, total_lines, combined_raw_log.size(), display_log_uri);

	// Design Health & Diagnostics
	// Separate confirmed combinational loops from abc9-internal SCC notes when Yosys's final
	// `check` pass reported 0 problems (avoiding false-alarming on healthy RTL).
	std::vector<yosys_scc_entry> critical_scc_entries;
	std::vector<scc_attribution> critical_scc_attrs;
	std::vector<yosys_scc_entry> abc9_note_entries;
	std::vector<scc_attribution> abc9_note_attrs;
	for (size_t i = 0; i < y_diag.scc_entries.size(); ++i) {
		const auto &entry = y_diag.scc_entries[i];
		const scc_attribution attr = (i < scc_attributions.size()) ? scc_attributions[i] : scc_attribution{};
		if (entry.from_abc9_internal && y_diag.check_pass_clean) {
			abc9_note_entries.push_back(entry);
			abc9_note_attrs.push_back(attr);
		} else {
			critical_scc_entries.push_back(entry);
			critical_scc_attrs.push_back(attr);
		}
	}

	size_t corr_warnings = v_diag.correctness_warnings.size() + y_diag.warnings.size() + p_diag.warnings.size();
	std::string loop_summary = std::format("{} combinational loop(s)", critical_scc_entries.size());
	if (!abc9_note_entries.empty()) {
		loop_summary += std::format(" ({} abc9-internal SCC note; final check: 0 problems)", abc9_note_entries.size());
	}
	out += std::format("- **Diagnostics Summary**: {} error(s), {} correctness/synthesis warning(s), {} style/unused note(s), {} inferred latch note(s), {}\n",
	                   p_diag.errors.size() + bitstream_errors.size(), corr_warnings, v_diag.style_warnings.size(), y_diag.latch_notes.size(), loop_summary);

	if (!fasm_output_path.empty()) {
		out += std::format("- **FASM Output**: `{}`\n", fasm_output_path);
	}
	if (!bitstream_output_path.empty()) {
		out += std::format("- **Bitstream Output**: `{}` ({} bytes)\n", bitstream_output_path, bitstream_size_bytes);
		if (!sys_tools.openfpgaloader_path.empty()) {
			out += std::format("- **Program Hint**: `openFPGALoader -b <board> {}`\n", bitstream_output_path);
		}
	}
	if (!xdc_hints_md.empty()) {
		out += "\n" + xdc_hints_md;
	}

	if (!p_diag.errors.empty()) {
		out += "\n## Place-and-Route Errors\n\n";
		for (const auto &e : p_diag.errors) {
			out += std::format("- `{}`\n", e);
		}
	}
	if (!bitstream_errors.empty()) {
		out += "\n## Bitstream / Post-FASM Errors\n\n";
		for (const auto &e : bitstream_errors) {
			out += std::format("- {}\n", e);
		}
	}

	if (!critical_scc_entries.empty() || !y_diag.latch_notes.empty()) {
		out += "\n## Critical Synthesis Hazards\n\n";
		if (!critical_scc_entries.empty()) {
			out += format_scc_diagnostics_markdown(critical_scc_entries, critical_scc_attrs, sidecar_uri, y_diag.check_pass_clean);
		}
		for (const auto &latch : y_diag.latch_notes) {
			out += std::format("- **Inferred Latch**: `{}`\n", latch);
		}
	}

	if (!abc9_note_entries.empty()) {
		out += "\n## Synthesis Notes (abc9-internal SCC; final check: 0 problems)\n\n";
		out += format_scc_diagnostics_markdown(abc9_note_entries, abc9_note_attrs, sidecar_uri, /*check_pass_clean=*/true);
	}

	out += format_categorized_warnings(v_diag, y_diag.warnings, p_diag.warnings, args_.requested_output_file);
	if (args_.style) {
		out += format_style_diagnostics_markdown(style_diag, sidecar_uri);
	}

	if (!y_diag.stat_block.empty()) {
		out += std::format("\n## Synthesis Cell Statistics (`{}`)\n\n```text\n{}```\n", target_mod, y_diag.stat_block);
	}

	if (!multi_seed_summary_md.empty()) {
		out += "\n" + multi_seed_summary_md;
	}

	if (pnr_ran && (!p_diag.utilization.empty() || !domain_fmax.empty())) {
		out += std::format("\n## Place-and-Route Utilization & Timing (Seed {})\n\n", winning_seed);
		for (const auto &[dom, fpair] : domain_fmax) {
			double ach = fpair.first;
			double con = fpair.second;
			if (con > 0.0) {
				out += std::format("- **Clock `{}`**: **{:.2f} MHz** (target: {:.1f} MHz — **{}**)\n",
				                   dom, ach, con, (ach >= con) ? "PASS" : "TIMING VIOLATION");
			} else {
				out += std::format("- **Clock `{}`**: **{:.2f} MHz**\n", dom, ach);
			}
		}
		for (const auto &u : p_diag.utilization) {
			out += std::format("- {}\n", u);
		}
	}

	if (!pnr_skip_guidance.empty()) {
		out += "\n## Physical Place-and-Route Skipped\n\n";
		out += pnr_skip_guidance + "\n";
	}

	if (!all_ok) {
		out_ok = false;
		out_summary = !pnr_ok ? "nextpnr place-and-route failed" : "Bitstream generation failed";
		set_failure(ctx, out_summary);
	} else {
		out_ok = true;
		out_summary = "Compilation succeeded";
		set_success(ctx, out_summary);
	}
	return out;
}

} // namespace tools
