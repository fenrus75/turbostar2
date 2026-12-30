#include "project_template_manager.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>
#include <fstream>
#include <map>
#include "fs_basics.h"
#include "project_templates_embedded.h"
#include "utf8.h"

namespace turbostar
{

project_template_manager &project_template_manager::get_instance()
{
	static project_template_manager instance;
	return instance;
}

std::vector<template_info> project_template_manager::get_available_templates() const
{
	return {
	    {"meson_cpp", "Meson + C++", "C++", "Meson", {"C++23", "C++20", "C++17"}, "C++23"},
	    {"meson_c", "Meson + C", "C", "Meson", {"C17", "C11", "C99"}, "C17"},
	    {"cmake_cpp", "CMake + C++", "C++", "CMake", {"C++23", "C++20", "C++17"}, "C++23"},
	    {"cmake_c", "CMake + C", "C", "CMake", {"C17", "C11", "C99"}, "C17"},
	    {"python_basic", "Python Application", "Python", "pyproject.toml", {"3.11+", "3.10", "3.9"}, "3.11+"},
	    {"cargo_rust", "Rust Cargo Application", "Rust", "Cargo", {"2021 Edition", "2018 Edition"}, "2021 Edition"},
	    {"systemverilog",
	     "SystemVerilog FPGA / RTL (Yosys + Verilator)",
	     "SystemVerilog",
	     "Yosys + Verilator",
	     {"IEEE 1800-2017", "IEEE 1800-2012", "IEEE 1800-2005"},
	     "IEEE 1800-2017"},
	};
}

const std::vector<language_preset_definition> &project_template_manager::get_language_presets()
{
	static const std::vector<language_preset_definition> presets = {
	    {"C++",
	     'C',
	     {{"C++23", '3'}, {"C++20", '0'}, {"C++17", '7'}, {"Other", 'r'}},
	     {{"Meson", 'M'}, {"CMake", 'K'}, {"Other", 'O'}},
	     "C++23",
	     "Meson"},
	    {"C",
	     'a',
	     {{"C17", '7'}, {"C11", '1'}, {"C99", '9'}, {"Other", 'r'}},
	     {{"Meson", 'M'}, {"CMake", 'K'}, {"Other", 'O'}},
	     "C17",
	     "Meson"},
	    {"Python",
	     'P',
	     {{"3.11+", '1'}, {"3.10", '0'}, {"3.9", '9'}, {"Other", 'r'}},
	     {{"pyproject.toml", 'p'}, {"Meson", 'M'}, {"Other", 'O'}},
	     "3.11+",
	     "pyproject.toml"},
	    {"Rust",
	     'R',
	     {{"2021 Edition", '1'}, {"2018 Edition", '8'}, {"Other", 'r'}},
	     {{"Cargo", 'C'}, {"Other", 'O'}},
	     "2021 Edition",
	     "Cargo"},
	    {"SystemVerilog",
	     'S',
	     {{"Generic LUT4", '4'}, {"Generic LUT6", '6'}, {"Generic Gates", 'G'}, {"iCE40", 'i'}, {"ECP5", 'E'}, {"Artix-7", 'A'}, {"Other", 'r'}},
	     {{"Yosys + Verilator", 'Y'}, {"None / Custom", 'N'}, {"Other", 'O'}},
	     "Generic LUT4",
	     "Yosys + Verilator"},
	    {"Other",
	     'O',
	     {{"Custom / Default", 'D'}},
	     {{"None / Custom", 'N'}},
	     "Custom / Default",
	     "None / Custom"}};
	return presets;
}

const language_preset_definition *project_template_manager::find_language_preset(std::string_view language)
{
	const auto &presets = get_language_presets();
	for (const auto &p : presets) {
		if (p.language == language) {
			return &p;
		}
	}
	return nullptr;
}

bool project_template_manager::is_directory_empty(const std::filesystem::path &dir)
{
	if (!std::filesystem::exists(dir)) {
		return true;
	}

	std::error_code ec;
	for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
		std::string name = entry.path().filename().string();
		if (name != "." && name != ".." && !name.starts_with(".git")) {
			return false;
		}
	}

	return true;
}

static std::string get_cmd_output(const std::string &cmd)
{
	std::array<char, 256> buffer;
	std::string result;
	FILE *pipe = popen(cmd.c_str(), "r");
	if (!pipe) {
		return "";
	}
	while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
		result += buffer.data();
	}
	pclose(pipe);
	while (!result.empty() && (result.back() == '\n' || result.back() == '\r')) {
		result.pop_back();
	}
	return result;
}

static std::string replace_all(std::string str, const std::string &from, const std::string &to)
{
	if (from.empty())
		return str;
	size_t start_pos = 0;
	while ((start_pos = str.find(from, start_pos)) != std::string::npos) {
		str.replace(start_pos, from.length(), to);
		start_pos += to.length();
	}
	return str;
}

bool project_template_manager::create_project(const project_create_options &opts, std::string &out_error)
{
	out_error.clear();

	std::string target_template_id;
	auto templates = get_available_templates();
	for (const auto &tmpl : templates) {
		if (tmpl.language == opts.language && tmpl.buildsystem == opts.buildsystem) {
			target_template_id = tmpl.id;
			break;
		}
	}
	if (target_template_id.empty() && opts.language == "SystemVerilog") {
		if (opts.buildsystem == "Yosys + Verilator" || opts.buildsystem == "Meson (FPGA)" ||
		    opts.buildsystem == "Meson (Verilator)" || opts.buildsystem == "Meson" ||
		    opts.buildsystem == "meson") {
			target_template_id = "systemverilog";
		}
	}

	bool is_other = (opts.language == "Other" || opts.buildsystem == "Other" || opts.buildsystem == "None / Custom");
	if (target_template_id.empty() && !is_other) {
		out_error =
		    std::format("No matching template found for language '{}' and build system '{}'.", opts.language, opts.buildsystem);
		return false;
	}

	std::filesystem::create_directories(opts.target_directory);

	if (!target_template_id.empty()) {

		std::string author_name = get_cmd_output("git config user.name");
		if (author_name.empty())
			author_name = "Developer";

		std::string author_email = get_cmd_output("git config user.email");
		if (author_email.empty())
			author_email = "dev@example.com";

		auto now = std::chrono::system_clock::now();
		std::time_t now_c = std::chrono::system_clock::to_time_t(now);
		std::tm tm_buf{};
		localtime_r(&now_c, &tm_buf);
		std::string current_year = std::to_string(tm_buf.tm_year + 1900);

		std::string project_name_lower = utf8::to_lower(opts.project_name);

		// Group embedded files for target_template_id
		std::string prefix = target_template_id + "/";
		std::map<std::string, std::string> selected_files; // dest_rel_path -> content

		for (size_t i = 0; i < EMBEDDED_TEMPLATES_COUNT; ++i) {
			std::string_view rel_path = EMBEDDED_TEMPLATES[i].relative_path;
			if (rel_path.starts_with(prefix)) {
				std::string sub_path(rel_path.substr(prefix.length()));
				std::string content(EMBEDDED_TEMPLATES[i].content, EMBEDDED_TEMPLATES[i].size);

				// Check for version override suffix (e.g. .C++17)
				std::string version_suffix = "." + opts.language_standard;
				if (sub_path.ends_with(version_suffix)) {
					std::string base_path = sub_path.substr(0, sub_path.length() - version_suffix.length());
					selected_files[base_path] = content;
				} else if (sub_path.find('.') != std::string::npos &&
					   (sub_path.ends_with(".C++23") || sub_path.ends_with(".C++20") || sub_path.ends_with(".C++17") ||
					    sub_path.ends_with(".C17") || sub_path.ends_with(".C11") || sub_path.ends_with(".C99"))) {
					// Ignore other version suffix overrides
					continue;
				} else {
					// Base file: store if not already overridden by a specific version suffix
					if (selected_files.find(sub_path) == selected_files.end()) {
						selected_files[sub_path] = content;
					}
				}
			}
		}

		// Instantiate each selected file
		for (const auto &[rel_path, raw_content] : selected_files) {
			std::string substituted = raw_content;
			substituted = replace_all(substituted, "@@PROJECT_NAME@@", opts.project_name);
			substituted = replace_all(substituted, "@@PROJECT_NAME_LOWER@@", project_name_lower);
			substituted = replace_all(substituted, "@@EXECUTABLE_NAME@@", opts.executable_name);
			substituted = replace_all(substituted, "@@AUTHOR_NAME@@", author_name);
			substituted = replace_all(substituted, "@@AUTHOR_EMAIL@@", author_email);
			substituted = replace_all(substituted, "@@YEAR@@", current_year);
			substituted = replace_all(substituted, "@@LANGUAGE_STD@@", opts.language_standard);

			if (target_template_id == "systemverilog" && rel_path == "turbostar.json") {
				if (opts.language_standard == "ECP5") {
					substituted = replace_all(substituted, "\"target\": \"ice40\"", "\"target\": \"ecp5\"");
					substituted = replace_all(substituted, "\"device\": \"hx8k\"", "\"device\": \"25k\"");
					substituted = replace_all(substituted, "\"package\": \"cb132\"", "\"package\": \"CABGA381\"");
					substituted = replace_all(substituted, "\"pcf_file\": \"pins.pcf\"", "\"pcf_file\": \"\"");
				} else if (opts.language_standard == "Artix-7" || opts.language_standard == "XC7") {
					substituted = replace_all(substituted, "\"target\": \"ice40\"", "\"target\": \"xc7\"");
					substituted = replace_all(substituted, "\"device\": \"hx8k\"", "\"device\": \"xc7a35t\"");
					substituted = replace_all(substituted, "\"package\": \"cb132\"", "\"package\": \"csg324\"");
					substituted = replace_all(substituted, "\"pcf_file\": \"pins.pcf\"", "\"pcf_file\": \"\"");
				} else if (opts.language_standard == "Generic LUT4" ||
				           opts.language_standard == "Generic LUT6" ||
				           opts.language_standard == "Generic Gates") {
					substituted = replace_all(substituted, "\"target\": \"ice40\"", "\"target\": \"generic\"");
					substituted = replace_all(substituted, "\"device\": \"hx8k\"", "\"device\": \"\"");
					substituted = replace_all(substituted, "\"package\": \"cb132\"", "\"package\": \"\"");
					substituted = replace_all(substituted, "\"pcf_file\": \"pins.pcf\"", "\"pcf_file\": \"\"");
				}
			}

			auto dest_file_path = opts.target_directory / rel_path;
			std::filesystem::create_directories(dest_file_path.parent_path());

			std::ofstream ofs(dest_file_path, std::ios::binary);
			if (!ofs) {
				out_error = std::format("Failed to write template file: {}", dest_file_path.string());
				return false;
			}
			ofs << substituted;
		}
	}

	// Initialize Git repository if requested
	if (opts.init_git) {
		std::string git_init_cmd = std::format("git -C \"{}\" init -b main 2>&1", opts.target_directory.string());
		(void)get_cmd_output(git_init_cmd);

		std::string git_add_cmd = std::format("git -C \"{}\" add . 2>&1", opts.target_directory.string());
		(void)get_cmd_output(git_add_cmd);

		std::string git_commit_cmd =
		    std::format("git -C \"{}\" commit -m \"Initial commit from Turbostar template\" 2>&1", opts.target_directory.string());
		(void)get_cmd_output(git_commit_cmd);
	}

	return true;
}

std::optional<std::string_view> project_template_manager::get_embedded_template_file(std::string_view rel_path) noexcept
{
	for (size_t i = 0; i < EMBEDDED_TEMPLATES_COUNT; ++i) {
		if (rel_path == EMBEDDED_TEMPLATES[i].relative_path) {
			return std::string_view(EMBEDDED_TEMPLATES[i].content, EMBEDDED_TEMPLATES[i].size);
		}
	}
	return std::nullopt;
}

std::string project_template_manager::render_systemverilog_agents_md(std::string_view project_name)
{
	auto raw = get_embedded_template_file("systemverilog/AGENTS.md");
	if (!raw.has_value()) {
		return "(Embedded SystemVerilog AGENTS.md template not available.)\n";
	}
	std::string rendered(*raw);
	std::string effective_name = project_name.empty() ? "SystemVerilog" : std::string(project_name);
	return replace_all(std::move(rendered), "@@PROJECT_NAME@@", effective_name);
}

bool project_template_manager::init_systemverilog_project(const systemverilog_init_options &opts,
                                                          systemverilog_init_result &out_result,
                                                          std::string &out_error)
{
	out_result = systemverilog_init_result{};
	out_error.clear();

	if (opts.target_directory.empty()) {
		out_error = "Target directory must not be empty.";
		return false;
	}

	std::error_code ec;
	std::filesystem::create_directories(opts.target_directory, ec);
	if (ec) {
		out_error = std::format("Failed to create directory '{}': {}", opts.target_directory.string(), ec.message());
		return false;
	}

	std::filesystem::path canon_dir = std::filesystem::weakly_canonical(opts.target_directory, ec);
	if (ec) {
		canon_dir = opts.target_directory;
		ec.clear();
	}

	std::string proj_name = opts.project_name;
	if (proj_name.empty()) {
		proj_name = canon_dir.filename().string();
		if (proj_name.empty() || proj_name == "." || proj_name == "/") {
			proj_name = "systemverilog_project";
		}
	}

	// Normalize target name and pick sensible device/package defaults
	std::string tgt = utf8::to_lower(opts.target);
	if (tgt.empty()) {
		tgt = "ice40";
	} else if (tgt == "artix7" || tgt == "artix-7" || tgt == "xilinx") {
		tgt = "xc7";
	} else if (tgt == "gf180") {
		tgt = "gf180mcu";
	} else if (tgt == "ihp-sg13g2" || tgt == "sg13g2") {
		tgt = "ihp_sg13g2";
	}

	const bool is_ice40 = (tgt == "ice40");
	std::string def_dev;
	std::string def_pkg;
	if (tgt == "ice40") {
		def_dev = "hx8k";
		def_pkg = "cb132";
	} else if (tgt == "ecp5") {
		def_dev = "25k";
		def_pkg = "CABGA381";
	} else if (tgt == "xc7") {
		def_dev = "xc7a100t";
		def_pkg = "csg324";
	}
	const std::string eff_dev = opts.device.empty() ? def_dev : opts.device;
	const std::string eff_pkg = opts.package.empty() ? def_pkg : opts.package;

	// Detect existing RTL files so we don't drop a dummy blinker into an existing chip repo
	bool has_existing_rtl = false;
	for (const char *sub : {"src", "rtl", "sv"}) {
		std::filesystem::path rtl_dir = canon_dir / sub;
		if (!std::filesystem::is_directory(rtl_dir, ec)) {
			ec.clear();
			continue;
		}
		for (auto it = std::filesystem::recursive_directory_iterator(
		         rtl_dir, std::filesystem::directory_options::skip_permission_denied, ec);
		     !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			if (it->is_regular_file(ec)) {
				std::string ext = it->path().extension().string();
				if (ext == ".sv" || ext == ".v") {
					has_existing_rtl = true;
					break;
				}
			}
		}
		ec.clear();
		if (has_existing_rtl) break;
	}

	const bool skip_starter_rtl = opts.minimal || (!opts.force && has_existing_rtl);
	out_result.auto_minimal = (!opts.minimal && has_existing_rtl && !opts.force);

	const std::string prefix = "systemverilog/";
	for (size_t i = 0; i < EMBEDDED_TEMPLATES_COUNT; ++i) {
		std::string_view rel_path = EMBEDDED_TEMPLATES[i].relative_path;
		if (!rel_path.starts_with(prefix)) {
			continue;
		}
		std::string sub_path(rel_path.substr(prefix.length()));

		// Skip iCE40-specific board files for non-iCE40 targets
		if (!is_ice40 && (sub_path == "pins.pcf" || sub_path == "8segbits.txt")) {
			continue;
		}
		// Skip starter RTL/TB when retrofitting an existing repo or in --minimal mode
		if (skip_starter_rtl && (sub_path == "src/top.sv" || sub_path == "tb/top_tb.sv" ||
		                         sub_path == "pins.pcf" || sub_path == "8segbits.txt")) {
			continue;
		}

		std::filesystem::path dest_file = canon_dir / sub_path;
		if (!opts.force && std::filesystem::exists(dest_file, ec)) {
			out_result.skipped_files.push_back(sub_path);
			ec.clear();
			continue;
		}
		ec.clear();

		std::string content(EMBEDDED_TEMPLATES[i].content, EMBEDDED_TEMPLATES[i].size);
		content = replace_all(std::move(content), "@@PROJECT_NAME@@", proj_name);
		content = replace_all(std::move(content), "@@PROJECT_NAME_LOWER@@", utf8::to_lower(proj_name));
		content = replace_all(std::move(content), "@@EXECUTABLE_NAME@@", proj_name);

		if (sub_path == "turbostar.json") {
			content = replace_all(std::move(content), "\"target\": \"ice40\"", std::format("\"target\": \"{}\"", tgt));
			content = replace_all(std::move(content), "\"device\": \"hx8k\"", std::format("\"device\": \"{}\"", eff_dev));
			content = replace_all(std::move(content), "\"package\": \"cb132\"", std::format("\"package\": \"{}\"", eff_pkg));
			if (!is_ice40 || skip_starter_rtl) {
				content = replace_all(std::move(content), "\"pcf_file\": \"pins.pcf\"", "\"pcf_file\": \"\"");
			}
			if (skip_starter_rtl) {
				content = replace_all(std::move(content), "\"top_module\": \"top\"", "\"top_module\": \"\"");
			}
		}

		std::filesystem::create_directories(dest_file.parent_path(), ec);
		if (ec) {
			out_error = std::format("Failed to create parent directory for '{}': {}", sub_path, ec.message());
			return false;
		}
		std::ofstream ofs(dest_file, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open()) {
			out_error = std::format("Failed to write '{}'", dest_file.string());
			return false;
		}
		ofs << content;
		if (!ofs) {
			out_error = std::format("Failed while writing '{}'", dest_file.string());
			return false;
		}
		out_result.created_files.push_back(sub_path);
	}

	if (opts.init_git && !std::filesystem::exists(canon_dir / ".git", ec)) {
		ec.clear();
		std::string esc_dir = fs_utils::escape_shell_arg(canon_dir.string());
		(void)get_cmd_output(std::format("git -C {} init -b main 2>&1", esc_dir));
		if (std::filesystem::exists(canon_dir / ".git", ec)) {
			out_result.git_initialized = true;
		}
	}

	return true;
}

} // namespace turbostar
