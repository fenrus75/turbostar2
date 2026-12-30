#pragma once
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace turbostar
{

struct template_info {
	std::string id;				      // e.g. "meson_cpp"
	std::string name;			      // e.g. "Meson + C++"
	std::string language;			      // e.g. "C++"
	std::string buildsystem;		      // e.g. "Meson"
	std::vector<std::string> supported_standards; // e.g. {"C++23", "C++20", "C++17"}
	std::string default_standard;		      // e.g. "C++23"
};

struct project_create_options {
	std::string project_name;		 // e.g. "my_app"
	std::string executable_name;		 // e.g. "my_app"
	std::string language;			 // e.g. "C++"
	std::string buildsystem;		 // e.g. "Meson"
	std::string language_standard;		 // e.g. "C++23"
	std::filesystem::path target_directory; // e.g. "/path/to/my_app"
	bool init_git{true};
};

struct ui_choice_item {
	std::string name;
	char hotkey;
};

struct language_preset_definition {
	std::string language;
	char hotkey;
	std::vector<ui_choice_item> standards;
	std::vector<ui_choice_item> buildsystems;
	std::string default_standard;
	std::string default_buildsystem;
};

class project_template_manager
{
      public:
	static project_template_manager &get_instance();

	// Returns available project templates
	std::vector<template_info> get_available_templates() const;

	// Returns canonical language preset definitions shared between wizard and settings
	static const std::vector<language_preset_definition> &get_language_presets();

	// Finds a preset definition by language name, or nullptr if not found
	static const language_preset_definition *find_language_preset(std::string_view language);

	// Instantiates a new project based on choices, substituting @@VAR@@ tokens
	// and resolving version overrides (e.g. .C++17). Initializes Git if requested.
	bool create_project(const project_create_options &opts, std::string &out_error);

	// Returns true if directory is empty or contains only hidden files/system entries
	static bool is_directory_empty(const std::filesystem::path &dir);

	// Returns raw contents of an embedded template file (e.g. "systemverilog/AGENTS.md"), or std::nullopt if not found
	static std::optional<std::string_view> get_embedded_template_file(std::string_view rel_path) noexcept;

	// Renders the embedded SystemVerilog AGENTS.md guide with @@PROJECT_NAME@@ substituted
	static std::string render_systemverilog_agents_md(std::string_view project_name = "");

	struct systemverilog_init_options {
		std::filesystem::path target_directory;
		std::string project_name; // Defaults to target_directory basename if empty
		std::string target;       // "ice40" (default), "ecp5", "xc7"/"artix7", "generic", "gf180mcu", "sky130", "ihp_sg13g2"
		std::string device;       // Optional device override (e.g. "xc7a100t", "85k", "hx8k")
		std::string package;      // Optional package override (e.g. "csg324", "CABGA381", "cb132")
		bool minimal{false};      // Only write AGENTS.md, turbostar.json, .gitignore (no starter RTL/TB)
		bool init_git{false};     // Initialize git repo if .git does not already exist
		bool force{false};        // Overwrite existing files (default: skip existing files safely)
	};

	struct systemverilog_init_result {
		std::vector<std::string> created_files;
		std::vector<std::string> skipped_files;
		bool git_initialized{false};
		bool auto_minimal{false}; // True if existing RTL was detected so starter top.sv/top_tb.sv were skipped
	};

	// Safely scaffold a SystemVerilog project (or retrofit AGENTS.md + turbostar.json into an existing repo)
	// from the embedded templates/systemverilog/ files.
	static bool init_systemverilog_project(const systemverilog_init_options &opts,
	                                       systemverilog_init_result &out_result,
	                                       std::string &out_error);

      private:
	project_template_manager() = default;
};

} // namespace turbostar
