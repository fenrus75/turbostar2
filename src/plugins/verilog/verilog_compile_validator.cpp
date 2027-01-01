#include "plugins/verilog/verilog_compile_validator.h"

#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"

namespace tools
{

std::string verilog_compile_validator::get_description() const
{
	return "Compiles and verifies SystemVerilog/Verilog RTL health using Verilator lint, Yosys synthesis, and "
	       "nextpnr place-and-route. Writes the full raw compilation/synthesis log to `output_file` "
	       "(default: 'tmp://synthesis.log') and returns a structured diagnostic summary of errors, warnings, "
	       "inferred latches, combinational loops, resource utilization, and timing.";
}

nlohmann::json verilog_compile_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"module", {
				{"type", "string"},
				{"description", "Optional target RTL module name or source file path (e.g. 'main', 'alu_mod', or 'sv/alu/alu.sv'). Defaults to 'top_module' configured in turbostar.json."}
			}},
			{"lint_only", {
				{"type", "boolean"},
				{"description", "When true, runs Verilator in '--lint-only -Wall' mode for fast syntax, width, and lint checking without running Yosys or nextpnr (default: false)."}
			}},
			{"synth_only", {
				{"type", "boolean"},
				{"description", "When true, runs Verilator lint and Yosys synthesis (checking for inferred latches, combinational loops, and cell counts) without running nextpnr place-and-route (default: false)."}
			}},
			{"style", {
				{"type", "boolean"},
				{"description", "When true, runs installed style linters (verible-verilog-lint and/or svlint, honoring .rules.verible_lint / .svlint.toml) after syntax/semantic lint passes with zero errors (default: false)."}
			}},
			{"no_flatten", {
				{"type", "boolean"},
				{"description", "Optional. When true, keep module hierarchy during Yosys LUT mapping (-noflatten, flattening only after mapping for JSON output). Overrides turbostar.json 'no_flatten' setting."}
			}},
			{"no_abc9", {
				{"type", "boolean"},
				{"description", "Optional. When true, replace Yosys abc9 with classic abc -lut {4,6} (splitting synth_<target> around map_luts for Yosys 0.71+). Overrides turbostar.json 'no_abc9' setting."}
			}},
			{"output_file", {
				{"type", "string"},
				{"description", "Path or VFS URI where the full raw compiler, synthesis, and place-and-route output log is saved (default: 'tmp://synthesis.log')."}
			}},
			{"timeout_sec", {
				{"type", "integer"},
				{"description", "Optional timeout in seconds for Verilator/Yosys/nextpnr stages (default: 600, range 1..3600)."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait synchronously before auto-backgrounding and returning a task_id (0 = immediate async; default: 30s native / 90s MCP; range 0..120). Check progress with manage_task."}
			}},
			{"emit_fasm", {
				{"type", "boolean"},
				{"description", "Optional (XC7/Artix-7). When true, emit a .fasm file from nextpnr-himbaechel / nextpnr-xilinx into build/<module>.fasm (default: false)."}
			}},
			{"emit_bitstream", {
				{"type", "boolean"},
				{"description", "Optional. When true, pack a flashable bitstream into build/<module>.bit (XC7 via fasm2frames+xc7frames2bit, ECP5 via ecppack) or build/<module>.bin (iCE40 via icepack). Implies emit_fasm on XC7 and runs fpga.post_fasm_script if configured (default: false)."}
			}},
			{"seed", {
				{"type", "integer"},
				{"description", "Optional starting placement seed passed to nextpnr --seed (default: 1, range 1..1000000)."}
			}},
			{"seeds", {
				{"type", "integer"},
				{"description", "Optional number of placement seeds (seed .. seed+seeds-1) to run in parallel, keeping the best-timing result and its FASM/bitstream (default: 1, range 1..8)."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> verilog_compile_validator::get_custom_parameter_aliases() const
{
	return {
		{"file", "module"},
		{"path", "module"},
		{"top_module", "module"},
		{"top", "module"},
		{"rtl_module", "module"},
		{"log_file", "output_file"},
		{"log", "output_file"},
		{"out", "output_file"},
		{"style_check", "style"},
		{"check_style", "style"},
		{"fasm", "emit_fasm"},
		{"bitstream", "emit_bitstream"},
		{"pack", "emit_bitstream"},
		{"num_seeds", "seeds"}
	};
}

bool verilog_compile_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                   const agentlib::tool_context &ctx,
                                                   std::string &out_error) const
{
	args_ = verilog_compile_args{};

	if (untrusted_args.contains("module") && untrusted_args["module"].is_string()) {
		std::string untrusted_mod = untrusted_args["module"].get<std::string>();
		if (!untrusted_mod.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_mod)) {
				out_error = "Invalid characters in 'module' parameter";
				return false;
			}
			args_.requested_module = untrusted_mod;
			if (untrusted_mod.find('/') != std::string::npos ||
			    untrusted_mod.ends_with(".sv") || untrusted_mod.ends_with(".v")) {
				std::string safe_file;
				if (!ctx.fs_security.validate_access(untrusted_mod, agentlib::access_type::read, safe_file, out_error)) {
					return false;
				}
				if (!fs_utils::is_regular_file(safe_file)) {
					out_error = "Module file path is not a regular file: " + untrusted_mod;
					return false;
				}
				args_.safe_file = safe_file;
			} else if (!verilog::fpga_project_settings::is_valid_verilog_identifier(untrusted_mod)) {
				out_error = "Invalid 'module' parameter: must be a valid Verilog identifier or .sv/.v file path";
				return false;
			}
		}
	}

	if (untrusted_args.contains("lint_only") && untrusted_args["lint_only"].is_boolean()) {
		args_.lint_only = untrusted_args["lint_only"].get<bool>();
	}

	if (untrusted_args.contains("synth_only") && untrusted_args["synth_only"].is_boolean()) {
		args_.synth_only = untrusted_args["synth_only"].get<bool>();
	}

	if (untrusted_args.contains("style") && untrusted_args["style"].is_boolean()) {
		args_.style = untrusted_args["style"].get<bool>();
	}

	if (untrusted_args.contains("emit_fasm") && untrusted_args["emit_fasm"].is_boolean()) {
		args_.emit_fasm = untrusted_args["emit_fasm"].get<bool>();
	}
	if (untrusted_args.contains("emit_bitstream") && untrusted_args["emit_bitstream"].is_boolean()) {
		args_.emit_bitstream = untrusted_args["emit_bitstream"].get<bool>();
	}
	if (untrusted_args.contains("seed") && untrusted_args["seed"].is_number_integer()) {
		args_.seed = std::clamp(untrusted_args["seed"].get<int>(), 1, 1000000);
	}
	if (untrusted_args.contains("seeds") && untrusted_args["seeds"].is_number_integer()) {
		args_.seeds = std::clamp(untrusted_args["seeds"].get<int>(), 1, 8);
	}

	std::string untrusted_out = "tmp://synthesis.log";
	if (untrusted_args.contains("output_file") && untrusted_args["output_file"].is_string()) {
		std::string raw_out = untrusted_args["output_file"].get<std::string>();
		if (!raw_out.empty()) {
			untrusted_out = raw_out;
		}
	}

	if (!fs_utils::is_safe_for_ui(untrusted_out)) {
		out_error = "Invalid characters in 'output_file' parameter";
		return false;
	}

	std::string safe_out;
	if (!ctx.fs_security.validate_access(untrusted_out, agentlib::access_type::write, safe_out, out_error)) {
		return false;
	}
	args_.requested_output_file = untrusted_out;
	args_.safe_output_file = safe_out;

	args_.timeout_sec = ctx.default_tool_timeout_sec();
	if (untrusted_args.contains("timeout_sec") && untrusted_args["timeout_sec"].is_number_integer()) {
		args_.timeout_sec = std::clamp(untrusted_args["timeout_sec"].get<int>(), 1, ctx.max_tool_timeout_sec());
	}

	if (untrusted_args.contains("wait_sec") && untrusted_args["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(untrusted_args["wait_sec"].get<int>(), 0, 120);
	}

	if (untrusted_args.contains("no_flatten") && untrusted_args["no_flatten"].is_boolean()) {
		args_.no_flatten = untrusted_args["no_flatten"].get<bool>();
	}

	if (untrusted_args.contains("no_abc9") && untrusted_args["no_abc9"].is_boolean()) {
		args_.no_abc9 = untrusted_args["no_abc9"].get<bool>();
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_compile_validator::create_tool_impl(const nlohmann::json & /*untrusted_args*/) const
{
	return std::make_unique<verilog_compile_tool>(args_);
}

} // namespace tools

extern "C" {

void register_verilog_compile(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_compile_validator>(); }
	);
}

void unregister_verilog_compile(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_compile");
}

}
