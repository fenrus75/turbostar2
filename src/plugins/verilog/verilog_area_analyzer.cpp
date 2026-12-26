#include "plugins/verilog/verilog_area_analyzer.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "fs_utils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctre.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>

namespace verilog {

namespace fs = std::filesystem;

namespace {

std::string to_lower_copy(std::string_view sv)
{
	std::string out;
	out.reserve(sv.size());
	for (unsigned char c : sv) {
		out.push_back(static_cast<char>(std::tolower(c)));
	}
	return out;
}

std::string trim_sv(std::string_view sv)
{
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
		sv.remove_suffix(1);
	}
	return std::string(sv);
}

enum class cell_category {
	lut,
	ff,
	carry,
	mux,
	bram,
	lutram,
	dsp,
	other,
	ignore // $scopeinfo, $buf, VCC, GND, etc.
};

cell_category classify_cell_type(std::string_view type) noexcept
{
	if (type == "$scopeinfo" || type == "VCC" || type == "GND" || type == "VHI" || type == "VLO" ||
	    type == "GSR" || type == "PUR" || type == "IB" || type == "OB" || type == "BB" ||
	    type == "BUFG" || type == "IBUF" || type == "OBUF") {
		return cell_category::ignore;
	}
	if (type == "LUT4" || type == "SB_LUT4" || type == "$lut" ||
	    type == "LUT1" || type == "LUT2" || type == "LUT3" || type == "LUT5" || type == "LUT6") {
		return cell_category::lut;
	}
	if (type == "TRELLIS_FF" || type.starts_with("SB_DFF") ||
	    type == "FDRE" || type == "FDSE" || type == "FDCE" || type == "FDPE" ||
	    type.starts_with("DFF") || type.starts_with("$dff") || type.starts_with("$sdff") ||
	    type.starts_with("$adff") || type.starts_with("$dffe") || type.starts_with("$_DFF") ||
	    type.starts_with("$_SDFF") || type.starts_with("$_DFFE")) {
		return cell_category::ff;
	}
	if (type == "CCU2C" || type == "SB_CARRY" || type == "CARRY4" || type == "ALU") {
		return cell_category::carry;
	}
	if (type == "PFUMX" || type == "L6MUX21" || type == "MUXF7" || type == "MUXF8" ||
	    type.starts_with("MUX2_LUT")) {
		return cell_category::mux;
	}
	// Distributed LUTRAM (must NOT count against hard Block RAM capacity!)
	if (type == "TRELLIS_DPR16X4" || type == "TRELLIS_RAM16X2" ||
	    type == "RAM32M" || type == "RAM64M" || type.starts_with("RAM32X1") ||
	    type.starts_with("RAM64X1") || type.starts_with("RAM128X1")) {
		return cell_category::lutram;
	}
	// Hard Block RAM primitives
	if (type == "DP16KD" || type == "PDPW16KD" || type.starts_with("SB_RAM40") ||
	    type == "RAMB18E1" || type == "RAMB36E1" || type == "DPX9B" || type == "SP" || type == "SDP") {
		return cell_category::bram;
	}
	if (type == "MULT18X18D" || type == "SB_MAC16" || type == "DSP48E1" || type.starts_with("MULT")) {
		return cell_category::dsp;
	}
	return cell_category::other;
}

// Parse a Yosys parameter that may be stored as an integer or binary string ("00001000").
size_t parse_yosys_param_uint(const nlohmann::json &params, const char *key, size_t fallback = 0)
{
	if (!params.is_object() || !params.contains(key)) {
		return fallback;
	}
	const auto &v = params[key];
	if (v.is_number_unsigned()) {
		return v.get<size_t>();
	}
	if (v.is_number_integer()) {
		int64_t n = v.get<int64_t>();
		return n > 0 ? static_cast<size_t>(n) : 0;
	}
	if (v.is_string()) {
		std::string s = v.get<std::string>();
		if (s.empty()) {
			return fallback;
		}
		bool all_bin = true;
		for (char c : s) {
			if (c != '0' && c != '1') {
				all_bin = false;
				break;
			}
		}
		if (all_bin && s.size() <= 64) {
			size_t val = 0;
			for (char c : s) {
				val = (val << 1) | static_cast<size_t>(c - '0');
			}
			return val;
		}
		try {
			return static_cast<size_t>(std::stoull(s));
		} catch (...) {
			return fallback;
		}
	}
	return fallback;
}

// Extract unique (file, line) locations from a Yosys `src` attribute string
// (e.g. "src/alu.sv:42.3-42.20|src/alu.sv:55.1-55.10").
std::vector<std::pair<std::string, int>> parse_src_locations(std::string_view src_attr,
                                                             std::string_view project_root)
{
	std::vector<std::pair<std::string, int>> out;
	if (src_attr.empty()) {
		return out;
	}
	std::set<std::pair<std::string, int>> seen;
	std::error_code ec;
	fs::path canon_root = project_root.empty() ? fs::path{} : fs::weakly_canonical(project_root, ec);

	size_t pos = 0;
	while (pos < src_attr.size()) {
		size_t bar = src_attr.find('|', pos);
		std::string_view tok =
		    (bar == std::string_view::npos) ? src_attr.substr(pos) : src_attr.substr(pos, bar - pos);
		if (bar == std::string_view::npos) {
			pos = src_attr.size();
		} else {
			pos = bar + 1;
		}
		if (tok.empty()) {
			continue;
		}
		// Skip internal Yosys library paths (e.g. /usr/share/yosys/ecp5/cells_map.v:...)
		if (tok.find("/yosys/") != std::string_view::npos || tok.find("cells_map.v") != std::string_view::npos ||
		    tok.find("arith_map.v") != std::string_view::npos || tok.find("latches_map.v") != std::string_view::npos) {
			continue;
		}
		size_t colon = tok.rfind(':');
		if (colon == std::string_view::npos || colon == 0 || colon + 1 >= tok.size()) {
			continue;
		}
		std::string_view file_sv = tok.substr(0, colon);
		std::string_view line_sv = tok.substr(colon + 1);
		// Line portion can be "42.3-45.10" -> take leading integer
		int line_num = 0;
		for (char c : line_sv) {
			if (c >= '0' && c <= '9') {
				line_num = line_num * 10 + (c - '0');
			} else {
				break;
			}
		}
		if (line_num <= 0) {
			continue;
		}
		std::string norm_file(file_sv);
		if (!canon_root.empty()) {
			fs::path p(file_sv);
			if (p.is_absolute()) {
				fs::path cp = fs::weakly_canonical(p, ec);
				if (!ec && fs_utils::is_path_within_root(cp, canon_root)) {
					fs::path rel = fs::relative(cp, canon_root, ec);
					if (!ec && !rel.empty()) {
						norm_file = rel.generic_string();
					}
				}
			}
		}
		auto key = std::make_pair(std::move(norm_file), line_num);
		if (seen.insert(key).second) {
			out.push_back(std::move(key));
		}
	}
	return out;
}

// Extract up to `max_depth` hierarchical instance prefixes from a flattened Yosys cell or net name.
// Returns empty string if the name is anonymous ($abc$..., $auto$...) or top-level (no '.').
std::string extract_instance_prefix(std::string_view name, size_t max_depth = 1)
{
	if (name.empty() || max_depth == 0) {
		return "";
	}
	// Strip leading backslash if present
	if (name.front() == '\\') {
		name.remove_prefix(1);
	}
	// Strip nested `$flatten\` prefixes (e.g. `$flatten\u_fadd.$flatten\u_denorm.$abc$...`)
	std::string clean;
	clean.reserve(name.size());
	for (size_t i = 0; i < name.size();) {
		if (name.substr(i).starts_with("$flatten\\")) {
			i += 9;
			continue;
		}
		if (name[i] == '\\') {
			++i;
			continue;
		}
		clean.push_back(name[i++]);
	}
	std::string_view sv(clean);
	// Yosys abc9 sometimes names cells `$abc$12345$u_alu.foo`
	if (sv.starts_with("$abc$")) {
		size_t second_dollar = sv.find('$', 5);
		if (second_dollar != std::string_view::npos && second_dollar + 1 < sv.size()) {
			sv.remove_prefix(second_dollar + 1);
		}
	}
	if (sv.starts_with("$")) {
		return "";
	}
	// Split on '.' and take up to `max_depth` leading non-internal hierarchy segments
	// (always excluding the final leaf cell/wire segment).
	std::vector<std::string_view> parts;
	size_t pos = 0;
	while (pos < sv.size()) {
		size_t dot = sv.find('.', pos);
		if (dot == std::string_view::npos) {
			parts.push_back(sv.substr(pos));
			break;
		}
		parts.push_back(sv.substr(pos, dot - pos));
		pos = dot + 1;
	}
	if (parts.size() < 2) {
		return "";
	}
	const size_t limit = std::min(max_depth, parts.size() - 1);
	std::string out;
	for (size_t i = 0; i < limit; ++i) {
		if (parts[i].empty() || parts[i].starts_with("$")) {
			break;
		}
		if (!out.empty()) {
			out.push_back('.');
		}
		out.append(parts[i]);
	}
	return out;
}

// Extract single-line trimmed RTL source snippet from a file (with caching across calls).
class snippet_loader {
public:
	explicit snippet_loader(std::string_view project_root)
	{
		if (!project_root.empty()) {
			std::error_code ec;
			canon_root_ = fs::weakly_canonical(project_root, ec);
		}
	}

	std::string get_line(const std::string &file, int line_num)
	{
		if (file.empty() || line_num <= 0) {
			return "";
		}
		auto it = cache_.find(file);
		if (it == cache_.end()) {
			std::vector<std::string> lines;
			fs::path p(file);
			if (!p.is_absolute() && !canon_root_.empty()) {
				p = canon_root_ / p;
			}
			std::error_code ec;
			fs::path cp = fs::weakly_canonical(p, ec);
			bool allowed = !ec && fs::is_regular_file(cp, ec);
			if (allowed && !canon_root_.empty()) {
				allowed = fs_utils::is_path_within_root(cp, canon_root_);
			}
			if (allowed) {
				std::ifstream in(cp);
				std::string l;
				while (std::getline(in, l)) {
					lines.push_back(std::move(l));
				}
			}
			it = cache_.emplace(file, std::move(lines)).first;
		}
		const size_t idx = static_cast<size_t>(line_num - 1);
		if (idx >= it->second.size()) {
			return "";
		}
		std::string s = trim_sv(it->second[idx]);
		// Sanitize pipe/backtick characters for Markdown table cells
		for (char &c : s) {
			if (c == '|') c = '/';
			if (c == '`') c = '\'';
			if (c == '\t') c = ' ';
		}
		if (s.size() > 96) {
			s.resize(93);
			s += "...";
		}
		return s;
	}

	// When Yosys attributes a `$pmux` to a case-arm label (e.g. `CMD_FSQRT: begin`), scan backward
	// to find the enclosing `case`/`unique case`/`priority case` statement line number (0 if none).
	int find_enclosing_case_line(const std::string &file, int line_num)
	{
		const std::string cur = get_line(file, line_num);
		if (cur.empty()) return 0;
		if (cur.find(':') == std::string::npos || cur.starts_with("case") ||
		    cur.starts_with("unique case") || cur.starts_with("priority case") ||
		    cur.starts_with("if") || cur.starts_with("else") || cur.starts_with("always") ||
		    cur.starts_with("assign")) {
			return 0;
		}
		auto it = cache_.find(file);
		if (it == cache_.end()) return 0;
		const auto &lines = it->second;
		const int min_line = std::max(1, line_num - 200);
		int nested_endcases = 0;
		for (int ln = line_num - 1; ln >= min_line; --ln) {
			const std::string t = trim_sv(lines[static_cast<size_t>(ln - 1)]);
			if (t.empty() || t.starts_with("//")) continue;
			if (t.starts_with("endcase")) {
				++nested_endcases;
				continue;
			}
			if (t.starts_with("always_comb") || t.starts_with("always_ff") ||
			    t.starts_with("always @") || t.starts_with("always@") ||
			    t.starts_with("module ") || t.starts_with("function ")) {
				break;
			}
			if (ctre::search<R"(^(?:(?:unique|priority)\s+)?case[xz]?\s*\()">(t)) {
				if (nested_endcases > 0) {
					--nested_endcases;
					continue;
				}
				return ln;
			}
		}
		return 0;
	}

private:
	fs::path canon_root_;
	std::unordered_map<std::string, std::vector<std::string>> cache_;
};

// Extract the first integer net ID from a cell's connection pin (or -1 if constant/missing).
int get_pin_net_id(const nlohmann::json &conns, std::initializer_list<const char *> pin_names)
{
	if (!conns.is_object()) {
		return -1;
	}
	for (const char *pin : pin_names) {
		if (conns.contains(pin) && conns[pin].is_array() && !conns[pin].empty()) {
			const auto &bit = conns[pin][0];
			if (bit.is_number_integer()) {
				return bit.get<int>();
			}
			if (bit.is_string()) {
				// Constant "0" or "1" -> encode as negative sentinel (-2 or -3)
				std::string s = bit.get<std::string>();
				if (s == "0") return -2;
				if (s == "1") return -3;
			}
		}
	}
	return -1;
}

std::string format_delta_cell(const std::optional<int64_t> &d, bool is_new)
{
	if (is_new) {
		return "new";
	}
	if (!d.has_value()) {
		return "—";
	}
	if (*d == 0) {
		return "0";
	}
	return std::format("{:+}", *d);
}

std::string format_pct(size_t used, size_t cap)
{
	if (cap == 0) {
		return "—";
	}
	return std::format("{:.1f}%", 100.0 * static_cast<double>(used) / static_cast<double>(cap));
}

} // namespace

fpga_device_capacity verilog_area_analyzer::lookup_device_capacity(std::string_view target,
                                                                   std::string_view device)
{
	const std::string t = to_lower_copy(target);
	std::string d = to_lower_copy(device);
	while (!d.empty() && d.front() == '-') {
		d.erase(d.begin());
	}

	if (t == "ecp5") {
		if (d.find("85") != std::string::npos) return {"ECP5-85F", 83640, 83640, 208, 156};
		if (d.find("45") != std::string::npos) return {"ECP5-45F", 43848, 43848, 108, 72};
		if (d.find("25") != std::string::npos) return {"ECP5-25F", 24288, 24288, 56, 28};
		if (d.find("12") != std::string::npos) return {"ECP5-12F", 12000, 12000, 32, 28};
	} else if (t == "ice40") {
		if (d.find("hx8k") != std::string::npos || d.find("lp8k") != std::string::npos) {
			return {"iCE40-8K", 7680, 7680, 32, 0};
		}
		if (d.find("up5k") != std::string::npos) return {"iCE40-UP5K", 5280, 5280, 30, 8};
		if (d.find("hx4k") != std::string::npos || d.find("lp4k") != std::string::npos) {
			return {"iCE40-4K", 3520, 3520, 20, 0};
		}
		if (d.find("hx1k") != std::string::npos || d.find("lp1k") != std::string::npos) {
			return {"iCE40-1K", 1280, 1280, 16, 0};
		}
		if (d.find("384") != std::string::npos) return {"iCE40-LP384", 384, 384, 0, 0};
	} else if (t == "xc7" || t == "artix7" || t == "artix-7" || t == "xilinx") {
		if (d.find("200t") != std::string::npos) return {"XC7A200T", 134600, 269200, 365, 740};
		if (d.find("100t") != std::string::npos) return {"XC7A100T", 63400, 126800, 135, 240};
		if (d.find("75t") != std::string::npos) return {"XC7A75T", 47200, 94400, 105, 180};
		if (d.find("50t") != std::string::npos) return {"XC7A50T", 32600, 65200, 75, 120};
		if (d.find("35t") != std::string::npos) return {"XC7A35T", 20800, 41600, 50, 90};
	} else if (t == "gowin") {
		if (d.find("2a-18") != std::string::npos || d.find("2a18") != std::string::npos) {
			return {"GW2A-18", 20736, 15552, 46, 48};
		}
		if (d.find("1n-9") != std::string::npos || d.find("1nr-9") != std::string::npos) {
			return {"GW1N-9", 8640, 6480, 26, 20};
		}
		if (d.find("1n-1") != std::string::npos) return {"GW1N-1", 1152, 864, 4, 0};
	}
	return {};
}

bool verilog_area_analyzer::analyze_mapped_netlist(const nlohmann::json &netlist_json,
                                                   std::string_view module_name,
                                                   std::string_view project_root,
                                                   area_analysis_report &out_report,
                                                   std::string &out_error,
                                                   std::string_view liberty_path,
                                                   size_t max_depth)
{
	if (!netlist_json.is_object() || !netlist_json.contains("modules") || !netlist_json["modules"].is_object()) {
		out_error = "Invalid Yosys JSON netlist: missing 'modules' object";
		return false;
	}
	const auto &modules = netlist_json["modules"];
	if (modules.empty()) {
		out_error = "Yosys JSON netlist contains no modules";
		return false;
	}

	std::string target_mod(module_name);
	if (target_mod.empty() || !modules.contains(target_mod)) {
		// Find module marked with attributes.top == 1, or first module
		for (const auto &[mname, mobj] : modules.items()) {
			if (mobj.is_object() && mobj.contains("attributes") && mobj["attributes"].is_object() &&
			    mobj["attributes"].contains("top")) {
				const auto &tv = mobj["attributes"]["top"];
				if ((tv.is_number_integer() && tv.get<int>() != 0) ||
				    (tv.is_string() && tv.get<std::string>().find('1') != std::string::npos)) {
					target_mod = mname;
					break;
				}
			}
		}
		if (target_mod.empty() || !modules.contains(target_mod)) {
			target_mod = modules.begin().key();
		}
	}

	out_report.module_name = target_mod;
	const auto &mod = modules[target_mod];

	// Build net_id -> top-level instance prefix AND net_id -> src attribute maps from `netnames`.
	// Yosys abc9 often drops `src` on mapped LUT4 cells while preserving it on the driven wire.
	std::unordered_map<int, std::string> net_to_inst;
	std::unordered_map<int, std::string> net_to_src;
	if (mod.contains("netnames") && mod["netnames"].is_object()) {
		const auto &netnames = mod["netnames"];
		for (auto it = netnames.begin(); it != netnames.end(); ++it) {
			const auto &nname = it.key();
			const auto &nobj = it.value();
			if (!nobj.is_object() || !nobj.contains("bits") || !nobj["bits"].is_array()) {
				continue;
			}
			std::string pref = extract_instance_prefix(nname, max_depth);
			std::string nsrc;
			if (nobj.contains("attributes") && nobj["attributes"].is_object() &&
			    nobj["attributes"].contains("src") && nobj["attributes"]["src"].is_string()) {
				nsrc = nobj["attributes"]["src"].get<std::string>();
			}
			if (pref.empty() && nsrc.empty()) {
				continue;
			}
			for (const auto &b : nobj["bits"]) {
				if (b.is_number_integer()) {
					int nid = b.get<int>();
					if (!pref.empty()) net_to_inst.try_emplace(nid, pref);
					if (!nsrc.empty()) net_to_src.try_emplace(nid, nsrc);
				}
			}
		}
	}

	std::map<std::string, instance_area_stats> inst_map;
	std::map<std::string, std::set<std::tuple<int, int, int>>> inst_ctrl_sets;
	std::set<std::tuple<int, int, int>> total_ctrl_sets;
	std::map<std::pair<std::string, int>, rtl_line_area_hotspot> line_map;

	out_report.totals = instance_area_stats{};
	out_report.totals.instance_name = "TOTAL";

	const fpga_project_settings::liberty_area_table *lib_table = nullptr;
	if (!liberty_path.empty()) {
		lib_table = &fpga_project_settings::load_liberty_area_table(liberty_path);
		out_report.is_asic = true;
		out_report.liberty_corner = lib_table->corner_label;
		out_report.nand2_area_um2 = lib_table->nand2_area_um2;
		out_report.min_ff_area_um2 = lib_table->min_ff_area_um2;
		const std::string lt = to_lower_copy(out_report.target);
		if (lt == "gf180mcu" || lt == "gf180") {
			out_report.die_budget_mm2 = 19.7;
			out_report.die_budget_label = "wafer.space GF180 (19.7 mm²)";
			out_report.sram_512x8_area_um2 = 209400.3; // Exact gf180mcu_fd_ip_sram__sram512x8m8wm1 area
		} else if (lt == "sky130") {
			out_report.die_budget_mm2 = 10.0;
			out_report.die_budget_label = "Caravel SKY130 (10.0 mm²)";
			out_report.sram_512x8_area_um2 = 95000.0; // Scaled from sky130_sram_1kbyte (~0.19 mm² / 1 KB)
		} else if (lt == "ihp_sg13g2" || lt == "ihp-sg13g2" || lt == "sg13g2") {
			out_report.die_budget_mm2 = 4.0;
			out_report.die_budget_label = "IHP SG13G2 MPW (4.0 mm²)";
			out_report.sram_512x8_area_um2 = 22500.0; // Scaled from RM_IHPSG13_1P_1024x64 (~0.18 mm² / 8 KB)
		}
	}

	if (mod.contains("cells") && mod["cells"].is_object()) {
		for (const auto &[cname, cobj] : mod["cells"].items()) {
			if (!cobj.is_object() || !cobj.contains("type") || !cobj["type"].is_string()) {
				continue;
			}
			const std::string ctype = cobj["type"].get<std::string>();
			const fpga_project_settings::liberty_cell_info *lib_cell = nullptr;
			if (lib_table != nullptr) {
				if (auto lit = lib_table->cells.find(ctype); lit != lib_table->cells.end()) {
					lib_cell = &lit->second;
				}
			}
			const bool is_asic_sram = (out_report.is_asic && ctype.starts_with("TURBOSTAR_ASIC_SRAM_512X8_"));
			const cell_category cat = is_asic_sram
			                              ? cell_category::bram
			                              : ((lib_cell != nullptr)
			                                     ? (lib_cell->is_ff ? cell_category::ff : cell_category::other)
			                                     : classify_cell_type(ctype));
			if (cat == cell_category::ignore) {
				continue;
			}

			// Determine instance prefix:
			// 1) cell name prefix (exact in OOC mode and for FFs/BRAMs/DSPs/carries in flat mode)
			// 2) output net wire prefix (for anonymous $abc$ LUTs / standard cells in flat mode)
			// 3) "(top glue)"
			std::string inst = extract_instance_prefix(cname, max_depth);
			if (inst.empty() && cobj.contains("connections") && cobj["connections"].is_object()) {
				const int out_net =
				    get_pin_net_id(cobj["connections"], {"Z", "ZN", "O", "Y", "X", "Q", "QN", "S0", "S1", "COUT"});
				if (out_net >= 0) {
					if (auto it = net_to_inst.find(out_net); it != net_to_inst.end()) {
						inst = it->second;
					}
				}
			}
			if (inst.empty()) {
				inst = "(top glue)";
			}

			auto &st = inst_map[inst];
			if (st.instance_name.empty()) {
				st.instance_name = inst;
			}

			auto bump = [&](instance_area_stats &s) {
				if (is_asic_sram) {
					++s.brams;
					s.sram_area_um2 += out_report.sram_512x8_area_um2;
					return;
				}
				if (lib_cell != nullptr) {
					++s.stdcells;
					s.area_um2 += lib_cell->area_um2;
					if (lib_cell->is_ff) {
						++s.ffs;
						s.seq_area_um2 += lib_cell->area_um2;
						if (lib_cell->is_resettable_ff) {
							++s.resettable_ffs;
						}
					} else {
						++s.luts; // Keep comb cell count in luts for Comb/FF & hotspot compatibility
						s.comb_area_um2 += lib_cell->area_um2;
					}
					return;
				}
				switch (cat) {
				case cell_category::lut: ++s.luts; break;
				case cell_category::ff: ++s.ffs; break;
				case cell_category::carry: ++s.carries; break;
				case cell_category::mux: ++s.muxes; break;
				case cell_category::bram: ++s.brams; break;
				case cell_category::lutram: ++s.lutrams; break;
				case cell_category::dsp: ++s.dsps; break;
				case cell_category::other: ++s.other_cells; break;
				case cell_category::ignore: break;
				}
			};
			bump(st);
			bump(out_report.totals);

			// Track unique (clk, rst, ce) control sets for FFs
			if (cat == cell_category::ff && cobj.contains("connections")) {
				const auto &conns = cobj["connections"];
				int clk = get_pin_net_id(conns, {"CLK", "C", "CK"});
				int rst = get_pin_net_id(conns, {"LSR", "R", "S", "SR", "CLR", "PRE", "ARST", "SRST"});
				int ce = get_pin_net_id(conns, {"CE", "E", "EN"});
				auto cs = std::make_tuple(clk, rst, ce);
				inst_ctrl_sets[inst].insert(cs);
				total_ctrl_sets.insert(cs);
			}

			// Per-line RTL attribution: prefer cell `src`, fall back to driven output net's `src`
			// (Yosys abc9 frequently drops `src` on LUT4 cells while keeping it on the driven wire).
			std::string src_str;
			if (cobj.contains("attributes") && cobj["attributes"].is_object() &&
			    cobj["attributes"].contains("src") && cobj["attributes"]["src"].is_string()) {
				src_str = cobj["attributes"]["src"].get<std::string>();
			}
			if (src_str.empty() && cobj.contains("connections") && cobj["connections"].is_object()) {
				const int out_net = get_pin_net_id(cobj["connections"], {"Z", "O", "Y", "Q", "S0", "S1", "COUT"});
				if (out_net >= 0) {
					if (auto sit = net_to_src.find(out_net); sit != net_to_src.end()) {
						src_str = sit->second;
					}
				}
			}
			if (!src_str.empty()) {
				auto locs = parse_src_locations(src_str, project_root);
				if (!locs.empty()) {
					const double weight = 1.0 / static_cast<double>(locs.size());
					for (const auto &loc : locs) {
						auto &hs = line_map[loc];
						if (hs.file.empty()) {
							hs.file = loc.first;
							hs.line = loc.second;
						}
						if (cat == cell_category::lut) {
							hs.weighted_luts += weight;
						} else if (cat == cell_category::ff) {
							++hs.ffs;
						} else if (cat == cell_category::carry) {
							++hs.carries;
						} else if (cat == cell_category::mux) {
							++hs.muxes;
						}
					}
				}
			}
		}
	}

	out_report.totals.control_sets = total_ctrl_sets.size();

	out_report.instances.clear();
	out_report.instances.reserve(inst_map.size());
	for (auto &[name, st] : inst_map) {
		if (auto cit = inst_ctrl_sets.find(name); cit != inst_ctrl_sets.end()) {
			st.control_sets = cit->second.size();
		}
		out_report.instances.push_back(std::move(st));
	}
	std::sort(out_report.instances.begin(), out_report.instances.end(),
	          [is_asic = out_report.is_asic](const instance_area_stats &a, const instance_area_stats &b) {
		          if (is_asic && std::abs(a.area_um2 - b.area_um2) > 1e-3) {
			          return a.area_um2 > b.area_um2;
		          }
		          if (a.luts != b.luts) return a.luts > b.luts;
		          if (a.ffs != b.ffs) return a.ffs > b.ffs;
		          return a.instance_name < b.instance_name;
	          });

	out_report.hotspots.clear();
	out_report.hotspots.reserve(line_map.size());
	for (auto &[k, hs] : line_map) {
		if (hs.weighted_luts >= 0.5 || hs.ffs > 0 || hs.carries > 0) {
			out_report.hotspots.push_back(std::move(hs));
		}
	}
	std::sort(out_report.hotspots.begin(), out_report.hotspots.end(),
	          [](const rtl_line_area_hotspot &a, const rtl_line_area_hotspot &b) {
		          if (std::abs(a.weighted_luts - b.weighted_luts) > 0.01) {
			          return a.weighted_luts > b.weighted_luts;
		          }
		          if (a.ffs != b.ffs) return a.ffs > b.ffs;
		          if (a.file != b.file) return a.file < b.file;
		          return a.line < b.line;
	          });

	// Populate inline RTL snippets for the top 60 hotspots
	snippet_loader loader(project_root);
	const size_t snip_limit = std::min<size_t>(out_report.hotspots.size(), 60);
	for (size_t i = 0; i < snip_limit; ++i) {
		out_report.hotspots[i].snippet = loader.get_line(out_report.hotspots[i].file, out_report.hotspots[i].line);
	}

	return true;
}

bool verilog_area_analyzer::analyze_mapped_netlist_file(std::string_view json_path,
                                                        std::string_view module_name,
                                                        std::string_view project_root,
                                                        area_analysis_report &out_report,
                                                        std::string &out_error,
                                                        std::string_view liberty_path,
                                                        size_t max_depth)
{
	std::ifstream in{std::string(json_path)};
	if (!in.is_open()) {
		out_error = std::format("Failed to open mapped netlist JSON '{}'", json_path);
		return false;
	}
	nlohmann::json j;
	try {
		in >> j;
	} catch (const std::exception &e) {
		out_error = std::format("Failed to parse mapped netlist JSON '{}': {}", json_path, e.what());
		return false;
	}
	return analyze_mapped_netlist(j, module_name, project_root, out_report, out_error, liberty_path, max_depth);
}

void verilog_area_analyzer::analyze_pre_abc_smells(const nlohmann::json &pre_abc_json,
                                                   std::string_view module_name,
                                                   std::string_view project_root,
                                                   area_analysis_report &io_report)
{
	if (!pre_abc_json.is_object() || !pre_abc_json.contains("modules") || !pre_abc_json["modules"].is_object()) {
		return;
	}
	io_report.ran_smell_pass = true;
	io_report.pmux_smells.clear();
	io_report.ram_smells.clear();

	const auto &modules = pre_abc_json["modules"];
	snippet_loader loader(project_root);

	// Aggregate $pmux cells sharing the same (instance, file, line) so bit-slices of a single
	// case/mux statement appear as one summed entry rather than 10 duplicate rows.
	std::map<std::tuple<std::string, std::string, int>, pmux_area_smell> pmux_agg;
	// Also estimate pre-ABC combinational LUT4 weights per (instance, file, line) as a fallback when
	// Yosys abc9 strips `src` attributes from mapped LUT4 cells; later normalized per instance to
	// actual post-flatten mapped LUT4 totals so estimates never inflate past real hardware area.
	std::map<std::string, std::map<std::pair<std::string, int>, double>> inst_pre_abc_lut_est;
	std::map<std::pair<std::string, int>, size_t> pre_abc_ff_est;
	// Track pre-ABC resettable FF bit counts per top-level instance so ASIC `RstFF%` captures
	// synchronous resets ($sdff/$sdffe) even when the PDK lowers them to plain `dffq` + external logic.
	std::map<std::string, size_t> pre_abc_rst_ffs;

	// Track which instances (and whether the design overall) mapped hard DSP blocks so `$mul`
	// cells that map to MULT18X18D/DSP48E1/SB_MAC16 do not get falsely billed as LUT4s.
	std::unordered_map<std::string, size_t> mapped_inst_dsps;
	for (const auto &inst : io_report.instances) {
		mapped_inst_dsps[inst.instance_name] = inst.dsps;
	}

	auto estimate_pre_abc_cell_luts = [&](std::string_view ctype, const nlohmann::json &params,
	                                      const std::string &inst) -> double {
		if (ctype == "$pmux") {
			size_t w = parse_yosys_param_uint(params, "WIDTH", 0);
			size_t s = parse_yosys_param_uint(params, "S_WIDTH", 0);
			return static_cast<double>(w * ((s + 2) / 3));
		}
		if (ctype == "$mux") {
			return static_cast<double>(parse_yosys_param_uint(params, "WIDTH", 1));
		}
		if (ctype == "$add" || ctype == "$sub") {
			return static_cast<double>(parse_yosys_param_uint(params, "Y_WIDTH", 1));
		}
		if (ctype == "$eq" || ctype == "$ne" || ctype == "$eqx" || ctype == "$nex") {
			size_t w = std::max(parse_yosys_param_uint(params, "A_WIDTH", 1),
			                    parse_yosys_param_uint(params, "B_WIDTH", 1));
			return static_cast<double>((w + 1) / 2);
		}
		if (ctype == "$lt" || ctype == "$le" || ctype == "$gt" || ctype == "$ge") {
			size_t w = std::max(parse_yosys_param_uint(params, "A_WIDTH", 1),
			                    parse_yosys_param_uint(params, "B_WIDTH", 1));
			return static_cast<double>(w);
		}
		if (ctype == "$and" || ctype == "$or" || ctype == "$xor" || ctype == "$xnor") {
			return 0.5 * static_cast<double>(parse_yosys_param_uint(params, "Y_WIDTH", 1));
		}
		if (ctype == "$shl" || ctype == "$shr" || ctype == "$sshl" || ctype == "$sshr" || ctype == "$shift" ||
		    ctype == "$shiftx") {
			size_t w = parse_yosys_param_uint(params, "Y_WIDTH", 1);
			size_t sw = parse_yosys_param_uint(params, "B_WIDTH", 1);
			return static_cast<double>(w * std::min<size_t>(sw, 6));
		}
		if (ctype == "$mul") {
			auto dit = mapped_inst_dsps.find(inst);
			const bool has_hard_dsp = (dit != mapped_inst_dsps.end()) ? (dit->second > 0) : (io_report.totals.dsps > 0);
			if (has_hard_dsp) {
				return 0.0;
			}
			size_t aw = parse_yosys_param_uint(params, "A_WIDTH", 1);
			size_t bw = parse_yosys_param_uint(params, "B_WIDTH", 1);
			return 0.5 * static_cast<double>(aw * bw);
		}
		return 0.0;
	};

	for (const auto &[mname, mobj] : modules.items()) {
		if (!mobj.is_object() || !mobj.contains("cells") || !mobj["cells"].is_object()) {
			continue;
		}
		// If a specific module_name was requested and this is a single-module dump, scan all modules
		// (since read_slang --keep-hierarchy creates submodule$top.u_inst specializations).
		(void)module_name;

		std::string mod_inst_label = mname;
		if (size_t dollar = mname.find('$'); dollar != std::string::npos && dollar + 1 < mname.size()) {
			std::string_view rest = std::string_view(mname).substr(dollar + 1);
			if (size_t dot = rest.find('.'); dot != std::string_view::npos && dot + 1 < rest.size()) {
				mod_inst_label = std::string(rest.substr(dot + 1));
			}
		}

		// Build bit_id -> user net name map so flattened FF array detection distinguishes true
		// indexed arrays (e.g. `regs_q[0..7]`) from unrelated scalar registers in one `always_ff`.
		std::unordered_map<int, std::string> bit_to_net_name;
		if (mobj.contains("netnames") && mobj["netnames"].is_object()) {
			const auto &nets = mobj["netnames"];
			for (auto nit = nets.begin(); nit != nets.end(); ++nit) {
				const auto &nname = nit.key();
				const auto &nobj = nit.value();
				if (!nobj.is_object() || !nobj.contains("bits") || !nobj["bits"].is_array()) continue;
				if (nobj.value("hide_name", 0) != 0) continue;
				if (nname.empty() || nname.front() == '$' || nname.find("$auto$") != std::string::npos) continue;
				std::string clean_n = nname;
				if (clean_n.starts_with("\\")) clean_n.erase(clean_n.begin());
				for (const auto &b : nobj["bits"]) {
					if (b.is_number_integer()) {
						bit_to_net_name.try_emplace(b.get<int>(), clean_n);
					}
				}
			}
		}

		// Extract base array name when a signal is explicitly indexed (`regs_q[0]`, `mem(3)`),
		// returning empty string for ordinary scalar registers (`op_a_q`, `sum_q`).
		auto extract_indexed_array_base = [](std::string_view net_name) -> std::string {
			if (net_name.size() < 4) return {};
			const char close_ch = net_name.back();
			if (close_ch != ']' && close_ch != ')') return {};
			const char open_ch = (close_ch == ']') ? '[' : '(';
			const size_t open_pos = net_name.rfind(open_ch);
			if (open_pos == std::string_view::npos || open_pos == 0 || open_pos + 1 >= net_name.size() - 1) {
				return {};
			}
			for (size_t i = open_pos + 1; i + 1 < net_name.size(); ++i) {
				if (!std::isdigit(static_cast<unsigned char>(net_name[i]))) {
					return {};
				}
			}
			return std::string(net_name.substr(0, open_pos));
		};

		// Group wide FF banks by indexed array name + uniform width to detect uninferred RAMs
		struct ff_array_accum {
			std::string instance;
			std::string name;
			size_t count{0};
			size_t width_per_elem{0};
			size_t total_bits{0};
			bool has_sync_rst{false};
			bool has_async_rst{false};
			std::string file;
			int line{0};
		};
		std::map<std::string, ff_array_accum> ff_arrays;

		for (const auto &[cname, cobj] : mobj["cells"].items()) {
			if (!cobj.is_object() || !cobj.contains("type") || !cobj["type"].is_string()) {
				continue;
			}
			const std::string ctype = cobj["type"].get<std::string>();
			const nlohmann::json params =
			    (cobj.contains("parameters") && cobj["parameters"].is_object()) ? cobj["parameters"] : nlohmann::json::object();

			std::string inst = extract_instance_prefix(cname);
			if (inst.empty()) {
				inst = mod_inst_label;
			}

			std::string src_file;
			int src_line = 0;
			if (cobj.contains("attributes") && cobj["attributes"].is_object() &&
			    cobj["attributes"].contains("src") && cobj["attributes"]["src"].is_string()) {
				auto locs = parse_src_locations(cobj["attributes"]["src"].get<std::string>(), project_root);
				if (!locs.empty()) {
					src_file = locs.front().first;
					src_line = locs.front().second;
				}
			}

			// Accumulate pre-ABC combinational LUT4 estimate per (instance, file, line)
			if (!src_file.empty() && src_line > 0) {
				double est = estimate_pre_abc_cell_luts(ctype, params, inst);
				if (est > 0.0) {
					inst_pre_abc_lut_est[inst][{src_file, src_line}] += est;
				}
			}

			// 1. Giant $pmux / crossbar mux trees (width * choices >= 128), aggregated per (instance, file, line)
			if (ctype == "$pmux") {
				const size_t width = parse_yosys_param_uint(params, "WIDTH", 0);
				const size_t choices = parse_yosys_param_uint(params, "S_WIDTH", 0);
				if (width > 0 && choices >= 4 && width * choices >= 64) {
					const size_t est_luts = width * ((choices + 2) / 3);
					auto key = std::make_tuple(inst, src_file, src_line);
					auto it = pmux_agg.find(key);
					if (it == pmux_agg.end()) {
						pmux_agg.emplace(std::move(key), pmux_area_smell{
						                                     .instance = inst,
						                                     .cell_name = cname,
						                                     .count = 1,
						                                     .width = width,
						                                     .choices = choices,
						                                     .est_luts = est_luts,
						                                     .file = src_file,
						                                     .line = src_line,
						                                     .enclosing_case_line = loader.find_enclosing_case_line(src_file, src_line),
						                                     .snippet = loader.get_line(src_file, src_line),
						                                 });
					} else {
						++it->second.count;
						it->second.width += width;
						it->second.choices = std::max(it->second.choices, choices);
						it->second.est_luts += est_luts;
					}
				}
			}

			// 2. Uninferred $mem / $mem_v2 arrays >= 256 bits with BRAM-blocking attributes
			if (ctype == "$mem_v2" || ctype == "$mem") {
				const size_t width = parse_yosys_param_uint(params, "WIDTH", 0);
				const size_t depth = parse_yosys_param_uint(params, "SIZE", 0);
				const size_t total_bits = width * depth;
				if (total_bits >= 256) {
					const size_t rd_ports = parse_yosys_param_uint(params, "RD_PORTS", 0);
					const size_t wr_ports = parse_yosys_param_uint(params, "WR_PORTS", 0);
					const size_t rd_clk_en = parse_yosys_param_uint(params, "RD_CLK_ENABLE", 0);
					std::vector<std::string> reasons;
					if (rd_ports > 0 && rd_clk_en == 0) {
						reasons.emplace_back("async read (add registered read for BRAM)");
					}
					if (rd_ports > 2) {
						reasons.push_back(std::format("{} read ports (>2 blocks dual-port BRAM)", rd_ports));
					}
					if (wr_ports > 1) {
						reasons.push_back(std::format("{} write ports (>1 blocks single-write BRAM)", wr_ports));
					}
					if (!reasons.empty()) {
						std::string reason_str;
						for (size_t i = 0; i < reasons.size(); ++i) {
							if (i > 0) reason_str += "; ";
							reason_str += reasons[i];
						}
						std::string mem_name = cname;
						if (params.contains("MEMID") && params["MEMID"].is_string()) {
							mem_name = params["MEMID"].get<std::string>();
							if (!mem_name.empty() && mem_name.front() == '\\') {
								mem_name.erase(mem_name.begin());
							}
						}
						io_report.ram_smells.push_back(missed_ram_smell{
						    .instance = inst,
						    .name = mem_name,
						    .depth = depth,
						    .width = width,
						    .total_bits = total_bits,
						    .reason = reason_str,
						    .file = src_file,
						    .line = src_line,
						    .snippet = loader.get_line(src_file, src_line),
						});
					}
				}
			}

			// 3. Large FF banks ($sdff / $sdffe / $sdffce / $adff / $adffe / $dffsr / $dffsre / $dff / $dffe) >= 256 bits
			const bool is_resettable_rtl_ff =
			    (ctype == "$sdff" || ctype == "$sdffe" || ctype == "$sdffce" ||
			     ctype == "$adff" || ctype == "$adffe" || ctype == "$dffsr" || ctype == "$dffsre");
			if (is_resettable_rtl_ff || ctype == "$dff" || ctype == "$dffe") {
				const size_t width = parse_yosys_param_uint(params, "WIDTH", 0);
				if (width > 0 && is_resettable_rtl_ff) {
					std::string top_inst = (inst == module_name || inst.empty())
					                           ? std::string("(top glue)")
					                           : inst.substr(0, inst.find('.'));
					pre_abc_rst_ffs[top_inst] += width;
				}
				if (width > 0 && !src_file.empty() && src_line > 0) {
					pre_abc_ff_est[{src_file, src_line}] += width;
				}
				if (width >= 256) {
					std::string reason;
					if (ctype == "$sdff" || ctype == "$sdffe") {
						reason = "sync reset on storage array (blocks BRAM inference)";
					} else if (ctype == "$adff" || ctype == "$adffe") {
						reason = "async reset on storage array (blocks BRAM inference)";
					} else {
						reason = "flattened FF array (multi-port / whole-array access blocks BRAM)";
					}
					io_report.ram_smells.push_back(missed_ram_smell{
					    .instance = inst,
					    .name = cname,
					    .depth = 1,
					    .width = width,
					    .total_bits = width,
					    .reason = reason,
					    .file = src_file,
					    .line = src_line,
					    .snippet = loader.get_line(src_file, src_line),
					});
				} else if (width >= 8 && !src_file.empty() && src_line > 0) {
					// Look up the FF's Q output net name to distinguish real indexed FF arrays
					// (`regs_q[0..7]`) from unrelated scalar registers sharing one `always_ff` block.
					std::string q_net;
					if (cobj.contains("connections") && cobj["connections"].is_object() &&
					    cobj["connections"].contains("Q") && cobj["connections"]["Q"].is_array() &&
					    !cobj["connections"]["Q"].empty() && cobj["connections"]["Q"][0].is_number_integer()) {
						if (auto qit = bit_to_net_name.find(cobj["connections"]["Q"][0].get<int>());
						    qit != bit_to_net_name.end()) {
							q_net = qit->second;
						}
					}
					std::string arr_base = extract_indexed_array_base(q_net);
					if (!q_net.empty() && arr_base.empty()) {
						// Named scalar register (e.g. `op_a_q`, `sum_q`) — not an unpacked array.
						continue;
					}
					if (arr_base.empty()) {
						// Anonymous fallback: avoid lumping heterogeneous scalar regs on an `always_ff` header line.
						const std::string snip = loader.get_line(src_file, src_line);
						if (snip.starts_with("always_ff") || snip.starts_with("always @") || snip.starts_with("always@")) {
							continue;
						}
					}
					// Group by (instance, array_base or file:line, uniform element width)
					std::string key = !arr_base.empty()
					                      ? std::format("{}|arr:{}|w:{}", inst, arr_base, width)
					                      : std::format("{}|{}:{}|w:{}", inst, src_file, src_line, width);
					auto &acc = ff_arrays[key];
					if (acc.instance.empty()) {
						acc.instance = inst;
						acc.name = !arr_base.empty()
						               ? arr_base
						               : std::format("FF bank @ {}:{}", fs::path(src_file).filename().string(), src_line);
						acc.width_per_elem = width;
						acc.file = src_file;
						acc.line = src_line;
					}
					++acc.count;
					acc.total_bits += width;
					if (ctype == "$sdff" || ctype == "$sdffe") acc.has_sync_rst = true;
					if (ctype == "$adff" || ctype == "$adffe") acc.has_async_rst = true;
				}
			}
		}

		for (const auto &[key, acc] : ff_arrays) {
			if (acc.count >= 4 && acc.total_bits >= 256) {
				std::string reason = acc.has_sync_rst    ? "sync reset on FF array (blocks BRAM inference)"
				                     : acc.has_async_rst ? "async reset on FF array (blocks BRAM inference)"
				                                         : "flattened FF array (check read/write ports for BRAM/LUTRAM)";
				io_report.ram_smells.push_back(missed_ram_smell{
				    .instance = acc.instance,
				    .name = acc.name,
				    .depth = acc.count,
				    .width = acc.width_per_elem,
				    .total_bits = acc.total_bits,
				    .reason = reason,
				    .file = acc.file,
				    .line = acc.line,
				    .snippet = loader.get_line(acc.file, acc.line),
				});
			}
		}
	}

	for (auto &[k, pm] : pmux_agg) {
		if (pm.width * pm.choices >= 128) {
			io_report.pmux_smells.push_back(std::move(pm));
		}
	}

	std::sort(io_report.pmux_smells.begin(), io_report.pmux_smells.end(),
	          [](const pmux_area_smell &a, const pmux_area_smell &b) {
		          if (a.est_luts != b.est_luts) return a.est_luts > b.est_luts;
		          const size_t wa = a.width * a.choices;
		          const size_t wb = b.width * b.choices;
		          if (wa != wb) return wa > wb;
		          return a.instance < b.instance;
	          });

	std::sort(io_report.ram_smells.begin(), io_report.ram_smells.end(),
	          [](const missed_ram_smell &a, const missed_ram_smell &b) {
		          if (a.total_bits != b.total_bits) return a.total_bits > b.total_bits;
		          return a.instance < b.instance;
	          });

	// If Yosys abc9 stripped `src` from almost all mapped LUT4 cells (< 5% of total LUTs attributed),
	// normalize each instance's pre-ABC RTLIL estimated LUT weights to its actual post-flatten mapped
	// LUT4 total (falling back to global totals.luts if unmatched) and merge into Section 2 hotspots.
	double mapped_lut_sum = 0.0;
	for (const auto &hs : io_report.hotspots) {
		mapped_lut_sum += hs.weighted_luts;
	}
	if (!inst_pre_abc_lut_est.empty() &&
	    (io_report.totals.luts == 0 || mapped_lut_sum < 0.05 * static_cast<double>(io_report.totals.luts))) {
		io_report.hotspots_from_pre_abc = true;

		std::unordered_map<std::string, size_t> mapped_inst_luts;
		for (const auto &inst : io_report.instances) {
			mapped_inst_luts[inst.instance_name] = inst.luts;
		}
		double global_est_sum = 0.0;
		for (const auto &[iname, lmap] : inst_pre_abc_lut_est) {
			for (const auto &[loc, est] : lmap) {
				global_est_sum += est;
			}
		}

		std::map<std::pair<std::string, int>, double> calibrated_lut_est;
		for (const auto &[iname, lmap] : inst_pre_abc_lut_est) {
			double inst_est_sum = 0.0;
			for (const auto &[loc, est] : lmap) {
				inst_est_sum += est;
			}
			if (inst_est_sum <= 0.0) {
				continue;
			}
			double scale = 1.0;
			if (auto mit = mapped_inst_luts.find(iname); mit != mapped_inst_luts.end()) {
				scale = static_cast<double>(mit->second) / inst_est_sum;
			} else if (io_report.totals.luts > 0 && global_est_sum > 0.0) {
				scale = static_cast<double>(io_report.totals.luts) / global_est_sum;
			}
			for (const auto &[loc, est] : lmap) {
				calibrated_lut_est[loc] += est * scale;
			}
		}

		std::map<std::pair<std::string, int>, rtl_line_area_hotspot> merged;
		for (auto &hs : io_report.hotspots) {
			merged[{hs.file, hs.line}] = std::move(hs);
		}
		for (const auto &[loc, est] : calibrated_lut_est) {
			auto &hs = merged[loc];
			if (hs.file.empty()) {
				hs.file = loc.first;
				hs.line = loc.second;
			}
			hs.weighted_luts = std::max(hs.weighted_luts, est);
		}
		// Merge pre-ABC FF bit counts when mapped FFs lost `src` (common after dfflibmap on ASIC)
		for (const auto &[loc, ff_bits] : pre_abc_ff_est) {
			auto &hs = merged[loc];
			if (hs.file.empty()) {
				hs.file = loc.first;
				hs.line = loc.second;
			}
			if (hs.ffs == 0) {
				hs.ffs = ff_bits;
			}
		}
		io_report.hotspots.clear();
		io_report.hotspots.reserve(merged.size());
		for (auto &[loc, hs] : merged) {
			if (hs.weighted_luts >= 1.0 || hs.ffs > 0 || hs.carries > 0) {
				io_report.hotspots.push_back(std::move(hs));
			}
		}
		std::sort(io_report.hotspots.begin(), io_report.hotspots.end(),
		          [is_asic = io_report.is_asic](const rtl_line_area_hotspot &a, const rtl_line_area_hotspot &b) {
			          if (is_asic) {
				          // On ASIC, 1 DFF is ~4.5x the area of a typical comb gate: rank by combined weight.
				          const double wa = a.weighted_luts + 4.5 * static_cast<double>(a.ffs);
				          const double wb = b.weighted_luts + 4.5 * static_cast<double>(b.ffs);
				          if (std::abs(wa - wb) > 0.01) return wa > wb;
			          } else if (std::abs(a.weighted_luts - b.weighted_luts) > 0.01) {
				          return a.weighted_luts > b.weighted_luts;
			          }
			          if (a.ffs != b.ffs) return a.ffs > b.ffs;
			          if (a.file != b.file) return a.file < b.file;
			          return a.line < b.line;
		          });
		const size_t snip_limit = std::min<size_t>(io_report.hotspots.size(), 60);
		for (size_t i = 0; i < snip_limit; ++i) {
			if (io_report.hotspots[i].snippet.empty()) {
				io_report.hotspots[i].snippet = loader.get_line(io_report.hotspots[i].file, io_report.hotspots[i].line);
			}
		}
	}

	// Merge pre-ABC resettable FF counts (including sync-reset $sdff/$sdffe lowered to plain dffq on ASIC)
	if (io_report.is_asic && !pre_abc_rst_ffs.empty()) {
		size_t total_rst = 0;
		for (auto &inst : io_report.instances) {
			if (auto rit = pre_abc_rst_ffs.find(inst.instance_name); rit != pre_abc_rst_ffs.end()) {
				inst.resettable_ffs = std::min(inst.ffs, std::max(inst.resettable_ffs, rit->second));
			}
			total_rst += inst.resettable_ffs;
		}
		io_report.totals.resettable_ffs = std::min(io_report.totals.ffs, std::max(io_report.totals.resettable_ffs, total_rst));
	}
}

bool verilog_area_analyzer::analyze_pre_abc_smells_file(std::string_view json_path,
                                                        std::string_view module_name,
                                                        std::string_view project_root,
                                                        area_analysis_report &io_report)
{
	std::ifstream in{std::string(json_path)};
	if (!in.is_open()) {
		return false;
	}
	nlohmann::json j;
	try {
		in >> j;
	} catch (const std::exception &) {
		return false;
	}
	analyze_pre_abc_smells(j, module_name, project_root, io_report);
	return true;
}

bool verilog_area_analyzer::apply_snapshot_file(std::string_view snapshot_path,
                                                std::string_view baseline_label,
                                                area_analysis_report &io_report)
{
	if (snapshot_path.empty()) {
		return false;
	}
	fs::path sp(snapshot_path);
	std::error_code ec;
	if (!fs::exists(sp, ec)) {
		return false;
	}
	try {
		std::ifstream in(sp);
		nlohmann::json prev;
		in >> prev;
		if (prev.is_object() && prev.contains("totals") && prev["totals"].is_object()) {
			io_report.has_previous = true;
			io_report.baseline_label = std::string(baseline_label);
			const auto &pt = prev["totals"];
			if (pt.contains("luts") && pt["luts"].is_number_unsigned()) {
				io_report.totals.delta_luts =
				    static_cast<int64_t>(io_report.totals.luts) - static_cast<int64_t>(pt["luts"].get<size_t>());
			}
			if (pt.contains("ffs") && pt["ffs"].is_number_unsigned()) {
				io_report.totals.delta_ffs =
				    static_cast<int64_t>(io_report.totals.ffs) - static_cast<int64_t>(pt["ffs"].get<size_t>());
			}
			if (pt.contains("muxes") && pt["muxes"].is_number_unsigned()) {
				io_report.totals.delta_muxes =
				    static_cast<int64_t>(io_report.totals.muxes) - static_cast<int64_t>(pt["muxes"].get<size_t>());
			}
			if (pt.contains("area_um2") && pt["area_um2"].is_number()) {
				io_report.totals.delta_area_um2 = io_report.totals.area_um2 - pt["area_um2"].get<double>();
			}
			if (prev.contains("instances") && prev["instances"].is_object()) {
				const auto &pinst = prev["instances"];
				for (auto &inst : io_report.instances) {
					if (pinst.contains(inst.instance_name) && pinst[inst.instance_name].is_object()) {
						const auto &pi = pinst[inst.instance_name];
						inst.delta_luts = static_cast<int64_t>(inst.luts) -
						                  static_cast<int64_t>(pi.value("luts", size_t{0}));
						inst.delta_ffs = static_cast<int64_t>(inst.ffs) -
						                 static_cast<int64_t>(pi.value("ffs", size_t{0}));
						if (pi.contains("area_um2") && pi["area_um2"].is_number()) {
							inst.delta_area_um2 = inst.area_um2 - pi["area_um2"].get<double>();
						}
						inst.is_new = false;
					} else {
						inst.delta_luts.reset();
						inst.delta_ffs.reset();
						inst.delta_area_um2.reset();
						inst.is_new = true;
					}
				}
			}
			return true;
		}
	} catch (const std::exception &) {
		// Ignore corrupt snapshot
	}
	return false;
}

void verilog_area_analyzer::save_snapshot_file(std::string_view snapshot_path,
                                               const area_analysis_report &report)
{
	if (snapshot_path.empty()) {
		return;
	}
	fs::path sp(snapshot_path);
	std::error_code ec;

	nlohmann::json cur;
	cur["module"] = report.module_name;
	cur["totals"] = {
	    {"luts", report.totals.luts},
	    {"ffs", report.totals.ffs},
	    {"carries", report.totals.carries},
	    {"muxes", report.totals.muxes},
	    {"brams", report.totals.brams},
	    {"dsps", report.totals.dsps},
	    {"stdcells", report.totals.stdcells},
	    {"area_um2", report.totals.area_um2},
	};
	nlohmann::json inst_obj = nlohmann::json::object();
	for (const auto &inst : report.instances) {
		inst_obj[inst.instance_name] = {
		    {"luts", inst.luts},
		    {"ffs", inst.ffs},
		    {"stdcells", inst.stdcells},
		    {"area_um2", inst.area_um2},
		};
	}
	cur["instances"] = std::move(inst_obj);

	fs::create_directories(sp.parent_path(), ec);
	std::ofstream out(sp, std::ios::trunc);
	if (out.is_open()) {
		out << cur.dump(2) << "\n";
	}
}

void verilog_area_analyzer::apply_and_update_previous_snapshot(std::string_view snapshot_path,
                                                               area_analysis_report &io_report)
{
	if (snapshot_path.empty()) {
		return;
	}
	(void)apply_snapshot_file(snapshot_path, "previous run", io_report);
	save_snapshot_file(snapshot_path, io_report);
}

namespace {

std::string render_report_markdown(const area_analysis_report &report,
                                   size_t max_instances,
                                   size_t max_lines,
                                   size_t max_smells,
                                   std::string_view vfs_report_path,
                                   std::string_view vfs_per_module_path)
{
	std::ostringstream md;
	const auto &t = report.totals;
	const auto &cap = report.capacity;

	if (report.is_asic) {
		md << std::format("## {}: `{}` ({}",
		                  report.smells_only ? "Pre-ABC Area Smells (Fast / Unmapped)" : "ASIC Area Analysis",
		                  report.module_name, report.target);
		if (!report.liberty_corner.empty()) {
			md << std::format(" / `{}`", report.liberty_corner);
		}
		md << ")\n\n";

		auto fmt_delta_um2 = [](const std::optional<double> &d, bool is_new) -> std::string {
			if (is_new) return "NEW";
			if (!d.has_value()) return "—";
			if (std::abs(*d) < 0.05) return "0";
			return std::format("{:+.1f}", *d);
		};

		if (report.smells_only) {
			md << "- **Mode**: Fast pre-ABC RTLIL pass (`smells_only=true`) — standard-cell mapping was intentionally skipped.\n\n";
		} else {
			const double total_mm2 = t.area_um2 / 1e6;
			const double sram_mm2 = t.sram_area_um2 / 1e6;
			const double total_kge = (report.nand2_area_um2 > 0.0) ? (t.area_um2 / report.nand2_area_um2 / 1000.0) : 0.0;

			md << std::format("- **StdCell Area**: **{:.1f} µm²** (`{:.4f} mm²`)", t.area_um2, total_mm2);
			if (t.delta_area_um2.has_value()) {
				md << std::format(" [Δ `{} µm²`]", fmt_delta_um2(t.delta_area_um2, false));
			}
			if (total_kge > 0.0) {
				md << std::format(" | **Gate Equiv**: **{:.2f} kGE**", total_kge);
			}
			const double tot_seq_pct = (t.area_um2 > 0.0) ? (100.0 * t.seq_area_um2 / t.area_um2) : 0.0;
			md << std::format(" | **Comb / Seq**: `{:.1f}` / `{:.1f} µm²` (`{:.1f}%` Seq) | **StdCells**: **{}** | **FFs**: **{}**",
			                  t.comb_area_um2, t.seq_area_um2, tot_seq_pct, t.stdcells, t.ffs);
			if (t.delta_ffs.has_value()) {
				md << std::format(" [Δ `{}`]", format_delta_cell(t.delta_ffs, false));
			}
			md << "\n";

			if (t.brams > 0) {
				const double sram_kb = static_cast<double>(t.brams) * 0.5;
				md << std::format("- **Est. SRAM Macros**: **{} × 512×8** (`{:.1f} KB`) ≈ **{:.3f} mm²** → **Total Est. Silicon**: **{:.3f} mm²** *(StdCell {:.3f} + SRAM {:.3f})*\n",
				                  t.brams, sram_kb, sram_mm2, total_mm2 + sram_mm2, total_mm2, sram_mm2);
			}

			// Shuttle die budget & Tiny Tapeout tile estimate (~16,000 µm² per tile, @ 60% target density = 9,600 µm² stdcell area)
			const double tt_tiles_std = (t.area_um2 / 0.60) / 16000.0;
			const double tt_tiles_tot = (t.area_um2 / 0.60 + t.sram_area_um2) / 16000.0;
			if (t.brams > 0) {
				md << std::format("- **Shuttle Fit**: ~`{:.2f}` TT tiles StdCell / ~`{:.2f}` with SRAM (@60% stdcell density)",
				                  tt_tiles_std, tt_tiles_tot);
			} else {
				md << std::format("- **Shuttle Fit**: ~`{:.2f}` Tiny Tapeout tiles (@60% stdcell density)", tt_tiles_std);
			}
			if (report.die_budget_mm2 > 0.0) {
				const double die_pct_std = 100.0 * (total_mm2 / 0.60) / report.die_budget_mm2;
				const double die_pct_tot = 100.0 * ((total_mm2 / 0.60) + sram_mm2) / report.die_budget_mm2;
				if (t.brams > 0) {
					md << std::format(" | `{:.2f}%` StdCell / `{:.2f}%` with SRAM of {} (@60% stdcell density)",
					                  die_pct_std, die_pct_tot, report.die_budget_label);
				} else {
					md << std::format(" | `{:.2f}%` of {} (@60% stdcell density)", die_pct_std, report.die_budget_label);
				}
			}
			if (report.has_previous && !report.baseline_label.empty()) {
				md << std::format(" | **Δ Baseline**: `{}`", report.baseline_label);
			}
			md << "\n\n";
		}

		const bool show_sram = (t.brams > 0);
		if (!report.instances.empty()) {
			md << "### 1. Per-Instance Area Breakdown (Standard Cells, Post-Flatten)\n\n";
			md << "| Instance | Area (µm²) | Δ µm² | % Total";
			if (report.nand2_area_um2 > 0.0) md << " | kGE";
			md << " | Comb µm² | Seq µm² | % Seq | StdCells | FFs | Δ FFs | RstFF%";
			if (show_sram) md << " | SRAM (512×8)";
			md << " |\n";
			md << "|---|---:|---:|---:";
			if (report.nand2_area_um2 > 0.0) md << "|---:";
			md << "|---:|---:|---:|---:|---:|---:|---:";
			if (show_sram) md << "|---:";
			md << "|\n";

			const size_t shown = std::min(report.instances.size(), max_instances);
			for (size_t i = 0; i < shown; ++i) {
				const auto &inst = report.instances[i];
				const double pct = (t.area_um2 > 0.0) ? (100.0 * inst.area_um2 / t.area_um2) : 0.0;
				const double seq_pct = (inst.area_um2 > 0.0) ? (100.0 * inst.seq_area_um2 / inst.area_um2) : 0.0;
				const std::string rst_pct =
				    (inst.ffs > 0)
				        ? std::format("{:.0f}%", 100.0 * static_cast<double>(inst.resettable_ffs) /
				                                     static_cast<double>(inst.ffs))
				        : std::string("—");
				md << std::format("| `{}` | {:.1f} | {} | {:.1f}%",
				                  inst.instance_name, inst.area_um2,
				                  fmt_delta_um2(inst.delta_area_um2, inst.is_new), pct);
				if (report.nand2_area_um2 > 0.0) {
					md << std::format(" | {:.2f}", inst.area_um2 / report.nand2_area_um2 / 1000.0);
				}
				md << std::format(" | {:.1f} | {:.1f} | {:.1f}% | {} | {} | {} | {}",
				                  inst.comb_area_um2, inst.seq_area_um2, seq_pct,
				                  inst.stdcells, inst.ffs, format_delta_cell(inst.delta_ffs, inst.is_new), rst_pct);
				if (show_sram) {
					md << std::format(" | {}", inst.brams);
				}
				md << " |\n";
			}
			if (report.instances.size() > shown) {
				md << std::format("\n*({} additional smaller instances omitted — see full report in `{}`)*\n",
				                  report.instances.size() - shown, vfs_report_path);
			}
			md << "\n";
		}
	} else {
		md << std::format("## {}: `{}`",
		                  report.smells_only ? "Pre-ABC Area Smells (Fast / Unmapped)" : "FPGA Area Analysis",
		                  report.module_name);
		if (!report.target.empty()) {
			md << std::format(" ({}", report.target);
			if (!cap.label.empty()) {
				md << std::format(" / {}", cap.label);
			} else if (!report.device.empty()) {
				md << std::format(" / {}", report.device);
			}
			md << ")";
		}
		md << "\n\n";

		if (report.smells_only) {
			md << "- **Mode**: Fast pre-ABC RTLIL pass (`smells_only=true`) — mapped LUT/FF/BRAM synthesis was intentionally skipped.\n";
		} else {
			// Headline utilization summary
			md << std::format("- **LUTs**: **{}**", t.luts);
			if (cap.luts > 0) md << std::format(" / {} ({})", cap.luts, format_pct(t.luts, cap.luts));
			if (t.delta_luts.has_value()) md << std::format(" [Δ `{}`]", format_delta_cell(t.delta_luts, false));

			md << std::format(" | **FFs**: **{}**", t.ffs);
			if (cap.ffs > 0) md << std::format(" / {} ({})", cap.ffs, format_pct(t.ffs, cap.ffs));
			if (t.delta_ffs.has_value()) md << std::format(" [Δ `{}`]", format_delta_cell(t.delta_ffs, false));

			md << std::format(" | **LUT/FF**: `{:.1f}` | **Control Sets**: `{}`\n", t.lut_ff_ratio(), t.control_sets);

			md << std::format("- **Carry**: `{}` | **Mux (PFUMX/L6MUX)**: `{}`", t.carries, t.muxes);
			if (t.delta_muxes.has_value() && (t.muxes > 0 || *t.delta_muxes != 0)) {
				md << std::format(" [Δ `{}`]", format_delta_cell(t.delta_muxes, false));
			}
			md << std::format(" | **BRAM**: `{}`", t.brams);
			if (cap.brams > 0) md << std::format(" / {} ({})", cap.brams, format_pct(t.brams, cap.brams));
			if (t.lutrams > 0) md << std::format(" | **LUTRAM**: `{}`", t.lutrams);
			md << std::format(" | **DSP**: `{}`", t.dsps);
			if (cap.dsps > 0) md << std::format(" / {} ({})", cap.dsps, format_pct(t.dsps, cap.dsps));
			if (report.has_previous && !report.baseline_label.empty()) {
				md << std::format(" | **Δ Baseline**: `{}`", report.baseline_label);
			}
		}
		md << "\n\n";

		// 1. Per-Instance Hierarchical Table (Post-Flatten)
		const bool show_lutram = (t.lutrams > 0);
		if (!report.instances.empty()) {
			md << "### 1. Per-Instance Area Breakdown (Post-Flatten Net Cost)\n\n";
			md << "| Instance | LUTs | Δ LUTs | % Total";
			if (cap.luts > 0) md << " | % Dev";
			md << " | FFs | Δ FFs | Carry | Mux | BRAM";
			if (show_lutram) md << " | LUTRAM";
			md << " | DSP | LUT/FF | CtrlSets |\n";
			md << "|---|---:|---:|---:";
			if (cap.luts > 0) md << "|---:";
			md << "|---:|---:|---:|---:|---:";
			if (show_lutram) md << "|---:";
			md << "|---:|---:|---:|\n";

			const size_t shown = std::min(report.instances.size(), max_instances);
			for (size_t i = 0; i < shown; ++i) {
				const auto &inst = report.instances[i];
				md << std::format("| `{}` | {} | {} | {}",
				                  inst.instance_name, inst.luts,
				                  format_delta_cell(inst.delta_luts, inst.is_new),
				                  format_pct(inst.luts, t.luts));
				if (cap.luts > 0) {
					md << std::format(" | {}", format_pct(inst.luts, cap.luts));
				}
				md << std::format(" | {} | {} | {} | {} | {}",
				                  inst.ffs, format_delta_cell(inst.delta_ffs, inst.is_new),
				                  inst.carries, inst.muxes, inst.brams);
				if (show_lutram) {
					md << std::format(" | {}", inst.lutrams);
				}
				md << std::format(" | {} | {:.1f} | {} |\n",
				                  inst.dsps, inst.lut_ff_ratio(), inst.control_sets);
			}
			if (report.instances.size() > shown) {
				md << std::format("\n*({} additional smaller instances omitted — see full report in `{}`)*\n",
				                  report.instances.size() - shown, vfs_report_path);
			}
			md << "\n";
		}
	}

	// 2. Per-Line RTL Hotspots
	if (!report.hotspots.empty()) {
		if (report.is_asic) {
			if (report.hotspots_from_pre_abc) {
				md << "### 2. Heaviest RTL Lines (Pre-ABC Estimated Comb Weight + Mapped FFs)\n\n";
				md << "| Location | ~Comb (est.) | FFs | RTL Snippet |\n";
			} else {
				md << "### 2. Heaviest RTL Lines (Mapped Standard-Cell Attribution)\n\n";
				md << "| Location | ~Cells | FFs | RTL Snippet |\n";
			}
			md << "|---|---:|---:|---|\n";
			const size_t shown = std::min(report.hotspots.size(), max_lines);
			for (size_t i = 0; i < shown; ++i) {
				const auto &hs = report.hotspots[i];
				md << std::format("| `{}:{}` | {:.0f} | {} | `{}` |\n",
				                  hs.file, hs.line, std::round(hs.weighted_luts), hs.ffs,
				                  hs.snippet.empty() ? "—" : hs.snippet);
			}
		} else {
			if (report.hotspots_from_pre_abc) {
				md << "### 2. Heaviest RTL Lines (Pre-ABC Estimated LUT Weight + Mapped FFs/Carry)\n\n";
				md << "| Location | ~LUTs (est.) | FFs | Carry | RTL Snippet |\n";
			} else {
				md << "### 2. Heaviest RTL Lines (Mapped Cell Attribution)\n\n";
				md << "| Location | ~LUTs | FFs | Carry | RTL Snippet |\n";
			}
			md << "|---|---:|---:|---:|---|\n";
			const size_t shown = std::min(report.hotspots.size(), max_lines);
			for (size_t i = 0; i < shown; ++i) {
				const auto &hs = report.hotspots[i];
				md << std::format("| `{}:{}` | {:.0f} | {} | {} | `{}` |\n",
				                  hs.file, hs.line, std::round(hs.weighted_luts), hs.ffs, hs.carries,
				                  hs.snippet.empty() ? "—" : hs.snippet);
			}
		}
		md << "\n";
	}

	// 3. Area Smells — reserve dedicated slots per category so module-level control-set warnings
	// never crowd out high-value $pmux crossbars or missed RAM inference hints.
	const bool full_mode = (max_smells >= 20);
	const size_t pmux_cap = full_mode ? max_smells : std::min<size_t>(max_smells, 4);
	const size_t ram_cap = full_mode ? max_smells : std::min<size_t>(max_smells, 3);
	const size_t mod_cap = full_mode ? max_smells : std::min<size_t>(max_smells, 3);

	std::vector<std::string> smell_bullets;

	// 3a. Giant $pmux crossbars (highest priority; scale noise floor on large designs)
	const size_t pmux_min_est = (t.luts > 5000) ? 100 : 0;
	size_t pmux_added = 0;
	for (size_t i = 0; i < report.pmux_smells.size() && pmux_added < pmux_cap; ++i) {
		const auto &pm = report.pmux_smells[i];
		if (pm.est_luts < pmux_min_est) continue;
		std::string loc = pm.file.empty() ? "" : std::format(" at `{}:{}`", pm.file, pm.line);
		std::string case_note =
		    (pm.enclosing_case_line > 0) ? std::format(" *(via `case` at line {})*", pm.enclosing_case_line) : "";
		std::string snip = pm.snippet.empty() ? "" : std::format(" — `{}`{}", pm.snippet, case_note);
		std::string mult = pm.count > 1 ? std::format("{}× `$pmux`, ", pm.count) : "";
		smell_bullets.push_back(std::format(
		    "**Giant `$pmux` Crossbar**: `{}` ({}{}-bit × {}-way, ~{} {}){}{}",
		    pm.instance, mult, pm.width, pm.choices, pm.est_luts,
		    report.is_asic ? "est. comb" : "est. LUTs", loc, snip));
		++pmux_added;
	}

	// 3b. Missed RAM inference / ASIC FF-array hints
	for (size_t i = 0; i < std::min(report.ram_smells.size(), ram_cap); ++i) {
		const auto &rm = report.ram_smells[i];
		std::string loc = rm.file.empty() ? "" : std::format(" at `{}:{}`", rm.file, rm.line);
		std::string dim = rm.depth > 1 ? std::format("{}×{} ({} bits)", rm.depth, rm.width, rm.total_bits)
		                               : std::format("{} bits", rm.total_bits);
		if (report.is_asic) {
			std::string area_est;
			if (report.min_ff_area_um2 > 0.0) {
				const double est_um2 = static_cast<double>(rm.total_bits) * report.min_ff_area_um2;
				area_est = (est_um2 >= 100000.0) ? std::format(" → ~{:.3f} mm² of FFs", est_um2 / 1e6)
				                                 : std::format(" → ~{:.0f} µm² of FFs", est_um2);
			}
			smell_bullets.push_back(std::format(
			    "**Large FF Array (Consider SRAM Macro / Latch RF)**: `{}` `{}` [{}{}]{} — ASIC has no auto-inferred BRAM; convert to sync-read SRAM macro or latch-based RF.",
			    rm.instance, rm.name, dim, area_est, loc));
		} else {
			smell_bullets.push_back(std::format(
			    "**Missed RAM Inference**: `{}` `{}` [{}]{} — {}",
			    rm.instance, rm.name, dim, loc, rm.reason));
		}
	}

	// 3c. Module-level Mux/Crossbar-Heavy, ASIC Resettable FF Overhead, & FPGA Control-Set Fragmentation
	size_t mod_added = 0;
	for (const auto &inst : report.instances) {
		if (mod_added >= mod_cap) break;
		if (inst.luts >= 500 && inst.ffs > 0 && inst.lut_ff_ratio() >= 8.0) {
			if (report.is_asic) {
				smell_bullets.push_back(std::format(
				    "**Mux/Crossbar-Heavy Module**: `{}` has **{:.1f} Comb/FF** ({} comb cells / {} FFs) — inspect wide muxes or decode crossbars.",
				    inst.instance_name, inst.lut_ff_ratio(), inst.luts, inst.ffs));
			} else {
				smell_bullets.push_back(std::format(
				    "**Mux/Crossbar-Heavy Module**: `{}` has **{:.1f} LUT/FF** ({} LUTs / {} FFs) — inspect wide muxes or decode crossbars.",
				    inst.instance_name, inst.lut_ff_ratio(), inst.luts, inst.ffs));
			}
			++mod_added;
		}
		if (mod_added >= mod_cap) break;
		if (report.is_asic) {
			if (inst.resettable_ffs >= 256 && inst.ffs > 0 &&
			    static_cast<double>(inst.resettable_ffs) >= 0.5 * static_cast<double>(inst.ffs)) {
				smell_bullets.push_back(std::format(
				    "**Resettable Datapath FFs**: `{}` has **{}/{} resettable FFs** ({:.0f}%) — dropping reset on datapath storage saves ~15–25% FF area on ASIC.",
				    inst.instance_name, inst.resettable_ffs, inst.ffs,
				    100.0 * static_cast<double>(inst.resettable_ffs) / static_cast<double>(inst.ffs)));
				++mod_added;
			}
		} else if (inst.control_sets >= 16) {
			smell_bullets.push_back(std::format(
			    "**Control-Set Fragmentation**: `{}` has **{} unique `(clk, rst, ce)` control sets** — consolidating reset/enable signals improves slice packing.",
			    inst.instance_name, inst.control_sets));
			++mod_added;
		}
	}

	if (!smell_bullets.empty()) {
		md << "### 3. Area Smell Detectors\n\n";
		for (const auto &b : smell_bullets) {
			md << "- " << b << "\n";
		}
		md << "\n";
	}

	if (!vfs_report_path.empty()) {
		if (!vfs_per_module_path.empty()) {
			md << std::format(
			    "> [!TIP] Full hierarchical & per-line area report saved to `{}` (and `{}`) — read with `fs_read_lines`.\n",
			    vfs_report_path, vfs_per_module_path);
		} else {
			md << std::format(
			    "> [!TIP] Full hierarchical & per-line area report saved to `{}` (read with `fs_read_lines`).\n",
			    vfs_report_path);
		}
	}

	return md.str();
}

} // namespace

std::string verilog_area_analyzer::format_summary_markdown(const area_analysis_report &report,
                                                           size_t max_instances,
                                                           size_t max_lines,
                                                           size_t max_smells,
                                                           std::string_view vfs_report_path,
                                                           std::string_view vfs_per_module_path)
{
	return render_report_markdown(report, max_instances, max_lines, max_smells, vfs_report_path, vfs_per_module_path);
}

std::string verilog_area_analyzer::format_full_markdown(const area_analysis_report &report)
{
	return render_report_markdown(report,
	                              /*max_instances=*/report.instances.size(),
	                              /*max_lines=*/50,
	                              /*max_smells=*/25,
	                              /*vfs_report_path=*/"",
	                              /*vfs_per_module_path=*/"");
}

} // namespace verilog
