#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <span>
#include <optional>

namespace verilog {

/**
 * @brief Configuration data for FPGA synthesis and place-and-route targeting.
 */
struct fpga_target_config {
	std::string target;           // FPGA architecture/target, e.g. "ice40", "generic", "ecp5"
	std::string device;           // Device type or flag, e.g. "hx8k" or "--hx8k"
	std::string package;          // Package type or flag, e.g. "cb132" or "--package cb132"
	std::string top_module;       // Synthesizable top-level module name, e.g. "main"
	double freq_mhz{0.0};         // Target clock frequency in MHz, e.g. 60.0
	std::string pcf_file;         // Physical constraints file path, e.g. "pcf/cu.pcf"
	std::string sv_path;          // Root directory for synthesizable RTL, e.g. "sv" or "src"
	std::string yosys_synth_args; // Additional synthesis args, e.g. "-abc9"
	std::string nextpnr_args;     // Additional nextpnr PnR args, e.g. "--placer-heap-timingweight 30"
	std::string sby_path;         // Optional explicit path to SymbiYosys (sby) executable
	std::string toggle_info{"coverage"}; // Toggle-activity reporting: "always", "coverage" (default), or "never"
	int port_depth_goal{20};             // Max port-boundary LUT depth before showing exact count (0 = always exact)
	bool no_flatten{false};              // Keep module hierarchy during Yosys abc9 synthesis (-noflatten) to avoid giant AIGs
	bool no_abc9{false};                 // Replace abc9 with classic abc -lut {4,6} by splitting synth_<target> around map_luts
	std::string liberty_file;            // Optional explicit standard-cell .lib path for ASIC targets (auto-resolved if empty)
	std::vector<std::string> extra_sources; // Additional project-relative board/IP files or dirs for synthesis/PnR/area (excluded from unit sim/formal)
	std::string post_fasm_script;           // Optional project-relative script executed on <mod>.fasm before bitstream packing (fail-closed)
	std::string prjxray_db;                 // Optional explicit Project X-Ray database directory override (auto-detected if empty)
	std::string active_config_file; // Source file path loaded from or written to
};

/**
 * @brief Association between a testbench file, one or more RTL modules, and a test level tier.
 */
struct testbench_entry {
	std::string testbench;            // Project-relative path to the testbench file, e.g. "tb/tb_alu.sv"
	std::vector<std::string> modules; // Canonical RTL module names tested by this testbench, e.g. ["alu_mod"]
	std::string level{"quick"};       // Test tier: "quick", "comprehensive", or "extreme"
};

/**
 * @brief Discovered open-source ASIC PDK installation (e.g. sky130A, gf180mcuD, ihp-sg13g2).
 */
struct detected_asic_pdk {
	std::string name;        // Variant directory name, e.g. "gf180mcuD", "sky130A", "ihp-sg13g2"
	std::string path;        // Full directory path to the PDK variant root
	bool has_stdcells{false}; // True if libs.ref contains standard-cell libraries (*_sc_* / *stdcell*)
	bool has_sram{false};     // True if libs.ref contains hard SRAM macro libraries (*sram*)
};

enum class yosys_slang_mode {
	none,    // `read_slang` is unavailable
	builtin, // `read_slang` is compiled directly into `yosys` (Yosys 0.72+ / oss-cad-suite 2026+)
	plugin,  // `read_slang` requires `-m slang` / `plugin -i slang` (older oss-cad-suite)
};

/**
 * @brief Discovered hardware EDA tools installed on the host system.
 */
struct fpga_system_tools {
	// Core simulation & lint toolchain
	std::string verilator_path;
	std::string verilator_version;
	bool verilator_has_covergroups{false};
	std::string verilator_coverage_path;
	std::string cxx_compiler_path;
	std::string make_path;
	std::string ccache_path;

	// Synthesis & place-and-route toolchain
	std::string yosys_path;
	std::string yosys_version;
	std::optional<bool> yosys_has_slang;         // Probed when probe_versions=true: whether `yosys` supports `read_slang` (built-in or plugin)
	std::optional<yosys_slang_mode> yosys_slang; // Built-in vs loadable plugin vs none
	std::string nextpnr_ice40_path;
	std::string nextpnr_generic_path;
	std::string nextpnr_ecp5_path;
	std::string nextpnr_himbaechel_path;
	std::string nextpnr_himbaechel_xilinx_path;         // `nextpnr-himbaechel` binary built with `xilinx` uarch (preferred over legacy nextpnr-xilinx)
	std::string nextpnr_xilinx_path;                    // Legacy `nextpnr-xilinx` fallback
	std::vector<std::string> himbaechel_xilinx_chipdbs; // Discovered `chipdb-xc7*.bin` for nextpnr-himbaechel
	std::vector<std::string> xilinx_chipdbs;            // Discovered `xc7*.bin` chipdbs for legacy nextpnr-xilinx

	// Formal verification & equivalence toolchain
	std::string sby_path;
	std::string sby_version;
	std::string yosys_smtbmc_path;
	std::string eqy_path;

	// Optional hardware-in-the-loop & ecosystem tools
	std::string icepack_path;
	std::string ecppack_path;
	std::string xc7frames2bit_path; // Project X-Ray frames -> .bit packer for Xilinx 7-Series
	std::string fasm2frames_path;   // Project X-Ray fasm2frames (executable or utils/fasm2frames.py)
	std::string prjxray_db_dir;     // Project X-Ray database root (containing artix7/, spartan7/, zynq7/, kintex7/)
	std::string openfpgaloader_path;
	std::string verible_lint_path;
	std::string svlint_path;
	std::string iverilog_path;
	std::string cocotb_config_path;

	// Open-source ASIC timing, PnR, & PDK ecosystem
	std::string opensta_path;
	std::string opensta_version;
	std::string openroad_path;
	std::string librelane_path;
	std::string magic_path;
	std::string netgen_path;
	std::vector<detected_asic_pdk> available_pdks;

	std::vector<std::string> available_targets;     // e.g. ["ice40", "generic"]
	std::vector<std::string> available_smt_solvers; // e.g. ["bitwuzla", "yices", "z3"]
};

/**
 * @brief Project FPGA settings manager.
 *
 * Reads and persists FPGA configuration in turbostar.json or project.json,
 * scans for pin constraint files (*.pcf), inspects installed EDA tools on PATH,
 * and generates actionable guidance for LLMs when parameters are missing.
 */
class fpga_project_settings {
public:
	// Set/query whether Verilog/VCD tools are running inside the standalone CLI (turbostar-verilog)
	// so follow-up hints and remediation messages emit CLI commands instead of LLM tool call JSON.
	static void set_cli_mode(bool cli) noexcept;
	static bool is_cli_mode() noexcept;

	// Validate and shell-escape whitespace-separated CLI flags (e.g. nextpnr_args).
	// Rejects shell metacharacters and '..' traversal; escapes each token with fs_utils::escape_shell_arg.
	static bool format_safe_cli_args(std::string_view untrusted_args, std::string &out_escaped, std::string &out_error);

	// Validate a strict Verilog/SystemVerilog identifier (^[a-zA-Z_][a-zA-Z0-9_$]*$, max 256 chars).
	// Blocks shell/Yosys injection characters (;, !, spaces, quotes, $, /, ..).
	static bool is_valid_verilog_identifier(std::string_view untrusted_ident) noexcept;

	// Validate an FPGA or open-ASIC target architecture name against the supported allowlist
	// ("ice40", "ecp5", "generic", "xilinx", "xc7", "artix7", "gowin", "gf180mcu", "gf180", "sky130", "ihp_sg13g2").
	static bool is_valid_target(std::string_view untrusted_target) noexcept;

	// Return true if target is an open-source ASIC PDK target ("gf180mcu", "gf180", "sky130", "ihp_sg13g2", "ihp-sg13g2", "sg13g2").
	static bool is_asic_target(std::string_view target) noexcept;

	// Return true if target is a Xilinx 7-Series / Artix-7 target ("xc7", "artix7", "artix-7", "xilinx").
	static bool is_xc7_target(std::string_view target) noexcept;

	// Find a `nextpnr-himbaechel` executable supporting the requested uarch (e.g. "xilinx"),
	// scanning all PATH entries plus ~/.local/bin so a Xilinx-enabled build is found even when
	// an OSS CAD Suite `nextpnr-himbaechel` (without xilinx uarch) appears earlier on PATH.
	[[nodiscard]] static std::string find_himbaechel_with_uarch(std::string_view uarch);

	// Discover installed `nextpnr-himbaechel` Xilinx `chipdb-xc7*.bin` files.
	[[nodiscard]] static std::vector<std::string> detect_himbaechel_xilinx_chipdbs(
	    std::string_view project_root = "",
	    std::string_view himbaechel_bin = "");

	// Resolve a short/friendly Xilinx device + optional package into a full `nextpnr-himbaechel`
	// part name (e.g. "xc7a100t" -> "xc7a100tcsg324-1", "xc7a50t" -> "xc7a50tcsg324-1").
	[[nodiscard]] static std::string resolve_himbaechel_xilinx_device(std::string_view device,
	                                                                  std::string_view package = "");

	// Generate a small `--pre-pack` Python script for `nextpnr-himbaechel` (xilinx uarch) that
	// assigns free `IOB33.PAD` BELs + `LVCMOS33` to any unconstrained top-level I/O ports so
	// unconstrained designs and standalone submodules pack and route cleanly without a board XDC.
	static bool generate_himbaechel_autopins_script(std::string_view out_py_path);

	// Locate Yosys's Xilinx 7-Series primitive cell libraries (`xilinx/cells_sim.v` and `xilinx/cells_xtra.v`)
	// relative to `yosys_bin` (or `yosys-config --datdir`) so `read_slang` and `verilator --lint-only`
	// elaborate PLLE2_BASE, BUFG, ISERDESE2, OSERDESE2, IDELAYE2, IDELAYCTRL, OBUFDS, IOBUFDS, etc.
	[[nodiscard]] static std::vector<std::string> find_yosys_xilinx_cell_libs(std::string_view yosys_bin);

	// Return the Yosys pre-read command that loads Xilinx 7-Series core primitives (`cells_sim.v`)
	// as Yosys blackboxes/whiteboxes (`read_verilog -lib -specify +/xilinx/cells_sim.v; `) for xc7 targets,
	// or empty string for non-xc7 targets.
	[[nodiscard]] static std::string_view yosys_xilinx_pre_read_cmd(std::string_view target) noexcept;

	// Return `read_slang` flags for xc7 targets: `-Wno-undefined-param-override`, `-v <cells_xtra_slang.v>`
	// (a cached copy of Yosys's `cells_xtra.v` with `parameter real` lines stripped so `read_slang` does not
	// fail converting `real` to bits), and `--blackboxed-module <PRIM>` for Xilinx 7-Series hard primitives
	// (PLLE2_BASE, ISERDESE2, OSERDESE2, IDELAYE2, IDELAYCTRL, IOBUFDS, OBUFDS, etc.) so 100% of their
	// integer/string parameter overrides are preserved through `synth_xilinx` into `nextpnr-himbaechel`.
	[[nodiscard]] static std::string yosys_xilinx_slang_flags(std::string_view target,
	                                                          std::string_view yosys_bin);

	// Scan RTL source files for Xilinx 7-Series primitive instantiations (PLLE2_BASE, PLLE2_ADV,
	// MMCME2_BASE, MMCME2_ADV, IDELAYE2, ODELAYE2) that override `parameter real` parameters
	// (dropped by `read_slang` because `cells_xtra_slang.v` strips `parameter real` declarations).
	// Returns a Yosys `setparam` command sequence to run right after `read_slang` so `nextpnr-himbaechel`
	// receives exact float parameters (e.g. CLKOUT3_PHASE=90.0, CLKIN1_PERIOD=10.0, REFCLK_FREQUENCY=200.0).
	[[nodiscard]] static std::string yosys_xilinx_real_param_setparam_cmd(
	    std::string_view target,
	    std::span<const std::string> source_files);

	// Resolve Project X-Ray family database directory (e.g. <db_root>/artix7) and part.yaml path
	// for a Xilinx 7-Series part name (e.g. "xc7a100tftg256-1"). Returns true if part.yaml exists.
	[[nodiscard]] static bool resolve_prjxray_family_db(
	    std::string_view db_root,
	    std::string_view part,
	    std::string &out_family_db,
	    std::string &out_part_yaml);

	// Expand project-relative `extra_sources` entries (files or directories) into deduplicated
	// synthesizable `.sv`/`.v` file paths inside `project_root`.
	[[nodiscard]] static std::vector<std::string> expand_extra_sources(
	    std::string_view project_root,
	    std::span<const std::string> extra_sources);

	// Inspect `nextpnr-himbaechel` / `nextpnr-xilinx` output for Vivado-specific XDC directive
	// warnings/errors (e.g. set_false_path, IN_TERM, SLEW) and return a concise Markdown callout.
	[[nodiscard]] static std::string format_xdc_unsupported_hints(std::string_view pnr_output);

	// Discover installed legacy `nextpnr-xilinx` `.bin` chipdb files (project root, $NEXTPNR_XILINX_CHIPDB,
	// ~/.local/share/nextpnr-xilinx, /usr/local/share/nextpnr-xilinx, /usr/share/nextpnr-xilinx,
	// /usr/share/nextpnr/xilinx).
	[[nodiscard]] static std::vector<std::string> detect_xilinx_chipdbs(std::string_view project_root = "");

	// Resolve the best matching legacy `nextpnr-xilinx` `.bin` chipdb path for `device` (e.g. "xc7a100t",
	// "100t", "xc7a100tcsg324-1"). Returns empty string if no chipdb is installed.
	[[nodiscard]] static std::string find_xilinx_chipdb(std::string_view device,
	                                                    std::string_view project_root = "");

	// Generate a minimal IOSTANDARD LVCMOS33 `.xdc` file from a Yosys JSON netlist's top-level
	// ports so unconstrained modules/submodules pack and route cleanly in `nextpnr-xilinx`.
	static bool generate_default_xilinx_xdc(std::string_view synth_json_path,
	                                        std::string_view top_module,
	                                        std::string_view out_xdc_path);

	// Resolve a standard-cell Liberty (.lib) file for an ASIC target (honoring configured_liberty if present,
	// otherwise auto-selecting a typical-corner .lib from detect_installed_pdks()).
	[[nodiscard]] static std::string resolve_asic_liberty_file(
	    std::string_view target,
	    std::string_view configured_liberty = "",
	    std::span<const std::string> extra_pdk_roots = {});

	/**
	 * @brief Per-cell area and sequential classification parsed from a Liberty (.lib) file.
	 */
	struct liberty_cell_info {
		double area_um2{0.0};
		bool is_ff{false};
		bool is_resettable_ff{false}; // True for FFs with async/sync clear/preset (e.g. dffrnq, dfrtp, dfstp)
	};

	/**
	 * @brief Cached Liberty (.lib) cell area lookup table + reference NAND2/FF areas.
	 */
	struct liberty_area_table {
		std::unordered_map<std::string, liberty_cell_info> cells;
		double nand2_area_um2{0.0};
		double min_ff_area_um2{0.0}; // Smallest DFF cell area in µm² (for estimating FF-array area penalty)
		std::string corner_label;
	};

	// Parse (and cache in memory per path) cell areas and FF flags from a Liberty (.lib) file.
	[[nodiscard]] static const liberty_area_table &load_liberty_area_table(std::string_view liberty_path);

	// Materialize the Yosys `memory_libmap` rule file + blackbox Verilog stub used to map
	// large synchronous-read memories (>= 512x8) to ASIC SRAM macro cells instead of FFs.
	static bool ensure_asic_sram_libmap_files(std::string &out_quoted_lib, std::string &out_quoted_bb);

	// Validate and shell-escape a single nextpnr device flag (e.g. "hx8k" -> "'--hx8k'", "--up5k" -> "'--up5k'").
	static bool format_safe_device_flag(std::string_view untrusted_device, std::string &out_escaped, std::string &out_error);

	// Validate and shell-escape a nextpnr package flag (e.g. "ct256" -> "--package 'ct256'",
	// or "--package ct256" -> "'--package' 'ct256'").
	static bool format_safe_package_flag(std::string_view untrusted_package, std::string &out_escaped, std::string &out_error);

	// Validate whitespace-separated Yosys pass flags (e.g. "-abc9 -dffe_min_ce_use 4").
	// Strictly blocks Yosys command separators (';'), shell escapes ('!'), quotes, newlines, and '..'.
	static bool format_safe_yosys_args(std::string_view untrusted_args, std::string &out_safe, std::string &out_error);

	// Safely double-quote a filesystem path for embedding inside a Yosys -p script,
	// rejecting paths containing quotes or control characters.
	static bool quote_yosys_path(std::string_view path, std::string &out_quoted, std::string &out_error);

	// Collect deduplicated canonical include search directories for Verilog/SystemVerilog frontends:
	// project_root, sv_path, subdirectories under sv_path containing .vh/.svh headers, and unique
	// parent directories of source_files.
	static std::vector<std::string> collect_include_dirs(std::string_view project_root,
	                                                     std::string_view sv_path,
	                                                     std::span<const std::string> source_files = {});

	// Format `-I<dir>` flags safe for Yosys/SBY scripts (`read_slang`, `read_verilog`, `read -sv`),
	// skipping any path containing disallowed control or injection characters.
	static std::string format_yosys_include_flags(std::span<const std::string> include_dirs);

	// Cached 3-state probe for how `yosys_bin` provides `read_slang` (built-in in Yosys 0.72+,
	// loadable `-m slang` / `plugin -i slang` in older oss-cad-suite builds, or unavailable).
	static yosys_slang_mode yosys_detect_slang_mode(std::string_view yosys_bin);

	// Cached probe for whether `yosys_bin` supports `read_slang` (either built-in or via plugin).
	static bool yosys_supports_slang(std::string_view yosys_bin);

	// Returns `" -m slang"` when `yosys_bin` needs the loadable plugin, or `""` when built-in/absent.
	static std::string_view yosys_slang_cli_flag(std::string_view yosys_bin);

	// Returns `"plugin -i slang\n"` when `yosys_bin` needs the loadable plugin, or `""` when built-in/absent.
	static std::string_view yosys_slang_script_prefix(std::string_view yosys_bin);

	// Cached probe for whether `yosys_bin`'s `prep` pass supports `-formal` (Yosys 0.72+).
	static bool yosys_prep_supports_formal(std::string_view yosys_bin);

	// Cached probe for whether `verilator_bin` supports SystemVerilog `covergroup` / `coverpoint`.
	static bool verilator_supports_covergroups(std::string_view verilator_bin);

	/**
	 * @brief Parameters for constructing a Yosys FPGA target synthesis pipeline.
	 */
	struct yosys_synth_options {
		std::string_view target;              // "ecp5", "ice40", "gowin", "xc7", "gf180mcu", "sky130", "ihp_sg13g2"
		std::string_view top_module;          // Validated top module name (empty omits -top)
		std::string_view quoted_out_json;     // Already quoted output JSON path (from quote_yosys_path)
		std::string_view safe_yosys_args{};   // Already validated extra args (from format_safe_yosys_args)
		std::string_view quoted_liberty_file{}; // Already quoted .lib path (required for ASIC targets)
		double clock_period_ps{0.0};          // Optional target clock period in ps for ASIC `abc -D`
		bool no_flatten{false};               // Pass -noflatten during mapping, then flatten; opt_clean before write_json
		bool no_abc9{false};                  // Split around map_luts and run classic abc -lut {4,6} instead of abc9
		bool run_check{false};                // Run Yosys `check` pass (used by verilog_compile)
	};

	// Build the Yosys synthesis script fragment for a supported FPGA target.
	// Handles -noflatten (hierarchical LUT mapping + post-map flatten) and no_abc9
	// (splitting around map_luts for Yosys 0.71+ where -noabc9 was removed).
	// Returns empty string if target is not a recognized FPGA synth_<target> family.
	static std::string build_yosys_fpga_synth_script(const yosys_synth_options &opts);

	// Detect EDA tool binaries installed on PATH (and optional configured sby_path).
	// Set probe_versions=true to also query concise --version strings for core tools.
	static fpga_system_tools detect_system_tools(std::string_view configured_sby_path = "", bool probe_versions = false);

	// Discover installed open-source ASIC PDKs (sky130*, gf180mcu*, ihp-sg13g2) from standard
	// environment variables (PDK_ROOT, CIEL_HOME, VOLARE_HOME, OPEN_PDKS_ROOT), ~/.ciel, ~/.volare,
	// and /usr/share/pdk. Optional `extra_roots` are searched first (useful for tests/custom paths).
	[[nodiscard]] static std::vector<detected_asic_pdk> detect_installed_pdks(
	    std::span<const std::string> extra_roots = {});

	// Auto-detect synthesizable RTL directory (checks "sv", "rtl", "src", or ".")
	static std::string detect_sv_path(std::string_view project_root);

	// Scan project directory for *.pcf constraint files
	static std::vector<std::string> scan_pcf_files(std::string_view project_root);

	// Load configuration from project_root (checks turbostar.json then project.json)
	static bool load_from_project(std::string_view project_root, fpga_target_config &out_cfg, std::string &out_error);

	// Save or update configuration in project_root with 2-space formatted JSON
	static bool save_to_project(std::string_view project_root, const fpga_target_config &cfg, std::string &out_path_used, std::string &out_error);
	static bool save_to_project(std::string_view project_root, fpga_target_config &cfg, std::string &out_path_used, std::string &out_error);
	// Check if all mandatory fields for PNR are present
	static bool is_complete(const fpga_target_config &cfg, std::vector<std::string> &out_missing_fields);

	// Produce actionable guidance explaining missing parameters and how to resolve them
	static std::string format_guidance(std::string_view project_root, const fpga_target_config &cfg,
	                                   const fpga_system_tools &tools, std::span<const std::string> pcf_files);

	// Format a Markdown summary of current project FPGA settings and detected environment
	static std::string format_summary(const fpga_target_config &cfg, const fpga_system_tools &tools,
	                                  std::span<const std::string> pcf_files);

	// Normalize a test level string ("quick", "comprehensive", "extreme"); returns empty string if unrecognized
	static std::string normalize_test_level(std::string_view level);

	// Return cumulative numeric rank for a test level ("quick" -> 1, "comprehensive" -> 2, "extreme" -> 3)
	static int test_level_rank(std::string_view level) noexcept;

	// Load configured testbench associations from turbostar.json / project.json
	static bool load_testbenches(std::string_view project_root, std::vector<testbench_entry> &out_entries,
	                             std::string &out_config_path, std::string &out_error);

	// Save configured testbench associations into turbostar.json / project.json preserving existing keys
	static bool save_testbenches(std::string_view project_root, std::span<const testbench_entry> entries,
	                             std::string &out_path_used, std::string &out_error);

	// Load modules configured with default hierarchical=true from turbostar.json / project.json
	static bool load_hierarchical_modules(std::string_view project_root, std::vector<std::string> &out_modules,
	                                      std::string &out_error);

	// Save modules configured with default hierarchical=true into turbostar.json / project.json
	static bool save_hierarchical_modules(std::string_view project_root, std::span<const std::string> modules,
	                                      std::string &out_path_used, std::string &out_error);

	/**
	 * @brief Per-file synthesis overrides parsed from `// synth: ...` comment pragmas in RTL files.
	 *
	 * Recognized tokens (case-insensitive, separated by whitespace/commas/semicolons):
	 *   - `no_flatten` / `noflatten` / `no-flatten` -> no_flatten = true
	 *   - `flatten`                                 -> no_flatten = false
	 *   - `no_abc9` / `noabc9` / `no-abc9`          -> no_abc9 = true
	 *   - `abc9`                                    -> no_abc9 = false
	 * Precedence across all synthesis tools: explicit tool arg > file pragma > turbostar.json > default.
	 */
	struct synth_file_pragmas {
		std::optional<bool> no_flatten;
		std::optional<bool> no_abc9;
	};

	// Parse `// synth: ...` pragmas from in-memory SystemVerilog/Verilog source text.
	[[nodiscard]] static synth_file_pragmas parse_synth_pragmas_from_source(std::string_view source);

	// Parse `// synth: ...` pragmas from a single RTL source file path.
	[[nodiscard]] static synth_file_pragmas parse_synth_pragmas_from_file(std::string_view safe_sv_path);

	// Locate the source file declaring `module_name` within `source_files` and parse its `// synth:` pragmas.
	[[nodiscard]] static synth_file_pragmas parse_synth_pragmas_for_module(std::string_view module_name,
	                                                                       std::span<const std::string> source_files);
};

} // namespace verilog
