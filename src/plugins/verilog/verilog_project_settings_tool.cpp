#include "plugins/verilog/verilog_project_settings_tool.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "fs_utils.h"
#include "project_template_manager.h"

#include <filesystem>
#include <format>
#include <vector>

namespace tools
{

verilog_project_settings_tool::verilog_project_settings_tool(verilog_project_settings_args args)
	: agentlib::llm_tool_action("Managing FPGA project settings"),
	  args_(std::move(args))
{
}

bool verilog_project_settings_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string verilog_project_settings_tool::execute(agentlib::tool_context &ctx)
{
	std::string project_root = ctx.fs_security.get_working_directory().string();
	if (project_root.empty()) {
		project_root = ".";
	}

	if (args_.init || args_.action == "init") {
		turbostar::project_template_manager::systemverilog_init_options init_opts;
		init_opts.target_directory = project_root;
		init_opts.project_name = args_.project_name;
		init_opts.target = args_.target;
		init_opts.device = args_.device;
		if (args_.package.has_value()) {
			init_opts.package = *args_.package;
		}
		init_opts.minimal = args_.minimal;
		init_opts.init_git = false;
		init_opts.force = args_.force;

		turbostar::project_template_manager::systemverilog_init_result init_res;
		std::string init_err;
		if (!turbostar::project_template_manager::init_systemverilog_project(init_opts, init_res, init_err)) {
			set_failure(ctx, init_err);
			return std::format("Error initializing SystemVerilog project: {}", init_err);
		}

		// Reload newly written/existing config and apply any extra overrides (top_module, freq_mhz, etc.)
		verilog::fpga_target_config cfg;
		std::string load_err;
		verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);
		bool extra_updates = !args_.top_module.empty() || (args_.freq_mhz > 0.0) || args_.pcf_file.has_value() ||
		                     args_.sv_path.has_value() || args_.yosys_synth_args.has_value() ||
		                     args_.nextpnr_args.has_value() || args_.sby_path.has_value() ||
		                     !args_.toggle_info.empty() || args_.port_depth_goal.has_value() ||
		                     args_.no_flatten.has_value() || args_.no_abc9.has_value();
		if (extra_updates) {
			if (!args_.top_module.empty()) cfg.top_module = args_.top_module;
			if (args_.freq_mhz > 0.0) cfg.freq_mhz = args_.freq_mhz;
			if (args_.pcf_file.has_value()) cfg.pcf_file = *args_.pcf_file;
			if (args_.sv_path.has_value()) cfg.sv_path = *args_.sv_path;
			if (args_.yosys_synth_args.has_value()) cfg.yosys_synth_args = *args_.yosys_synth_args;
			if (args_.nextpnr_args.has_value()) cfg.nextpnr_args = *args_.nextpnr_args;
			if (args_.sby_path.has_value()) cfg.sby_path = *args_.sby_path;
			if (!args_.toggle_info.empty()) cfg.toggle_info = args_.toggle_info;
			if (args_.port_depth_goal.has_value()) cfg.port_depth_goal = *args_.port_depth_goal;
			if (args_.no_flatten.has_value()) cfg.no_flatten = *args_.no_flatten;
			if (args_.no_abc9.has_value()) cfg.no_abc9 = *args_.no_abc9;
			std::string path_used, save_err;
			(void)verilog::fpga_project_settings::save_to_project(project_root, cfg, path_used, save_err);
			cfg.active_config_file = path_used;
		}

		auto pcfs = verilog::fpga_project_settings::scan_pcf_files(project_root);
		auto sys_tools = verilog::fpga_project_settings::detect_system_tools(cfg.sby_path, /*probe_versions=*/true);
		set_success(ctx);

		std::string out = "### SystemVerilog Project Initialized\n\n";
		if (!init_res.created_files.empty()) {
			out += "- **Created**: ";
			for (size_t i = 0; i < init_res.created_files.size(); ++i) {
				if (i > 0) out += ", ";
				out += std::format("`{}`", init_res.created_files[i]);
			}
			out += "\n";
		}
		if (!init_res.skipped_files.empty()) {
			out += "- **Skipped (already exists)**: ";
			for (size_t i = 0; i < init_res.skipped_files.size(); ++i) {
				if (i > 0) out += ", ";
				out += std::format("`{}`", init_res.skipped_files[i]);
			}
			out += "\n";
		}
		if (init_res.auto_minimal) {
			out += "- **Note**: Existing RTL files detected — skipped starter `src/top.sv` / `tb/top_tb.sv`.\n";
		}
		out += "\n" + verilog::fpga_project_settings::format_summary(cfg, sys_tools, pcfs);
		return out;
	}

	verilog::fpga_target_config cfg;
	std::string load_err;
	bool has_cfg = verilog::fpga_project_settings::load_from_project(project_root, cfg, load_err);

	auto pcfs = verilog::fpga_project_settings::scan_pcf_files(project_root);

	bool is_set_action = (args_.action == "set") ||
	                     !args_.target.empty() ||
	                     !args_.device.empty() ||
	                     args_.package.has_value() ||
	                     !args_.top_module.empty() ||
	                     (args_.freq_mhz > 0.0) ||
	                     args_.pcf_file.has_value() ||
	                     args_.sv_path.has_value() ||
	                     args_.yosys_synth_args.has_value() ||
	                     args_.nextpnr_args.has_value() ||
	                     args_.sby_path.has_value() ||
	                     !args_.toggle_info.empty() ||
	                     args_.port_depth_goal.has_value() ||
	                     args_.no_flatten.has_value() ||
	                     args_.no_abc9.has_value() ||
	                     args_.extra_sources.has_value() ||
	                     args_.post_fasm_script.has_value() ||
	                     args_.prjxray_db.has_value();

	if (is_set_action) {
		if (!args_.target.empty()) cfg.target = args_.target;
		if (!args_.device.empty()) cfg.device = args_.device;
		if (args_.package.has_value()) cfg.package = *args_.package;
		if (!args_.top_module.empty()) cfg.top_module = args_.top_module;
		if (args_.freq_mhz > 0.0) cfg.freq_mhz = args_.freq_mhz;
		if (args_.pcf_file.has_value()) cfg.pcf_file = *args_.pcf_file;
		if (args_.sv_path.has_value()) cfg.sv_path = *args_.sv_path;
		if (args_.yosys_synth_args.has_value()) cfg.yosys_synth_args = *args_.yosys_synth_args;
		if (args_.nextpnr_args.has_value()) cfg.nextpnr_args = *args_.nextpnr_args;
		if (args_.sby_path.has_value()) cfg.sby_path = *args_.sby_path;
		if (!args_.toggle_info.empty()) cfg.toggle_info = args_.toggle_info;
		if (args_.port_depth_goal.has_value()) cfg.port_depth_goal = *args_.port_depth_goal;
		if (args_.no_flatten.has_value()) cfg.no_flatten = *args_.no_flatten;
		if (args_.no_abc9.has_value()) cfg.no_abc9 = *args_.no_abc9;
		if (args_.extra_sources.has_value()) cfg.extra_sources = *args_.extra_sources;
		if (args_.post_fasm_script.has_value()) cfg.post_fasm_script = *args_.post_fasm_script;
		if (args_.prjxray_db.has_value()) cfg.prjxray_db = *args_.prjxray_db;

		// Default PCF if not explicitly cleared and not set when exactly one is present
		if (!args_.pcf_file.has_value() && cfg.pcf_file.empty() && pcfs.size() == 1) {
			cfg.pcf_file = pcfs.front();
		}

		std::string path_used;
		std::string save_err;
		if (!verilog::fpga_project_settings::save_to_project(project_root, cfg, path_used, save_err)) {
			set_failure(ctx, save_err);
			return std::format("Error saving project settings: {}", save_err);
		}

		cfg.active_config_file = path_used;
		auto sys_tools = verilog::fpga_project_settings::detect_system_tools(cfg.sby_path, /*probe_versions=*/true);

		set_success(ctx);
		std::string out = std::format("Successfully saved FPGA project configuration to `{}`.\n\n", path_used);
		out += verilog::fpga_project_settings::format_summary(cfg, sys_tools, pcfs);
		return out;
	}

	// GET mode
	auto sys_tools = verilog::fpga_project_settings::detect_system_tools(cfg.sby_path, /*probe_versions=*/true);
	set_success(ctx);
	std::string summary;
	std::error_code ec;
	const bool has_agents_md = std::filesystem::exists(std::filesystem::path(project_root) / "AGENTS.md", ec);
	if (!has_cfg && !has_agents_md) {
		summary += "> [!TIP] No `turbostar.json` or `AGENTS.md` found in this workspace. "
		           "Call `verilog_project_settings(init=true, target=\"xc7\"|\"ecp5\"|\"ice40\"|\"generic\")` "
		           "(or run `turbostar-verilog init` in the CLI) to scaffold `AGENTS.md`, `turbostar.json`, "
		           "`.gitignore`, and starter RTL/testbench files.\n\n";
	}
	summary += verilog::fpga_project_settings::format_summary(cfg, sys_tools, pcfs);

	std::vector<std::string> missing;
	if (!verilog::fpga_project_settings::is_complete(cfg, missing)) {
		summary += "\n---\n\n";
		summary += verilog::fpga_project_settings::format_guidance(project_root, cfg, sys_tools, pcfs);
	}

	return summary;
}

} // namespace tools
