#include "plugins/verilog/verilog_formal_validator.h"

#include <algorithm>
#include <ctre.hpp>
#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/fpga_project_settings.h"

namespace tools
{

std::string verilog_formal_validator::get_description() const
{
	return "Runs SymbiYosys (`sby`) formal verification (`bmc`, `prove`, `cover`, `prove+cover`, `bmc+cover`, `all`), "
	       "git-backed sequential equivalence checking (`git_equiv`, proving working-tree RTL is bit-for-bit "
	       "equivalent to `git_ref`, default `HEAD`, with zero `*_props.sv` required), "
	       "and native Yosys mutation coverage (`mutate` for statistical Formal%/Combined% scores, `gaps` for "
	       "early-stopping top-K actionable blind spots with RTL snippets) on SystemVerilog/Verilog modules using "
	       "`bind`-based property files in `formal/*_props.sv`. Supports optional per-module "
	       "`// formal: depth=N timeout=T solver=S mode=M` comment pragmas inside `formal/*_props.sv` "
	       "(overridden by explicit tool arguments). Automatically resolves transitive submodules, stages `$readmem` data "
	       "files, supports parameter overrides (`parameters`), auto-detects SMT solvers (`bitwuzla`, `yices`, `z3`), "
	       "reports per-module timing, flags vacuity risks and unchecked output ports, automatically diagnoses "
	       "`smt2` logic loops (distinguishing true combinational loops from `$mem_v2` false loops), persists "
	       "failing `.sby` scripts & full logs to `system://verilog/design/<dir>/<mod>.formal.log`, writes full "
	       "details to `system://verilog/formal.md` / `system://verilog/formal_mutation.md`, and copies "
	       "counterexample VCDs for immediate `vcd_wave` inspection.";
}

nlohmann::json verilog_formal_validator::get_parameters_schema() const
{
	return nlohmann::json{
		{"type", "object"},
		{"properties", {
			{"module", {
				{"type", "string"},
				{"description", "Optional RTL module name (e.g. 'alu8', 'decode_mod'). If omitted, runs formal verification on all modules with bound property files in `formal/`."}
			}},
			{"mode", {
				{"type", "string"},
				{"enum", {"bmc", "prove", "cover", "prove+cover", "bmc+cover", "all", "mutate", "gaps", "git_equiv"}},
				{"description", "Formal mode: 'bmc' (bounded model checking), 'prove' (k-induction unbounded proof + basecase), 'cover' (coverpoint reachability), 'prove+cover', 'bmc+cover', 'all' (prove + cover; default), 'mutate' (statistical Formal%/Combined% mutation coverage), 'gaps' (early-stopping top-K actionable blind spots), or 'git_equiv' (prove working-tree RTL is cycle-for-cycle bit-exact equivalent to git_ref, default HEAD, with no *_props.sv needed)."}
			}},
			{"git_ref", {
				{"type", "string"},
				{"description", "Git revision/ref to compare against in mode='git_equiv' (default: 'HEAD', e.g. 'HEAD~1', 'main', or a commit SHA)."}
			}},
			{"depth", {
				{"type", "integer"},
				{"description", "Maximum step depth for BMC, prove, and cover tasks (default: 20, range 1..500)."}
			}},
			{"solver", {
				{"type", "string"},
				{"enum", {"auto", "bitwuzla", "yices", "z3"}},
				{"description", "SMT solver for smtbmc engine. 'auto' picks the fastest installed solver from bitwuzla -> yices -> z3 (default: 'auto')."}
			}},
			{"timeout_sec", {
				{"type", "integer"},
				{"description", "Timeout in seconds per module (default: 600, range 5..3600)."}
			}},
			{"wait_sec", {
				{"type", "integer"},
				{"description", "Optional seconds to wait synchronously before auto-backgrounding and returning a task_id (0 = immediate async; default: 30s native / 90s MCP; range 0..120). Check progress with manage_task."}
			}},
			{"parameters", {
				{"type", "object"},
				{"description", "Optional map of Verilog parameter overrides for the top module (e.g. {\"COUNTER_BITS\": \"4\"}), applied via read_slang -G / chparam."}
			}},
			{"verbose", {
				{"type", "boolean"},
				{"description", "When true, include all passing coverpoint tables inline. When false (default), only failing/unreachable coverpoints are expanded inline and the full report is written to `system://verilog/formal.md`."}
			}},
			{"mutations", {
				{"type", "integer"},
				{"description", "Mutation sample budget for mode='mutate' (default: 20/module project-wide, 40 single module) or cap for mode='gaps' (default: 60), range 1..500."}
			}},
			{"max_findings", {
				{"type", "integer"},
				{"description", "Target number of distinct non-equivalent verification gaps before early-stopping in mode='gaps' (default: 5, range 1..50)."}
			}},
			{"seed", {
				{"type", "integer"},
				{"description", "Deterministic PRNG seed for `yosys mutate -list` in mode='mutate'/'gaps' (default: 1)."}
			}},
			{"skip_sim", {
				{"type", "boolean"},
				{"description", "When true, skip Verilator testbench screening in mode='mutate'/'gaps' and audit formal properties only (default: false)."}
			}},
			{"include_submodules", {
				{"type", "boolean"},
				{"description", "When true, also mutate child submodules that already have their own *_props.sv or unit testbenches (default: false, which scopes mutations to the target module's own logic, submodule glue/muxes, and unverified helpers)."}
			}},
			{"level", {
				{"type", "string"},
				{"enum", {"quick", "comprehensive", "extreme"}},
				{"description", "Maximum testbench tier used for Stage-3 simulation screening in mode='mutate'/'gaps' (default: 'quick' so long comprehensive/extreme benchmarks are not run per mutant; falls back if a module has no quick testbench)."}
			}},
			{"include_unverified", {
				{"type", "boolean"},
				{"description", "When true, project-wide mode='mutate' (with module omitted) also mutates RTL modules that have no formal/*_props.sv binding (default: false, skipping prop-less wrappers like 'top' unless explicitly requested via module='...')."}
			}},
			{"keep_workdir", {
				{"type", "boolean"},
				{"description", "When true, retain the temporary SymbiYosys working directory under `tmp://sby_formal/` after completion for inspecting generated `.sby`, `prep` netlists, and SMT2 files (default: false; failing `.sby` and full logs are always preserved to `system://verilog/design/<dir>/<mod>.formal.log`)."}
			}}
		}},
		{"required", nlohmann::json::array()}
	};
}

std::unordered_map<std::string, std::string> verilog_formal_validator::get_custom_parameter_aliases() const
{
	return {
		{"rtl_module", "module"},
		{"task", "mode"},
		{"steps", "depth"},
		{"timeout", "timeout_sec"},
		{"timeout_seconds", "timeout_sec"},
		{"Parameters", "parameters"},
		{"chparam", "parameters"},
		{"Verbose", "verbose"},
		{"mutation_count", "mutations"},
		{"top_k", "max_findings"},
		{"findings", "max_findings"},
		{"ref", "git_ref"},
		{"rev", "git_ref"},
		{"commit", "git_ref"},
		{"base_ref", "git_ref"},
		{"KeepWorkdir", "keep_workdir"}
	};
}

bool verilog_formal_validator::validate_args_impl(const nlohmann::json &untrusted_args,
                                                  const agentlib::tool_context &ctx,
                                                  std::string &out_error) const
{
	args_ = verilog_formal_args{};

	if (untrusted_args.contains("module") && untrusted_args["module"].is_string()) {
		std::string untrusted_mod = untrusted_args["module"].get<std::string>();
		if (!untrusted_mod.empty()) {
			if (!verilog::fpga_project_settings::is_valid_verilog_identifier(untrusted_mod)) {
				out_error = "Invalid 'module' parameter: must be a valid Verilog identifier";
				return false;
			}
			args_.requested_module = untrusted_mod;
		}
	}

	if (untrusted_args.contains("mode") && untrusted_args["mode"].is_string()) {
		std::string untrusted_mode = untrusted_args["mode"].get<std::string>();
		if (untrusted_mode == "gitequiv" || untrusted_mode == "equiv") {
			untrusted_mode = "git_equiv";
		}
		if (untrusted_mode != "bmc" && untrusted_mode != "prove" &&
		    untrusted_mode != "cover" && untrusted_mode != "prove+cover" &&
		    untrusted_mode != "bmc+cover" && untrusted_mode != "all" &&
		    untrusted_mode != "mutate" && untrusted_mode != "gaps" &&
		    untrusted_mode != "git_equiv") {
			out_error = "Parameter 'mode' must be one of: 'bmc', 'prove', 'cover', 'prove+cover', 'bmc+cover', 'all', 'mutate', 'gaps', 'git_equiv'";
			return false;
		}
		args_.mode = untrusted_mode;
		args_.mode_explicit = true;
	}

	if (untrusted_args.contains("git_ref") && untrusted_args["git_ref"].is_string()) {
		std::string untrusted_ref = untrusted_args["git_ref"].get<std::string>();
		if (!untrusted_ref.empty()) {
			if (!verilog_formal_tool::is_valid_git_ref(untrusted_ref)) {
				out_error = "Invalid 'git_ref' parameter: must be a safe git revision/ref name (e.g. 'HEAD', 'HEAD~1', 'main', or commit SHA)";
				return false;
			}
			args_.git_ref = untrusted_ref;
		}
	}

	if (untrusted_args.contains("depth") && untrusted_args["depth"].is_number_integer()) {
		int untrusted_depth = untrusted_args["depth"].get<int>();
		args_.depth = std::clamp(untrusted_depth, 1, 500);
		args_.depth_explicit = true;
	}

	if (untrusted_args.contains("solver") && untrusted_args["solver"].is_string()) {
		std::string untrusted_solver = untrusted_args["solver"].get<std::string>();
		if (untrusted_solver != "auto" && untrusted_solver != "bitwuzla" &&
		    untrusted_solver != "yices" && untrusted_solver != "z3") {
			out_error = "Parameter 'solver' must be one of: 'auto', 'bitwuzla', 'yices', 'z3'";
			return false;
		}
		args_.solver = untrusted_solver;
		args_.solver_explicit = true;
	}

	args_.timeout_sec = ctx.default_tool_timeout_sec();
	if (untrusted_args.contains("timeout_sec") && untrusted_args["timeout_sec"].is_number_integer()) {
		int untrusted_to = untrusted_args["timeout_sec"].get<int>();
		args_.timeout_sec = std::clamp(untrusted_to, 5, ctx.max_tool_timeout_sec());
		args_.timeout_explicit = true;
	}

	if (untrusted_args.contains("wait_sec") && untrusted_args["wait_sec"].is_number_integer()) {
		args_.wait_sec = std::clamp(untrusted_args["wait_sec"].get<int>(), 0, 120);
	}

	if (untrusted_args.contains("parameters")) {
		if (!untrusted_args["parameters"].is_object()) {
			out_error = "Parameter 'parameters' must be a JSON object mapping parameter names to values";
			return false;
		}
		for (const auto &[untrusted_k, untrusted_v] : untrusted_args["parameters"].items()) {
			if (!ctre::match<R"([a-zA-Z_][a-zA-Z_0-9]*)">(untrusted_k)) {
				out_error = "Invalid Verilog parameter name in 'parameters'";
				return false;
			}
			std::string untrusted_val;
			if (untrusted_v.is_string()) {
				untrusted_val = untrusted_v.get<std::string>();
			} else if (untrusted_v.is_number_integer()) {
				untrusted_val = std::to_string(untrusted_v.get<long long>());
			} else {
				out_error = "Parameter values in 'parameters' must be integers or strings";
				return false;
			}
			if (untrusted_val.empty() || !ctre::match<R"([0-9a-zA-Z_'+\-]+)">(untrusted_val)) {
				out_error = "Invalid Verilog parameter literal in 'parameters'";
				return false;
			}
			args_.parameters[untrusted_k] = untrusted_val;
		}
	}

	if (untrusted_args.contains("verbose") && untrusted_args["verbose"].is_boolean()) {
		args_.verbose = untrusted_args["verbose"].get<bool>();
	}

	if (untrusted_args.contains("mutations") && untrusted_args["mutations"].is_number_integer()) {
		args_.mutations = std::clamp(untrusted_args["mutations"].get<int>(), 1, 500);
	}

	if (untrusted_args.contains("max_findings") && untrusted_args["max_findings"].is_number_integer()) {
		args_.max_findings = std::clamp(untrusted_args["max_findings"].get<int>(), 1, 50);
	}

	if (untrusted_args.contains("seed") && untrusted_args["seed"].is_number_integer()) {
		args_.seed = untrusted_args["seed"].get<int>();
	}

	if (untrusted_args.contains("skip_sim") && untrusted_args["skip_sim"].is_boolean()) {
		args_.skip_sim = untrusted_args["skip_sim"].get<bool>();
	}

	if (untrusted_args.contains("include_submodules") && untrusted_args["include_submodules"].is_boolean()) {
		args_.include_submodules = untrusted_args["include_submodules"].get<bool>();
	}

	if (untrusted_args.contains("level") && untrusted_args["level"].is_string()) {
		std::string untrusted_lvl = untrusted_args["level"].get<std::string>();
		if (untrusted_lvl != "quick" && untrusted_lvl != "comprehensive" && untrusted_lvl != "extreme") {
			out_error = "Parameter 'level' must be one of: 'quick', 'comprehensive', 'extreme'";
			return false;
		}
		args_.level = untrusted_lvl;
	}

	if (untrusted_args.contains("include_unverified") && untrusted_args["include_unverified"].is_boolean()) {
		args_.include_unverified = untrusted_args["include_unverified"].get<bool>();
	}

	if (untrusted_args.contains("keep_workdir") && untrusted_args["keep_workdir"].is_boolean()) {
		args_.keep_workdir = untrusted_args["keep_workdir"].get<bool>();
	}

	return true;
}

std::unique_ptr<agentlib::llm_tool> verilog_formal_validator::create_tool_impl(const nlohmann::json &/*untrusted_args*/) const
{
	return std::make_unique<verilog_formal_tool>(args_);
}

} // namespace tools

extern "C" {

void register_verilog_formal(void)
{
	agentlib::tool_registry::get_instance().register_validator(
		[]() { return std::make_unique<tools::verilog_formal_validator>(); }
	);
}

void unregister_verilog_formal(void)
{
	agentlib::tool_registry::get_instance().unregister_validator("verilog_formal");
}

}
