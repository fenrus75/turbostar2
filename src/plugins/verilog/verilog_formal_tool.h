#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "agentlib/background_task_manager.h"
#include "agentlib/llm_tool_action.h"

namespace tools
{

struct verilog_formal_args {
	std::string requested_module;               // Optional target RTL module; if empty, runs all modules with formal/*_props.sv
	std::string mode{"all"};                    // "bmc", "prove", "cover", "prove+cover", "bmc+cover", "all", "mutate", "gaps", or "git_equiv"
	std::string git_ref{"HEAD"};                // Git revision/ref for mode="git_equiv" (default: "HEAD")
	int depth{20};                              // BMC / prove / cover depth in steps
	std::string solver{"auto"};                 // "auto", "bitwuzla", "yices", or "z3"
	int timeout_sec{600};                       // Per-module SBY timeout in seconds (1..3600)
	std::optional<int> wait_sec;                // Optional bounded wait before auto-backgrounding (0 = immediate async)
	bool mode_explicit{false};                  // True when caller explicitly supplied 'mode' (overrides // formal: pragma)
	bool depth_explicit{false};                 // True when caller explicitly supplied 'depth' (overrides // formal: pragma)
	bool solver_explicit{false};                // True when caller explicitly supplied 'solver' (overrides // formal: pragma)
	bool timeout_explicit{false};               // True when caller explicitly supplied 'timeout_sec' (overrides // formal: pragma)
	std::map<std::string, std::string> parameters; // Optional Verilog parameter overrides (e.g. COUNTER_BITS=4)
	bool verbose{false};                        // When true, inline all passing coverpoint tables (full report is always in system://verilog/formal.md)
	std::optional<int> mutations;               // Optional mutation sample budget for mode="mutate" / "gaps" (1..500)
	int max_findings{5};                        // Target distinct non-equivalent gaps before early-stopping in mode="gaps" (1..50)
	int seed{1};                                // Deterministic PRNG seed for `yosys mutate -list`
	bool skip_sim{false};                       // When true, skip Verilator testbench screening in mode="mutate"/"gaps"
	bool include_submodules{false};             // When true, also mutate child submodules that have their own *_props.sv or unit TBs
	std::string level{"quick"};                 // Max testbench tier for Stage-3 sim screening in mode="mutate"/"gaps" ("quick", "comprehensive", "extreme")
	bool include_unverified{false};             // When true, project-wide mode="mutate" also includes RTL modules without formal/*_props.sv
	bool keep_workdir{false};                   // When true, retain SBY working directory under tmp://sby_formal/ for debugging
};

// Optional per-module overrides parsed from `// formal: key=value ...` comment pragmas in formal/*_props.sv.
struct formal_pragma_config {
	std::optional<int> depth;
	std::optional<int> timeout_sec;
	std::optional<std::string> solver;
	std::optional<std::string> mode;
	std::optional<int> mutations;
	std::set<std::string> ignore_outputs;
	std::map<std::string, std::string> parameters;
};

// Static audit finding for a consumer `assume(...)` without a matching producer `assert(...)`.
struct unpaired_assume_finding {
	std::string consumer_module;
	std::string file;
	int line{0};
	std::string assume_expr;
	std::string reason;
};

class verilog_formal_tool : public agentlib::llm_tool_action
{
      public:
	explicit verilog_formal_tool(verilog_formal_args args);

	bool validate_runtime(const agentlib::tool_context &ctx, std::string &out_error) const override;
	std::string execute(agentlib::tool_context &ctx) override;

	// Validate a git ref/revision string for mode="git_equiv" (blocks option injection and shell metacharacters).
	static bool is_valid_git_ref(/* untrusted */ std::string_view ref) noexcept;

	// Parse `// formal: depth=N timeout=T solver=S mode=M` comment pragmas from bound formal property files.
	static formal_pragma_config parse_formal_pragmas(std::span<const std::string> formal_files);

	// Resolve effective per-module formal settings with precedence: explicit tool arg > file pragma > tool default.
	static void resolve_module_formal_config(const verilog_formal_args &args,
	                                         const formal_pragma_config &pragma,
	                                         int &out_depth,
	                                         bool &out_depth_from_pragma,
	                                         int &out_timeout_sec,
	                                         std::string &out_solver,
	                                         std::string &out_mode);

	// One-shot per-session hint suggesting `// formal: depth=N` when the caller explicitly passes a non-default depth.
	static std::string maybe_format_depth_pragma_hint(int explicit_depth, std::string_view formal_file_rel);
	// One-shot per-session hint suggesting `// formal: timeout=N` when a formal task times out.
	static std::string maybe_format_timeout_pragma_hint(int current_timeout_sec, std::string_view formal_file_rel);
	static void reset_session_hints_for_test() noexcept;

	// Static audit: returns declared output/inout ports of module_name that are not referenced
	// (directly or via local helper assignments / bind remappings) by any `assert` in the
	// module's RTL source or bound formal property files.
	static std::vector<std::string> find_unchecked_output_ports(std::string_view module_name,
	                                                            std::span<const std::string> rtl_files,
	                                                            std::span<const std::string> formal_files);

	// Static audit: returns true if the bound formal property files contain at least one `assume`
	// constraint but zero `cover` reachability statements (risk of undetected vacuous proofs).
	static bool has_assumes_without_covers(std::span<const std::string> formal_files);

	// Static diagnostic: scans module_name's RTL source for `always_comb begin ... end` blocks
	// where signals are assigned inside `case`/`if` branches without a top-of-block default assignment
	// (which under read_slang + smtbmc can leave unconstrained SMT bits during k-induction).
	static std::vector<std::string> find_always_comb_missing_defaults(std::string_view module_name,
	                                                                  std::span<const std::string> rtl_files);

	// Static audit: traces non-reset `assume(...)` constraints on consumer_module's input ports through
	// parent RTL instantiations back to driving producer modules and reports any assume lacking a matching
	// producer `assert(...)` guarantee.
	static std::vector<unpaired_assume_finding> audit_assume_guarantee_pairs(
		std::string_view consumer_module,
		std::span<const std::string> rtl_files,
		std::span<const std::string> formal_files,
		const std::string &project_root = ""
	);

	// RAII lock guard serializing overlapping formal tasks on the same (project, module, task)
	// while allowing disjoint tasks (e.g. parallel `prove` and `cover` on the same module)
	// to run concurrently without deadlock.
	struct scoped_formal_task_lock {
		std::vector<std::shared_ptr<std::mutex>> owned_mutexes;
		std::vector<std::unique_lock<std::mutex>> locks;
	};

	// Allocate a unique per-invocation SBY working directory under `formal_work_root` so
	// concurrent `verilog_formal` calls on the same module never collide on `fs::remove_all`.
	static std::filesystem::path make_unique_formal_workdir(const std::filesystem::path &formal_work_root,
	                                                        std::string_view module_name,
	                                                        std::string_view mode_name);

	// Acquire sorted per-(project_root, module_name, task) locks for all tasks in `tasks`.
	static scoped_formal_task_lock acquire_formal_task_locks(std::string_view project_root,
	                                                         std::string_view module_name,
	                                                         std::span<const std::string> tasks);

	// Collect staged $readmem/$fopen data files under `stage_dir` as (sby_dest_rel, canonical_src)
	// pairs without dereferencing symlinks into `/../` relative paths (which SymbiYosys rejects).
	static std::vector<std::pair<std::string, std::string>> collect_sby_staged_files(
	    const std::filesystem::path &stage_dir,
	    const std::filesystem::path &exclude_file = {});

	// Detect `smt2: ERROR: Found logic loop in module <M>! See cell <C>` in SBY output.
	// Returns (module_name, cell_name) if matched, or empty pair if not present.
	static std::pair<std::string, std::string> parse_smt2_logic_loop_target(std::string_view sby_output);

	// Format a structured Markdown loop-diagnosis block from the sectioned Yosys diagnostic log
	// (`=== CELL_DUMP ===`, `=== MEM_V2_DUMP ===`, `=== PREP_STAT ===`, `=== TRUE_SCC ===`, `=== ALL_SCC ===`).
	static std::string format_smt2_loop_diagnostics(std::string_view module_name,
	                                                std::string_view cell_name,
	                                                std::string_view yosys_diag_output,
	                                                std::string_view project_root);

      private:
	std::string execute_with_handle(agentlib::tool_context &ctx,
	                                agentlib::background_task_handle &handle,
	                                bool &out_ok,
	                                std::string &out_summary);
	verilog_formal_args args_;
};

} // namespace tools
