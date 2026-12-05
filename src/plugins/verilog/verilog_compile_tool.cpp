#include "plugins/verilog/verilog_compile_tool.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <span>
#include <sstream>
#include <vector>
#include "fs_utils.h"
#include "mapped_file.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_design_vfs.h"
#include "plugins/verilog/verilog_module_scanner.h"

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
	std::vector<std::string> loop_notes;
	std::string stat_block;
};

bool is_yosys_loop_diagnostic(std::string_view line) noexcept
{
	if (line.find("Executing SCC pass") != std::string_view::npos ||
	    line.find("Generating RTLIL representation") != std::string_view::npos ||
	    line.find("SCC_BREAKER") != std::string_view::npos) {
		return false;
	}
	if (line.find("Found logic loop") != std::string_view::npos ||
	    line.find("Found an SCC:") != std::string_view::npos) {
		return true;
	}
	size_t found_pos = line.find("Found ");
	if (found_pos != std::string_view::npos &&
	    (line.find("SCC", found_pos) != std::string_view::npos ||
	     line.find("scc", found_pos) != std::string_view::npos)) {
		size_t num_pos = found_pos + 6;
		if (num_pos < line.size() && line[num_pos] >= '1' && line[num_pos] <= '9') {
			return true;
		}
	}
	return false;
}

parsed_yosys_diagnostics parse_yosys_output(std::string_view raw_out, std::string_view target_mod)
{
	parsed_yosys_diagnostics res;
	std::set<std::string> seen_err;
	std::set<std::string> seen_warn;

	std::istringstream iss{std::string(raw_out)};
	std::string line;
	bool in_stat_block = false;
	std::string target_header = std::format("=== {} ===", target_mod);
	std::vector<std::string> stat_lines;

	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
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

		if (is_yosys_loop_diagnostic(line)) {
			std::string trimmed = line;
			while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
				trimmed.erase(trimmed.begin());
			}
			if (!trimmed.empty()) {
				res.loop_notes.push_back(trimmed);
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
	if (sources.empty() && !args_.safe_file.empty()) {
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

	// Filter RTL sources to the transitive submodule hierarchy of target_mod (plus any package-only files)
	// so compiling a leaf module does not parse or emit warnings from unrelated modules in the workspace.
	auto all_mods = verilog::verilog_module_scanner::discover_modules_in_files(sources);
	auto hier_mods = verilog::verilog_module_scanner::discover_submodule_hierarchy(target_mod, sources);
	std::set<std::string> hier_mod_set(hier_mods.begin(), hier_mods.end());

	std::set<std::string> files_with_any_module;
	std::set<std::string> files_with_hier_module;
	for (const auto &dm : all_mods) {
		files_with_any_module.insert(dm.source_file);
		if (hier_mod_set.contains(dm.module_name)) {
			files_with_hier_module.insert(dm.source_file);
		}
	}

	std::vector<std::string> active_sources;
	if (!files_with_hier_module.empty()) {
		for (const auto &src : sources) {
			if (files_with_hier_module.contains(src) || !files_with_any_module.contains(src)) {
				active_sources.push_back(src);
			}
		}
	} else if (!args_.safe_file.empty()) {
		active_sources.push_back(args_.safe_file);
		for (const auto &src : sources) {
			if (!files_with_any_module.contains(src) && src != args_.safe_file) {
				active_sources.push_back(src);
			}
		}
	} else {
		active_sources = sources;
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

	// =========================================================================
	// Stage 1: Semantic / Syntax Lint (Verilator primary, iverilog fallback)
	// =========================================================================
	parsed_verilator_diagnostics v_diag;
	bool verilator_ran = false;
	std::string lint_tool_name = "Verilator";
	if (!verilator_bin.empty()) {
		verilator_ran = true;
		std::string v_cmd = std::format("{} --lint-only -Wall --Wno-fatal -Wno-DECLFILENAME -Wno-EOFNEWLINE --timing --top-module {}",
		                                fs_utils::escape_shell_arg(verilator_bin),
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
		std::string iv_cmd = std::format("{} -g2012 -tnull -Wall -s {}",
		                                 fs_utils::escape_shell_arg(iverilog_bin),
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

	std::string synth_pass;
	if (cfg.target == "ice40") {
		synth_pass = "synth_ice40";
		if (!safe_yosys_args.empty()) {
			synth_pass += " " + safe_yosys_args;
		} else {
			synth_pass += " -abc9";
		}
		synth_pass += std::format(" -top {} -json {}; check", target_mod, safe_synth_json);
	} else if (cfg.target == "ecp5") {
		synth_pass = "synth_ecp5";
		if (!safe_yosys_args.empty()) {
			synth_pass += " " + safe_yosys_args;
		} else {
			synth_pass += " -abc9";
		}
		synth_pass += std::format(" -top {} -json {}; check", target_mod, safe_synth_json);
	} else {
		synth_pass = std::format("synth -top {}; check; stat; write_json {}", target_mod, safe_synth_json);
	}
	std::string yosys_cmd = fs_utils::escape_shell_arg(yosys_bin) + " -p " + fs_utils::escape_shell_arg(synth_pass);
	for (const auto &src : active_sources) {
		yosys_cmd += " " + fs_utils::escape_shell_arg(src);
	}

	std::string y_out = fs_utils::execute_command_sync(yosys_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });
	combined_raw_log += "================================================================================\n";
	combined_raw_log += "=== Stage 2: Yosys Synthesis (" + target_mod + ")\n";
	combined_raw_log += "=== Command: " + yosys_cmd + "\n";
	combined_raw_log += "================================================================================\n";
	combined_raw_log += y_out + "\n";

	parsed_yosys_diagnostics y_diag = parse_yosys_output(y_out, target_mod);
	bool yosys_ok = fs::exists(synth_json) && y_diag.errors.empty();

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
	parsed_pnr_diagnostics p_diag;
	std::map<std::string, std::pair<double, double>> domain_fmax; // domain -> (achieved_mhz, constraint_mhz)

	if (run_pnr) {
		std::vector<std::string> missing;
		if (!verilog::fpga_project_settings::is_complete(cfg, missing)) {
			pnr_skip_guidance = verilog::fpga_project_settings::format_guidance(project_root, cfg, sys_tools, pcfs);
		} else {
			std::string pnr_tool_name = (cfg.target == "ice40") ? "nextpnr-ice40" :
			                            (cfg.target == "ecp5") ? "nextpnr-ecp5" : "nextpnr-generic";
			std::string pnr_bin = (cfg.target == "ice40") ? sys_tools.nextpnr_ice40_path :
			                      (cfg.target == "ecp5") ? sys_tools.nextpnr_ecp5_path : sys_tools.nextpnr_generic_path;
			if (pnr_bin.empty()) {
				pnr_bin = fs_utils::find_executable(pnr_tool_name);
			}
			if (pnr_bin.empty()) {
				pnr_skip_guidance = std::format("> **Note**: `{}` is not installed in PATH; skipped physical place-and-route.\n", pnr_tool_name);
			} else {
				pnr_ran = true;
				fs::path asc_file = fs::path(tmp_dir) / std::format("compile_{}_out.asc", target_mod);
				fs::path timing_json = fs::path(tmp_dir) / std::format("compile_{}_timing.json", target_mod);
				fs::remove(timing_json, ec_rm);

				std::string pnr_args = "--json " + fs_utils::escape_shell_arg(synth_json.string());
				if (cfg.target == "ice40") {
					pnr_args += " --asc " + fs_utils::escape_shell_arg(asc_file.string());
					pnr_args += " --placer heap";
					if (!cfg.device.empty()) {
						std::string safe_dev;
						std::string dev_err;
						if (!verilog::fpga_project_settings::format_safe_device_flag(cfg.device, safe_dev, dev_err)) {
							set_failure(ctx, std::format("Invalid device: {}", dev_err));
							return std::format("Error: Invalid `device` in project configuration: {}", dev_err);
						}
						pnr_args += " " + safe_dev;
					} else {
						pnr_args += " --hx8k";
					}
					if (!cfg.package.empty()) {
						std::string safe_pkg;
						std::string pkg_err;
						if (!verilog::fpga_project_settings::format_safe_package_flag(cfg.package, safe_pkg, pkg_err)) {
							set_failure(ctx, std::format("Invalid package: {}", pkg_err));
							return std::format("Error: Invalid `package` in project configuration: {}", pkg_err);
						}
						pnr_args += " " + safe_pkg;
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
						pnr_args += " --pcf " + fs_utils::escape_shell_arg(safe_pcf);
					}
					if (cfg.freq_mhz > 0.0) {
						pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				} else if (cfg.target == "generic") {
					pnr_args += " --uarch example";
					if (cfg.freq_mhz > 0.0) {
						pnr_args += std::format(" --freq {:.1f}", cfg.freq_mhz);
					}
				}

				if (!cfg.nextpnr_args.empty()) {
					std::string safe_extra_pnr;
					std::string cli_err;
					if (!verilog::fpga_project_settings::format_safe_cli_args(cfg.nextpnr_args, safe_extra_pnr, cli_err)) {
						set_failure(ctx, std::format("Invalid nextpnr_args: {}", cli_err));
						return std::format("Error: Invalid `nextpnr_args` in project configuration: {}", cli_err);
					}
					if (!safe_extra_pnr.empty()) {
						pnr_args += " " + safe_extra_pnr;
					}
				}

				std::string full_pnr_cmd = std::format("{} {} --seed 1 --report {}",
				                                       fs_utils::escape_shell_arg(pnr_bin), pnr_args,
				                                       fs_utils::escape_shell_arg(timing_json.string()));
				std::string p_out = fs_utils::execute_command_sync(full_pnr_cmd, args_.timeout_sec, [&handle]() { return handle.is_cancelled(); });

				combined_raw_log += "================================================================================\n";
				combined_raw_log += "=== Stage 3: nextpnr Place-and-Route (" + target_mod + ")\n";
				combined_raw_log += "=== Command: " + full_pnr_cmd + "\n";
				combined_raw_log += "================================================================================\n";
				combined_raw_log += p_out + "\n";

				p_diag = parse_nextpnr_output(p_out);
				pnr_ok = fs::exists(timing_json) && p_diag.errors.empty();
				if (!pnr_ok && p_diag.errors.empty()) {
					if (p_out.find("Command timed out after ") != std::string::npos) {
						p_diag.errors.push_back(std::format("nextpnr timed out after {}s (raise timeout_sec if needed)", args_.timeout_sec));
					} else if (p_out.find("Command cancelled") != std::string::npos) {
						p_diag.errors.push_back("nextpnr was cancelled");
					} else {
						p_diag.errors.push_back(std::format("nextpnr exited without writing timing report (see {})", args_.requested_output_file));
					}
				}

				if (fs::exists(timing_json)) {
					mapped_file mf;
					std::string map_err;
					if (mf.open(timing_json.string(), map_err, /*populate=*/true)) {
						try {
							nlohmann::json tj = nlohmann::json::parse(mf.string_view());
							if (tj.contains("fmax") && tj["fmax"].is_object()) {
								for (const auto &[dom, f_obj] : tj["fmax"].items()) {
									if (f_obj.is_object() && f_obj.contains("achieved") && f_obj["achieved"].is_number()) {
										double ach = f_obj["achieved"].get<double>();
										double con = (f_obj.contains("constraint") && f_obj["constraint"].is_number())
										             ? f_obj["constraint"].get<double>()
										             : cfg.freq_mhz;
										domain_fmax[dom] = {ach, con};
									}
								}
							}
						} catch (...) {
						}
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

	std::string out = std::format("# Verilog Compile Report: `{}`\n\n", target_mod);
	out += std::format("- **Status**: **{}** ({}, {:.2f}s)\n", pnr_ok ? "PASSED" : "FAILED (nextpnr Place-and-Route)", stages_str, elapsed_s);
	out += std::format("- **Target Scope**: {}\n", scope_summary);
	out += std::format("- **Full Log**: `fs_read_lines(path=\"{}\")` ({} lines, {} bytes; latest also at `{}`)\n",
	                   sidecar_uri, total_lines, combined_raw_log.size(), display_log_uri);

	// Design Health & Diagnostics
	size_t corr_warnings = v_diag.correctness_warnings.size() + y_diag.warnings.size() + p_diag.warnings.size();
	out += std::format("- **Diagnostics Summary**: {} error(s), {} correctness/synthesis warning(s), {} style/unused note(s), {} inferred latch note(s), {} combinational loop(s)\n",
	                   p_diag.errors.size(), corr_warnings, v_diag.style_warnings.size(), y_diag.latch_notes.size(), y_diag.loop_notes.size());

	if (!p_diag.errors.empty()) {
		out += "\n## Place-and-Route Errors\n\n";
		for (const auto &e : p_diag.errors) {
			out += std::format("- `{}`\n", e);
		}
	}

	if (!y_diag.loop_notes.empty() || !y_diag.latch_notes.empty()) {
		out += "\n## Critical Synthesis Hazards\n\n";
		for (const auto &loop : y_diag.loop_notes) {
			out += std::format("- **Combinational Loop**: `{}`\n", loop);
		}
		for (const auto &latch : y_diag.latch_notes) {
			out += std::format("- **Inferred Latch**: `{}`\n", latch);
		}
	}

	out += format_categorized_warnings(v_diag, y_diag.warnings, p_diag.warnings, args_.requested_output_file);
	if (args_.style) {
		out += format_style_diagnostics_markdown(style_diag, sidecar_uri);
	}

	if (!y_diag.stat_block.empty()) {
		out += std::format("\n## Synthesis Cell Statistics (`{}`)\n\n```text\n{}```\n", target_mod, y_diag.stat_block);
	}

	if (pnr_ran && (!p_diag.utilization.empty() || !domain_fmax.empty())) {
		out += "\n## Place-and-Route Utilization & Timing (Seed 1)\n\n";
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

	if (!pnr_ok) {
		out_ok = false;
		out_summary = "nextpnr place-and-route failed";
		set_failure(ctx, out_summary);
	} else {
		out_ok = true;
		out_summary = "Compilation succeeded";
		set_success(ctx, out_summary);
	}
	return out;
}

} // namespace tools
