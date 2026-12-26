#include "plugins/verilog/verilog_simulate_validator.h"

#include <cctype>
#include <format>
#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"

namespace tools
{

std::string verilog_simulate_validator::get_description() const
{
	return "Compiles and runs one or more SystemVerilog/Verilog testbenches together with project RTL using Verilator (`--assert`), "
	       "supporting module-targeted unit testing (`module`), optional bottom-up submodule testing (`hierarchical`), "
	       "and test tier filtering (`level`: 'quick', 'comprehensive', 'extreme'). Automatically includes `formal/*.sv` `bind` "
	       "property modules (`include_formal`), generates VCD waveforms with `.previous.vcd`/`.lastpass.vcd` regression diffing, "
	       "and with `coverage` enabled reports merged RTL line coverage, untoggled ports, and formal `cover()` hit counts "
	       "(detailed report in `system://verilog/coverage.md`). Prefer this tool over invoking `verilator` via shell.";
}

nlohmann::json verilog_simulate_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"testbench", {
				{"type", "string"},
				{"description", "Optional path to a specific testbench .sv/.v file (e.g. 'tb/tb_main.sv'). If omitted, uses 'module' associations or auto-discovers testbenches."}
			}},
			{"module", {
				{"type", "string"},
				{"description", "Optional RTL module name or source file path (e.g. 'alu_mod', 'alu', or 'sv/alu/alu.sv'). Runs all testbenches associated with this module (configured via verilog_configure_testbench or auto-discovered by instantiation)."}
			}},
			{"hierarchical", {
				{"type", "boolean"},
				{"description", "When true and 'module' is specified, also runs testbenches for all submodules instantiated transitively by 'module', deduplicated and ordered bottom-up (default: false)."}
			}},
			{"level", {
				{"type", "string"},
				{"enum", {"quick", "comprehensive", "extreme"}},
				{"description", "Cumulative test tier filter: 'quick' runs only quick tests; 'comprehensive' runs quick + comprehensive tests; 'extreme' runs quick + comprehensive + extreme tests (default: 'comprehensive')."}
			}},
			{"top_module", {
				{"type", "string"},
				{"description", "Optional top-level testbench module name (e.g. 'tb_main'). If omitted, automatically detected from each testbench file."}
			}},
			{"timeout_sec", {
				{"type", "integer"},
				{"description", "Maximum simulation runtime in seconds per testbench before timing out (default: 600, range 1..3600)."}
			}},
			{"timeout_ms", {
				{"type", "integer"},
				{"description", "Optional maximum simulation runtime in milliseconds per testbench (rounded up to seconds)."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait synchronously before auto-backgrounding and returning a task_id (0 = immediate async; default: 30s native / 90s MCP; range 0..120). Check progress with manage_task."}
			}},
			{"summary_only", {
				{"type", "boolean"},
				{"description", "When true (or by default for >2 passing testbenches), omit per-testbench stdout/VCD detail sections for passing runs and show only the summary table and any failures (default: false). Alias: 'quiet'."}
			}},
			{"verbose", {
				{"type", "boolean"},
				{"description", "When true, include full per-testbench stdout and VCD summary sections even for all passing testbenches in large multi-testbench runs (default: false)."}
			}},
			{"coverage", {
				{"type", "boolean"},
				{"description", "When true, instrument with Verilator --coverage-line, --coverage-toggle, and --coverage-user, merge per-testbench .dat files, return a per-module RTL coverage summary table (plus formal coverpoint hits), and write detailed uncovered line ranges & untoggled ports to system://verilog/coverage.md (default: false)."}
			}},
			{"gate_toggles", {
				{"type", "boolean"},
				{"description", "When true, synthesize the DUT with Yosys to a gate-level LUT4/DFF netlist (keeping large RAMs behavioral), simulate with Verilator --coverage-toggle, and report post-synthesis gate/LUT/DFF switching activity (power judgment score) per module and per hot RTL line. Testbenches that probe internal RTL signals are marked SKIPPED rather than failing the run (default: false). Aliases: 'gate_toggle', 'gate_level'."}
			}},
			{"include_formal", {
				{"type", "boolean"},
				{"description", "When true (default), also compile bind-based formal property files from formal/*.sv so their assert/assume/cover statements run live during Verilator simulation."}
			}},
			{"plusargs", {
				{"type", "array"},
				{"items", {{"type", "string"}}},
				{"description", "Optional Verilator runtime plusargs passed to each testbench binary (e.g. ['+VCD_START=10000', '+VCD_END=10200']). Each entry must start with '+' and contain only safe characters."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> verilog_simulate_validator::get_custom_parameter_aliases() const
{
	return {
		{"file", "testbench"},
		{"tb", "testbench"},
		{"testbench_file", "testbench"},
		{"path", "testbench"},
		{"rtl_module", "module"},
		{"tier", "level"},
		{"top", "top_module"},
		{"timeout", "timeout_sec"},
		{"timeout_cycles", "timeout_ms"},
		{"max_cycles", "timeout_ms"},
		{"quiet", "summary_only"},
		{"cov", "coverage"},
		{"gate_toggle", "gate_toggles"},
		{"gate_level", "gate_toggles"},
		{"formal", "include_formal"}
	};
}

bool verilog_simulate_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                    const agentlib::tool_context &ctx,
                                                    std::string &out_error) const
{
	args_ = verilog_simulate_args{};

	if (untrusted_args.contains("testbench") && untrusted_args["testbench"].is_string()) {
		std::string untrusted_tb = untrusted_args["testbench"].get<std::string>();
		args_.requested_testbench = untrusted_tb;
		if (!untrusted_tb.empty()) {
			std::string safe_tb;
			std::string access_err;
			bool resolved = ctx.fs_security.validate_access(untrusted_tb, agentlib::access_type::read, safe_tb, access_err) &&
			                fs_utils::is_regular_file(safe_tb);

			// Convenience: if caller passed a bare testbench module/stem name (e.g. "fenrus64_mailbox_tb"
			// instead of "tb/core/fenrus64_mailbox_tb.sv"), resolve it against configured testbenches
			// in turbostar.json and project file lookup.
			if (!resolved && untrusted_tb.find('/') == std::string::npos &&
			    untrusted_tb.find('\\') == std::string::npos && untrusted_tb.find("..") == std::string::npos &&
			    verilog::fpga_project_settings::is_valid_verilog_identifier(untrusted_tb)) {
				std::string candidate_path;
				std::string proj_root = ctx.fs_security.get_working_directory().string();
				if (proj_root.empty()) {
					proj_root = ".";
				}
				std::vector<verilog::testbench_entry> configured_tbs;
				std::string cfg_path, cfg_err;
				if (verilog::fpga_project_settings::load_testbenches(proj_root, configured_tbs, cfg_path, cfg_err)) {
					for (const auto &tb : configured_tbs) {
						if (std::filesystem::path(tb.testbench).stem().string() == untrusted_tb) {
							candidate_path = tb.testbench;
							break;
						}
					}
				}
				if (candidate_path.empty()) {
					candidate_path = fs_utils::filename_suggest_alternative(untrusted_tb + ".sv");
				}
				if (candidate_path.empty()) {
					candidate_path = fs_utils::filename_suggest_alternative(untrusted_tb + ".v");
				}
				// Fallback: scan proj_root for <name>.sv / <name>.v when the working directory
				// differs from fs_utils::get_project_dir() or the TB isn't in turbostar.json.
				if (candidate_path.empty()) {
					std::error_code walk_ec;
					const std::string want_sv = untrusted_tb + ".sv";
					const std::string want_v = untrusted_tb + ".v";
					const std::filesystem::path root_p(proj_root);
					for (auto it = std::filesystem::recursive_directory_iterator(
					         root_p, std::filesystem::directory_options::skip_permission_denied, walk_ec);
					     !walk_ec && it != std::filesystem::recursive_directory_iterator(); it.increment(walk_ec)) {
						const auto name = it->path().filename().string();
						if (it->is_directory(walk_ec)) {
							if (!name.empty() && (name[0] == '.' || name == "build" || name == "obj_dir")) {
								it.disable_recursion_pending();
							}
							continue;
						}
						if (it->is_regular_file(walk_ec) && (name == want_sv || name == want_v)) {
							std::error_code rel_ec;
							auto rel = std::filesystem::relative(it->path(), root_p, rel_ec);
							candidate_path = rel_ec ? it->path().string() : rel.string();
							if (name == want_sv) {
								break; // Prefer .sv over .v
							}
						}
					}
				}
				if (!candidate_path.empty()) {
					std::string cand_safe, cand_err;
					if (ctx.fs_security.validate_access(candidate_path, agentlib::access_type::read, cand_safe, cand_err) &&
					    fs_utils::is_regular_file(cand_safe)) {
						safe_tb = std::move(cand_safe);
						args_.requested_testbench = candidate_path;
						resolved = true;
					}
				}
			}

			if (!resolved) {
				out_error = !access_err.empty() ? access_err : ("Testbench path is not a regular file: " + untrusted_tb);
				return false;
			}
			args_.safe_testbench = safe_tb;
		}
	}

	if (untrusted_args.contains("module") && untrusted_args["module"].is_string()) {
		std::string untrusted_mod = untrusted_args["module"].get<std::string>();
		if (!untrusted_mod.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_mod)) {
				out_error = "Invalid characters in 'module' parameter";
				return false;
			}
			args_.requested_module = untrusted_mod;
		}
	}

	if (untrusted_args.contains("hierarchical") && untrusted_args["hierarchical"].is_boolean()) {
		args_.hierarchical = untrusted_args["hierarchical"].get<bool>();
		args_.hierarchical_explicit = true;
	}

	if (untrusted_args.contains("level") && untrusted_args["level"].is_string()) {
		std::string untrusted_lvl = untrusted_args["level"].get<std::string>();
		if (!untrusted_lvl.empty()) {
			std::string norm = verilog::fpga_project_settings::normalize_test_level(untrusted_lvl);
			if (norm.empty()) {
				out_error = "Invalid 'level' parameter: must be 'quick', 'comprehensive', or 'extreme'";
				return false;
			}
			args_.level = norm;
			args_.level_explicit = true;
		}
	}

	if (untrusted_args.contains("top_module") && untrusted_args["top_module"].is_string()) {
		std::string untrusted_top = untrusted_args["top_module"].get<std::string>();
		if (!untrusted_top.empty()) {
			if (!fs_utils::is_safe_for_ui(untrusted_top)) {
				out_error = "Invalid characters in top_module parameter";
				return false;
			}
			bool valid_ident = std::isalpha(static_cast<unsigned char>(untrusted_top[0])) || untrusted_top[0] == '_';
			for (char c : untrusted_top) {
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '$') {
					valid_ident = false;
					break;
				}
			}
			if (!valid_ident) {
				out_error = "top_module must be a valid Verilog identifier";
				return false;
			}
			args_.top_module = untrusted_top;
		}
	}

	const int max_timeout = ctx.max_tool_timeout_sec();
	args_.timeout_sec = ctx.default_tool_timeout_sec();
	if (untrusted_args.contains("timeout_sec") && untrusted_args["timeout_sec"].is_number_integer()) {
		int untrusted_timeout = untrusted_args["timeout_sec"].get<int>();
		if (untrusted_timeout < 1 || untrusted_timeout > max_timeout) {
			out_error = std::format("Parameter 'timeout_sec' must be between 1 and {} seconds", max_timeout);
			return false;
		}
		args_.timeout_sec = untrusted_timeout;
	} else if (untrusted_args.contains("timeout_ms") && untrusted_args["timeout_ms"].is_number_integer()) {
		int untrusted_ms = untrusted_args["timeout_ms"].get<int>();
		if (untrusted_ms < 1) {
			out_error = "Parameter 'timeout_ms' must be >= 1";
			return false;
		}
		args_.timeout_sec = std::clamp((untrusted_ms + 999) / 1000, 1, max_timeout);
	}

	if (untrusted_args.contains("summary_only") && untrusted_args["summary_only"].is_boolean()) {
		args_.summary_only = untrusted_args["summary_only"].get<bool>();
	}

	if (untrusted_args.contains("verbose") && untrusted_args["verbose"].is_boolean()) {
		args_.verbose = untrusted_args["verbose"].get<bool>();
	}

	if (untrusted_args.contains("coverage") && untrusted_args["coverage"].is_boolean()) {
		args_.coverage = untrusted_args["coverage"].get<bool>();
	}
	if (untrusted_args.contains("gate_toggles") && untrusted_args["gate_toggles"].is_boolean()) {
		args_.gate_toggles = untrusted_args["gate_toggles"].get<bool>();
	}

	if (untrusted_args.contains("include_formal") && untrusted_args["include_formal"].is_boolean()) {
		args_.include_formal = untrusted_args["include_formal"].get<bool>();
	}

	if (untrusted_args.contains("wait_sec") && untrusted_args["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(untrusted_args["wait_sec"].get<int>(), 0, 120);
	}

	if (untrusted_args.contains("plusargs")) {
		const auto &untrusted_pa = untrusted_args["plusargs"];
		if (!untrusted_pa.is_array()) {
			out_error = "Invalid 'plusargs' parameter: must be an array of '+'-prefixed strings";
			return false;
		}
		if (untrusted_pa.size() > 64) {
			out_error = "Invalid 'plusargs' parameter: too many entries (max 64)";
			return false;
		}
		for (const auto &item : untrusted_pa) {
			if (!item.is_string()) {
				out_error = "Invalid 'plusargs' entry: every element must be a string";
				return false;
			}
			std::string untrusted_arg = item.get<std::string>();
			if (untrusted_arg.size() < 2 || untrusted_arg.size() > 256 || untrusted_arg[0] != '+') {
				out_error = "Invalid 'plusargs' entry '" + untrusted_arg + "': must start with '+' and be 2..256 characters";
				return false;
			}
			for (unsigned char c : untrusted_arg) {
				bool safe_ch = std::isalnum(c) || c == '+' || c == '_' || c == '=' ||
				               c == '.' || c == ',' || c == ':' || c == '/' || c == '-';
				if (!safe_ch) {
					out_error = "Invalid character in 'plusargs' entry '" + untrusted_arg + "'";
					return false;
				}
			}
			args_.plusargs.push_back(std::move(untrusted_arg));
		}
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_simulate_validator::create_tool_impl(const nlohmann::json &/*untrusted_args*/) const
{
	return std::make_unique<verilog_simulate_tool>(args_);
}

} // namespace tools

extern "C" {

void register_verilog_simulate(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_simulate_validator>(); }
	);
}

void unregister_verilog_simulate(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_simulate");
}

}
