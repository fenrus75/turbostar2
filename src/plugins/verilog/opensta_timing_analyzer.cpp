#include "plugins/verilog/opensta_timing_analyzer.h"

#include "fs_utils.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/yosys_ooc_synthesizer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace verilog {

namespace fs = std::filesystem;

namespace {

std::string trim_copy(std::string_view sv)
{
	while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
		sv.remove_prefix(1);
	}
	while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
		sv.remove_suffix(1);
	}
	return std::string(sv);
}

std::string to_lower_copy(std::string_view sv)
{
	std::string out(sv);
	for (char &c : out) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return out;
}

std::string sanitize_tag(std::string_view s)
{
	std::string out;
	out.reserve(s.size());
	for (unsigned char c : s) {
		out.push_back((std::isalnum(c) || c == '_') ? static_cast<char>(c) : '_');
	}
	return out.empty() ? std::string("top") : out;
}

fs::path get_sandbox_safe_tmp_dir(std::string_view project_root)
{
	std::error_code ec;
	fs::path tmp_dir(fs_utils::get_project_tmp_dir());
	if (!tmp_dir.empty() && !tmp_dir.string().starts_with("/tmp/")) {
		fs::create_directories(tmp_dir, ec);
		if (!ec && ::access(tmp_dir.c_str(), W_OK) == 0) {
			return tmp_dir;
		}
	}
	fs::path fallback = fs::absolute(project_root.empty() ? "." : std::string(project_root), ec) / ".turbostar_tmp";
	fs::create_directories(fallback, ec);
	return fallback;
}

// Extract the first readable RTL `file:line` from a Yosys `src` attribute string.
std::pair<std::string, int> first_src_loc(std::string_view src_attr, std::string_view project_root)
{
	std::string_view cur = src_attr;
	while (!cur.empty()) {
		size_t bar = cur.find('|');
		std::string_view part = (bar == std::string_view::npos) ? cur : cur.substr(0, bar);
		cur = (bar == std::string_view::npos) ? std::string_view{} : cur.substr(bar + 1);

		size_t colon = part.rfind(':');
		if (colon == std::string_view::npos || colon == 0) continue;
		std::string_view file_sv = part.substr(0, colon);
		std::string_view line_sv = part.substr(colon + 1);
		size_t dot = line_sv.find('.');
		if (dot != std::string_view::npos) line_sv = line_sv.substr(0, dot);
		int ln = 0;
		try {
			ln = std::stoi(std::string(line_sv));
		} catch (...) {
			continue;
		}
		if (ln <= 0) continue;
		std::string rel = fs_utils::make_relative_to_project(std::string(file_sv), std::string(project_root));
		if (rel.find("techmap") != std::string::npos || rel.starts_with("/usr/")) {
			continue;
		}
		return {rel, ln};
	}
	return {"", 0};
}

std::string read_rtl_line(std::string_view project_root, std::string_view rel_file, int line_num)
{
	if (rel_file.empty() || line_num <= 0) return "";
	fs::path p(rel_file);
	if (p.is_relative() && !project_root.empty()) {
		p = fs::path(project_root) / p;
	}
	std::ifstream ifs{p};
	if (!ifs.is_open()) return "";
	std::string line;
	int cur = 0;
	while (std::getline(ifs, line)) {
		if (++cur == line_num) {
			std::string trimmed = trim_copy(line);
			if (trimmed.size() > 90) {
				trimmed = trimmed.substr(0, 87) + "...";
			}
			return trimmed;
		}
	}
	return "";
}

// Detect the primary clock input port from the mapped Yosys JSON netlist.
std::string detect_clock_port_from_json(const nlohmann::json &j, std::string_view top_mod)
{
	if (!j.is_object() || !j.contains("modules") || !j["modules"].is_object()) {
		return "clk";
	}
	const auto &mods = j["modules"];
	std::string key(top_mod);
	if (!mods.contains(key) && !mods.empty()) {
		key = mods.begin().key();
	}
	if (!mods.contains(key)) return "clk";
	const auto &mod = mods[key];
	if (!mod.contains("ports") || !mod["ports"].is_object()) return "clk";

	std::unordered_map<int, std::string> bit_to_in_port;
	std::vector<std::string> input_ports;
	const auto &ports = mod["ports"];
	for (auto it = ports.begin(); it != ports.end(); ++it) {
		const auto &pname = it.key();
		const auto &pobj = it.value();
		if (!pobj.is_object() || pobj.value("direction", "") != "input") continue;
		input_ports.push_back(pname);
		if (pobj.contains("bits") && pobj["bits"].is_array() && pobj["bits"].size() == 1 &&
		    pobj["bits"][0].is_number_integer()) {
			bit_to_in_port[pobj["bits"][0].get<int>()] = pname;
		}
	}

	// 1. Prefer an input port driving the most FF CLK/CK pins (ignore generic data pin "C" on comb cells)
	std::map<std::string, size_t> clk_pin_hits;
	if (mod.contains("cells") && mod["cells"].is_object()) {
		const auto &cells = mod["cells"];
		for (auto it = cells.begin(); it != cells.end(); ++it) {
			const auto &cobj = it.value();
			if (!cobj.is_object() || !cobj.contains("connections") || !cobj["connections"].is_object()) continue;
			const auto &conns = cobj["connections"];
			for (const char *pin : {"CLK", "CK", "CP"}) {
				if (conns.contains(pin) && conns[pin].is_array() && !conns[pin].empty() &&
				    conns[pin][0].is_number_integer()) {
					int nid = conns[pin][0].get<int>();
					if (auto pit = bit_to_in_port.find(nid); pit != bit_to_in_port.end()) {
						++clk_pin_hits[pit->second];
					}
				}
			}
		}
	}
	if (!clk_pin_hits.empty()) {
		std::string best_clk;
		size_t best_cnt = 0;
		for (const auto &[pname, cnt] : clk_pin_hits) {
			if (cnt > best_cnt) {
				best_cnt = cnt;
				best_clk = pname;
			}
		}
		if (!best_clk.empty()) return best_clk;
	}

	// 2. Fallback: match conventional clock port names
	for (const auto &p : input_ports) {
		const std::string low = to_lower_copy(p);
		if (low == "clk" || low == "clock" || low == "i_clk" || low == "clk_i" || low == "sys_clk") {
			return p;
		}
	}
	for (const auto &p : input_ports) {
		const std::string low = to_lower_copy(p);
		if (low.find("clk") != std::string::npos) {
			return p;
		}
	}
	return "clk";
}

// Normalize OpenSTA cell names (collapse `\\` -> `\` and strip leading `\`) to match Yosys JSON keys.
std::string normalize_sta_cell_name(std::string_view raw)
{
	std::string s;
	s.reserve(raw.size());
	for (size_t i = 0; i < raw.size(); ++i) {
		if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
			s.push_back('\\');
			++i;
		} else {
			s.push_back(raw[i]);
		}
	}
	if (!s.empty() && s.front() == '\\') {
		s.erase(s.begin());
	}
	return s;
}

// Demangle a Yosys flattened net name (e.g. `$flatten\u_fetch.$flatten\u_ring.\head` -> `u_fetch.u_ring.head`).
std::string clean_yosys_net_name(std::string_view raw)
{
	std::string s(raw);
	size_t pos = 0;
	while ((pos = s.find("$flatten\\", pos)) != std::string::npos) {
		s.erase(pos, 9);
	}
	// Remove embedded backslashes (e.g. `u_fetch.\s0_pc` -> `u_fetch.s0_pc`)
	std::string out;
	out.reserve(s.size());
	for (char c : s) {
		if (c != '\\') out.push_back(c);
	}
	return out;
}

struct cell_rtl_info {
	std::string src_file;
	int src_line{0};
	std::string signal_name; // Human RTL register/signal name (with bit index if multi-bit)
	std::string bus_name;    // Base bus name without `[bit]` suffix for GroupBySink deduplication
};

// Build normalized cell_name -> cell_rtl_info map from Yosys mapped JSON for RTL attribution & bus grouping.
std::unordered_map<std::string, cell_rtl_info> build_cell_rtl_map(
    const nlohmann::json &j, std::string_view top_mod, std::string_view project_root)
{
	std::unordered_map<std::string, cell_rtl_info> out;
	if (!j.is_object() || !j.contains("modules") || !j["modules"].is_object()) return out;
	const auto &mods = j["modules"];
	std::string key(top_mod);
	if (!mods.contains(key) && !mods.empty()) key = mods.begin().key();
	if (!mods.contains(key)) return out;
	const auto &mod = mods[key];

	// Net id -> (src loc, clean signal name, bus name), preferring non-hidden user nets
	struct net_meta {
		std::string src_file;
		int src_line{0};
		std::string signal_name;
		std::string bus_name;
		bool hidden{true};
	};
	std::unordered_map<int, net_meta> net_info;
	if (mod.contains("netnames") && mod["netnames"].is_object()) {
		const auto &nets = mod["netnames"];
		for (auto it = nets.begin(); it != nets.end(); ++it) {
			const auto &nname = it.key();
			const auto &nobj = it.value();
			if (!nobj.is_object() || !nobj.contains("bits") || !nobj["bits"].is_array()) continue;
			const std::string bus = clean_yosys_net_name(nname);
			const bool is_mem_transp = (nname.find("emulate_transparency") != std::string::npos);
			const bool is_user_bus = !bus.empty() && bus.front() != '$' && bus.find("$auto$") == std::string::npos &&
			                         bus.find("$abc$") == std::string::npos;
			const bool is_hidden = (nobj.value("hide_name", 0) != 0) || !is_user_bus;
			std::pair<std::string, int> loc{"", 0};
			if (nobj.contains("attributes") && nobj["attributes"].is_object() &&
			    nobj["attributes"].contains("src") && nobj["attributes"]["src"].is_string()) {
				loc = first_src_loc(nobj["attributes"]["src"].get<std::string>(), project_root);
			}
			std::string synthetic_label;
			if (is_mem_transp) {
				std::string prefix = bus;
				if (size_t dot = prefix.find(".$"); dot != std::string::npos) {
					prefix = prefix.substr(0, dot);
				} else if (prefix.starts_with("$")) {
					prefix.clear();
				}
				synthetic_label = prefix.empty() ? "<sram_transparency_ff>"
				                                 : std::format("{}.<sram_transparency_ff>", prefix);
			}
			const auto &bits = nobj["bits"];
			for (size_t bi = 0; bi < bits.size(); ++bi) {
				if (!bits[bi].is_number_integer()) continue;
				int nid = bits[bi].get<int>();
				auto &cur = net_info[nid];
				if (loc.second > 0 && (cur.src_line <= 0 || (!is_hidden && cur.hidden))) {
					cur.src_file = loc.first;
					cur.src_line = loc.second;
				}
				if (is_user_bus && (cur.bus_name.empty() || (!is_hidden && cur.hidden))) {
					cur.bus_name = bus;
					cur.signal_name = (bits.size() > 1) ? std::format("{}[{}]", bus, bi) : bus;
					cur.hidden = is_hidden;
				} else if (is_mem_transp && cur.bus_name.empty()) {
					cur.bus_name = synthetic_label;
					cur.signal_name = synthetic_label;
					cur.hidden = true;
				}
			}
		}
	}

	if (mod.contains("cells") && mod["cells"].is_object()) {
		const auto &cells = mod["cells"];
		for (auto it = cells.begin(); it != cells.end(); ++it) {
			const std::string &cname = it.key();
			const auto &cobj = it.value();
			if (!cobj.is_object()) continue;
			cell_rtl_info info;
			if (cobj.contains("attributes") && cobj["attributes"].is_object() &&
			    cobj["attributes"].contains("src") && cobj["attributes"]["src"].is_string()) {
				auto loc = first_src_loc(cobj["attributes"]["src"].get<std::string>(), project_root);
				info.src_file = std::move(loc.first);
				info.src_line = loc.second;
			}
			if (cobj.contains("connections") && cobj["connections"].is_object()) {
				const auto &conns = cobj["connections"];
				for (const char *pin : {"Q", "QN", "ZN", "Z", "Y", "X", "O"}) {
					if (conns.contains(pin) && conns[pin].is_array() && !conns[pin].empty() &&
					    conns[pin][0].is_number_integer()) {
						if (auto nit = net_info.find(conns[pin][0].get<int>()); nit != net_info.end()) {
							if (info.src_line <= 0 && nit->second.src_line > 0) {
								info.src_file = nit->second.src_file;
								info.src_line = nit->second.src_line;
							}
							if (info.signal_name.empty() && !nit->second.signal_name.empty()) {
								info.signal_name = nit->second.signal_name;
								info.bus_name = nit->second.bus_name;
							}
							break;
						}
					}
				}
			}
			if (info.src_line > 0 || !info.signal_name.empty()) {
				const std::string norm = normalize_sta_cell_name(cname);
				out[norm] = info;
				if (norm != cname) {
					out[cname] = std::move(info);
				}
			}
		}
	}
	return out;
}

// Pick a medium/high-drive buffer cell from the target Liberty file for post-flatten fanout repair.
struct asic_buffer_spec {
	std::string cell_type;
	std::string in_pin;
	std::string out_pin;
};

asic_buffer_spec select_asic_buffer_cell(std::string_view target, std::string_view liberty_path)
{
	const auto &cells_tbl = fpga_project_settings::load_liberty_area_table(liberty_path).cells;
	auto try_cand = [&](const char *name, const char *in_p, const char *out_p) -> asic_buffer_spec {
		if (cells_tbl.find(name) != cells_tbl.end()) {
			return {name, in_p, out_p};
		}
		return {};
	};
	const std::string low_t = to_lower_copy(target);
	if (low_t == "gf180mcu") {
		for (const char *c : {"gf180mcu_fd_sc_mcu7t5v0__buf_8", "gf180mcu_fd_sc_mcu7t5v0__buf_4",
		                      "gf180mcu_fd_sc_mcu7t5v0__buf_2", "gf180mcu_fd_sc_mcu7t5v0__buf_1"}) {
			if (auto s = try_cand(c, "I", "Z"); !s.cell_type.empty()) return s;
		}
	} else if (low_t == "sky130") {
		for (const char *c : {"sky130_fd_sc_hd__buf_8", "sky130_fd_sc_hd__buf_4",
		                      "sky130_fd_sc_hd__buf_2", "sky130_fd_sc_hd__buf_1"}) {
			if (auto s = try_cand(c, "A", "X"); !s.cell_type.empty()) return s;
		}
	} else if (low_t == "ihp_sg13g2") {
		for (const char *c : {"sg13g2_buf_8", "sg13g2_buf_4", "sg13g2_buf_2", "sg13g2_buf_1"}) {
			if (auto s = try_cand(c, "A", "X"); !s.cell_type.empty()) return s;
		}
	}
	return {};
}

// Insert balanced N-ary buffer trees on any non-clock net exceeding `max_fanout` sinks.
// In OOC ASIC synthesis, ABC buffers intra-module combinational nets but cannot see FF Q fanout
// or cross-module loads after flattening; repairing FO > 16 before OpenSTA eliminates artificial
// 50-80 ns unbuffered 1x fanout spikes while keeping clock nets ideal.
size_t insert_fanout_buffer_trees(nlohmann::json &j, std::string_view top_mod,
                                  std::string_view clk_port, const asic_buffer_spec &buf,
                                  size_t max_fanout = 16)
{
	if (buf.cell_type.empty() || max_fanout < 2) return 0;
	if (!j.is_object() || !j.contains("modules") || !j["modules"].is_object()) return 0;
	auto &mods = j["modules"];
	std::string key(top_mod);
	if (!mods.contains(key) && !mods.empty()) key = mods.begin().key();
	if (!mods.contains(key)) return 0;
	auto &mod = mods[key];
	if (!mod.contains("cells") || !mod["cells"].is_object()) return 0;

	std::unordered_set<int> clock_bits;
	int max_net_id = 1;
	if (mod.contains("ports") && mod["ports"].is_object()) {
		for (auto it = mod["ports"].begin(); it != mod["ports"].end(); ++it) {
			const auto &pobj = it.value();
			if (!pobj.is_object() || !pobj.contains("bits") || !pobj["bits"].is_array()) continue;
			const bool is_clk = (it.key() == clk_port);
			for (const auto &b : pobj["bits"]) {
				if (b.is_number_integer()) {
					int nid = b.get<int>();
					max_net_id = std::max(max_net_id, nid);
					if (is_clk) clock_bits.insert(nid);
				}
			}
		}
	}
	if (mod.contains("netnames") && mod["netnames"].is_object()) {
		for (auto it = mod["netnames"].begin(); it != mod["netnames"].end(); ++it) {
			const auto &nobj = it.value();
			if (!nobj.is_object() || !nobj.contains("bits") || !nobj["bits"].is_array()) continue;
			for (const auto &b : nobj["bits"]) {
				if (b.is_number_integer()) {
					max_net_id = std::max(max_net_id, b.get<int>());
				}
			}
		}
	}

	struct sink_ref {
		std::string cell_name;
		std::string port_name;
		size_t bit_idx{0};
	};
	std::unordered_map<int, std::vector<sink_ref>> net_sinks;
	auto &cells = mod["cells"];
	for (auto cit = cells.begin(); cit != cells.end(); ++cit) {
		const auto &cobj = cit.value();
		if (!cobj.is_object() || !cobj.contains("connections") || !cobj["connections"].is_object()) continue;
		const auto &conns = cobj["connections"];
		const bool has_dirs = cobj.contains("port_directions") && cobj["port_directions"].is_object() &&
		                      !cobj["port_directions"].empty();
		for (auto pit = conns.begin(); pit != conns.end(); ++pit) {
			const auto &pname = pit.key();
			const auto &bits = pit.value();
			if (!bits.is_array()) continue;
			const bool is_clk_pin = (pname == "CLK" || pname == "CK" || pname == "CP" ||
			                         pname == "PORT_R_CLK" || pname == "PORT_W_CLK" ||
			                         pname == "PORT_A_CLK" || pname == "PORT_B_CLK");
			const std::string ctype = cobj.value("type", "");
			const bool is_adder = (ctype.find("addf") != std::string::npos || ctype.find("addh") != std::string::npos ||
			                       ctype.find("__fa_") != std::string::npos || ctype.find("__ha_") != std::string::npos);
			const bool is_known_output =
			    (pname == "Z" || pname == "ZN" || pname == "Y" || pname == "X" || pname == "Q" ||
			     pname == "QN" || pname == "Q_N" || pname == "CO" || pname == "COUT" || pname == "SUM" ||
			     pname == "O" || (is_adder && pname == "S") ||
			     pname == "PORT_R_RD_DATA" || pname == "PORT_A_RD_DATA" || pname == "PORT_B_RD_DATA");
			const bool is_input =
			    has_dirs ? (cobj["port_directions"].contains(pname) &&
			                cobj["port_directions"][pname].is_string() &&
			                cobj["port_directions"][pname].get<std::string>() == "input")
			             : (!is_clk_pin && !is_known_output);
			for (size_t bi = 0; bi < bits.size(); ++bi) {
				if (!bits[bi].is_number_integer()) continue;
				int nid = bits[bi].get<int>();
				max_net_id = std::max(max_net_id, nid);
				if (nid <= 1) continue;
				if (is_clk_pin) {
					clock_bits.insert(nid);
				} else if (is_input) {
					net_sinks[nid].push_back({cit.key(), pname, bi});
				}
			}
		}
	}

	int next_net_id = max_net_id + 1;
	size_t inserted = 0;
	for (auto &[nid, sinks] : net_sinks) {
		if (sinks.size() <= max_fanout || clock_bits.contains(nid)) continue;
		std::vector<sink_ref> cur_sinks = std::move(sinks);
		while (cur_sinks.size() > max_fanout) {
			const size_t num_bufs = (cur_sinks.size() + max_fanout - 1) / max_fanout;
			std::vector<sink_ref> next_sinks;
			next_sinks.reserve(num_bufs);
			for (size_t bi = 0; bi < num_bufs; ++bi) {
				const size_t start = (bi * cur_sinks.size()) / num_bufs;
				const size_t end = ((bi + 1) * cur_sinks.size()) / num_bufs;
				const int out_bit = next_net_id++;
				const std::string buf_name = std::format("$ts_fo_buf${}", inserted++);
				cells[buf_name] = {
				    {"hide_name", 1},
				    {"type", buf.cell_type},
				    {"parameters", nlohmann::json::object()},
				    {"attributes", nlohmann::json::object()},
				    {"port_directions", {{buf.in_pin, "input"}, {buf.out_pin, "output"}}},
				    {"connections", {{buf.in_pin, nlohmann::json::array({nid})},
				                     {buf.out_pin, nlohmann::json::array({out_bit})}}},
				};
				for (size_t si = start; si < end; ++si) {
					const auto &sr = cur_sinks[si];
					cells[sr.cell_name]["connections"][sr.port_name][sr.bit_idx] = out_bit;
				}
				next_sinks.push_back({buf_name, buf.in_pin, 0});
			}
			cur_sinks = std::move(next_sinks);
		}
	}
	return inserted;
}

} // namespace

std::vector<opensta_timing_path> opensta_timing_analyzer::parse_sta_report_checks(std::string_view sta_output)
{
	std::vector<opensta_timing_path> paths;
	opensta_timing_path cur;
	bool in_path = false;
	bool in_arrival_section = false;

	size_t pos = 0;
	while (pos < sta_output.size()) {
		size_t nl = sta_output.find('\n', pos);
		std::string_view raw = (nl == std::string_view::npos) ? sta_output.substr(pos) : sta_output.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? sta_output.size() : (nl + 1);
		std::string line = trim_copy(raw);
		if (line.empty()) continue;

		if (line.starts_with("Startpoint:")) {
			if (in_path) {
				paths.push_back(std::move(cur));
				cur = opensta_timing_path{};
			}
			in_path = true;
			in_arrival_section = true;
			cur.startpoint = trim_copy(std::string_view(line).substr(11));
			continue;
		}
		if (!in_path) continue;

		if (line.starts_with("Endpoint:")) {
			cur.endpoint = trim_copy(std::string_view(line).substr(9));
			continue;
		}
		if (line.starts_with("Path Group:")) {
			cur.path_group = trim_copy(std::string_view(line).substr(11));
			continue;
		}
		if (line.find("data arrival time") != std::string::npos) {
			in_arrival_section = false;
			std::istringstream iss(line);
			double val = 0.0;
			if (iss >> val) cur.data_arrival_ns = std::abs(val);
			continue;
		}
		if (line.find("data required time") != std::string::npos) {
			std::istringstream iss(line);
			double val = 0.0;
			if (iss >> val) cur.data_required_ns = val;
			continue;
		}
		if (line.find("slack (") != std::string::npos) {
			std::istringstream iss(line);
			double val = 0.0;
			if (iss >> val) cur.slack_ns = val;
			cur.met = (line.find("slack (MET)") != std::string::npos);
			paths.push_back(std::move(cur));
			cur = opensta_timing_path{};
			in_path = false;
			in_arrival_section = false;
			continue;
		}

		// Parse cell output pin hops during the data-arrival section:
		// e.g. `1  0.00  0.37  0.23  2.63 ^ _097_/ZN (gf180mcu_fd_sc_mcu7t5v0__oai21_1)`
		if (in_arrival_section && line.find('(') != std::string::npos && line.find(')') != std::string::npos) {
			const size_t lp = line.rfind('(');
			const size_t rp = line.rfind(')');
			if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
				std::string ctype = line.substr(lp + 1, rp - lp - 1);
				// Skip "(net)" / "(in)" / "(out)" annotations; keep standard-cell hops
				if (ctype == "net" || ctype == "in" || ctype == "out" || ctype.find(' ') != std::string::npos) {
					continue;
				}
				std::string prefix = trim_copy(std::string_view(line).substr(0, lp));
				// Tokenize prefix: [... inc time ^/v pin_name]
				std::istringstream iss(prefix);
				std::vector<std::string> toks;
				std::string tok;
				while (iss >> tok) toks.push_back(std::move(tok));
				if (toks.size() >= 4) {
					const std::string &pin_name = toks.back();
					const std::string &edge = toks[toks.size() - 2];
					if (edge == "^" || edge == "v") {
						try {
							double arr = std::stod(toks[toks.size() - 3]);
							double inc = std::stod(toks[toks.size() - 4]);
							int fo = 0;
							if (toks.size() >= 7) {
								// Fanout is the first integer column when present (output pins)
								fo = std::stoi(toks[0]);
							}
							// Only keep hops with non-zero delay (gate output pins) or the launch FF
							if (inc > 0.0 || cur.hops.empty()) {
								opensta_path_hop hop;
								hop.instance_pin = pin_name;
								hop.cell_type = std::move(ctype);
								hop.delay_ns = inc;
								hop.arrival_ns = arr;
								hop.fanout = fo;
								cur.hops.push_back(std::move(hop));
							}
						} catch (...) {
						}
					}
				}
			}
		}
	}
	if (in_path) {
		paths.push_back(std::move(cur));
	}
	return paths;
}

bool opensta_timing_analyzer::synthesize_and_analyze(
    const fpga_target_config &cfg,
    std::span<const std::string> source_files,
    std::string_view project_root,
    size_t top_k,
    int timeout_sec,
    opensta_timing_report &out_report,
    std::string &out_error,
    std::function<bool()> is_cancelled,
    std::function<void(int64_t, int64_t, std::string_view)> on_progress)
{
	out_report = opensta_timing_report{};
	out_error.clear();

	const auto sys_tools = fpga_project_settings::detect_system_tools(cfg.sby_path, /*probe_versions=*/false);
	std::string yosys_bin = !sys_tools.yosys_path.empty() ? sys_tools.yosys_path : fs_utils::find_executable("yosys");
	if (yosys_bin.empty()) {
		out_error = "`yosys` executable not found on PATH";
		return false;
	}
	std::string sta_bin = !sys_tools.opensta_path.empty() ? sys_tools.opensta_path : fs_utils::find_executable("sta");
	if (sta_bin.empty()) {
		out_error = "OpenSTA (`sta`) executable not found on PATH (required for ASIC timing analysis)";
		return false;
	}

	std::string liberty_path = fpga_project_settings::resolve_asic_liberty_file(cfg.target, cfg.liberty_file);
	if (liberty_path.empty()) {
		out_error = std::format(
		    "No standard-cell Liberty (.lib) file found for ASIC target `{}`. "
		    "Install the PDK into `~/.ciel/` (or set `$PDK_ROOT`) or configure `fpga.liberty_file` in `turbostar.json`.",
		    cfg.target);
		return false;
	}
	std::string quoted_lib, qerr;
	if (!fpga_project_settings::quote_yosys_path(liberty_path, quoted_lib, qerr)) {
		out_error = qerr;
		return false;
	}

	std::string safe_yosys_args;
	if (!cfg.yosys_synth_args.empty()) {
		if (!fpga_project_settings::format_safe_yosys_args(cfg.yosys_synth_args, safe_yosys_args, qerr)) {
			out_error = std::format("Invalid yosys_synth_args: {}", qerr);
			return false;
		}
	}

	const double period_ns = (cfg.freq_mhz > 0.0) ? (1000.0 / cfg.freq_mhz) : 10.0;
	const double period_ps = period_ns * 1000.0;

	out_report.module_name = cfg.top_module;
	out_report.target = cfg.target;
	out_report.liberty_file = liberty_path;
	out_report.liberty_corner = fs::path(liberty_path).stem().string();
	out_report.target_period_ns = period_ns;
	out_report.target_freq_mhz = 1000.0 / period_ns;

	static std::atomic<uint64_t> sta_seq{0};
	const fs::path work_tmp = get_sandbox_safe_tmp_dir(project_root);
	const fs::path run_dir = work_tmp / std::format("opensta_{}_{}_{}", sanitize_tag(cfg.top_module),
	                                                static_cast<long>(getpid()),
	                                                sta_seq.fetch_add(1, std::memory_order_relaxed));
	std::error_code ec;
	fs::create_directories(run_dir, ec);
	struct scoped_cleanup {
		fs::path dir;
		~scoped_cleanup()
		{
			std::error_code rm_ec;
			if (!dir.empty()) fs::remove_all(dir, rm_ec);
		}
	} cleanup{run_dir};

	const fs::path mapped_json = run_dir / "mapped.json";
	const fs::path mapped_v = run_dir / "mapped.v";
	const fs::path sdc_path = run_dir / "design.sdc";
	const fs::path tcl_path = run_dir / "run_sta.tcl";

	std::vector<std::string> ordered_sources(source_files.begin(), source_files.end());
	verilog_module_scanner::order_sources_packages_first(ordered_sources);

	const auto inc_dirs = fpga_project_settings::collect_include_dirs(project_root, cfg.sv_path, ordered_sources);
	const std::string inc_flags = fpga_project_settings::format_yosys_include_flags(inc_dirs);
	const bool use_slang = fpga_project_settings::yosys_supports_slang(yosys_bin);

	// Step 1: Synthesize to ASIC standard cells (parallel OOC when cfg.no_flatten is set)
	if (on_progress) {
		on_progress(0, 3, std::format("ASIC Liberty synthesis ({})", cfg.top_module));
	}
	bool ran_ooc = false;
	if (cfg.no_flatten) {
		yosys_ooc_result ooc_res;
		yosys_ooc_synthesizer::synthesize(
		    yosys_ooc_options{
		        .yosys_bin = yosys_bin,
		        .use_slang = use_slang,
		        .yosys_inc_flags = inc_flags,
		        .source_files = ordered_sources,
		        .target = cfg.target,
		        .top_module = cfg.top_module,
		        .out_json_path = mapped_json.string(),
		        .safe_yosys_args = safe_yosys_args,
		        .quoted_liberty_file = quoted_lib,
		        .clock_period_ps = period_ps,
		        .no_abc9 = cfg.no_abc9,
		        .run_check = false,
		        .timeout_sec = timeout_sec,
		        .min_ooc_cells = 10,
		        .cache_dir = "",
		        .is_cancelled = is_cancelled,
		        .on_progress = on_progress,
		    },
		    ooc_res);
		if (ooc_res.used_ooc) {
			ran_ooc = true;
			if (!ooc_res.ok) {
				out_error = ooc_res.failed_module.empty()
				                ? std::format("OOC ASIC synthesis failed: {}", ooc_res.error)
				                : std::format("OOC ASIC synthesis failed on '{}': {}", ooc_res.failed_module,
				                              ooc_res.combined_log);
				return false;
			}
		}
	}

	if (!ran_ooc) {
		std::string q_json;
		if (!fpga_project_settings::quote_yosys_path(mapped_json.string(), q_json, qerr)) {
			out_error = qerr;
			return false;
		}
		std::string file_args;
		for (const auto &s : ordered_sources) {
			std::string qs;
			if (!fpga_project_settings::quote_yosys_path(s, qs, qerr)) {
				out_error = qerr;
				return false;
			}
			file_args += " " + qs;
		}
		const std::string synth_pass = fpga_project_settings::build_yosys_fpga_synth_script({
		    .target = cfg.target,
		    .top_module = cfg.top_module,
		    .quoted_out_json = q_json,
		    .safe_yosys_args = safe_yosys_args,
		    .quoted_liberty_file = quoted_lib,
		    .clock_period_ps = period_ps,
		    .no_flatten = cfg.no_flatten,
		    .no_abc9 = cfg.no_abc9,
		    .run_check = false,
		});
		const std::string read_cmd =
		    use_slang
		        ? std::format("read_slang --single-unit{}{} --top {}{}",
		                      cfg.no_flatten ? " --keep-hierarchy" : "", inc_flags, cfg.top_module, file_args)
		        : std::format("read_verilog -sv{}{}", inc_flags, file_args);
		const std::string cmd = std::format("{}{} -q -p {} 2>&1",
		                                    fs_utils::escape_shell_arg(yosys_bin),
		                                    use_slang ? fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
		                                    fs_utils::escape_shell_arg(std::format("{}; {}", read_cmd, synth_pass)));
		std::string y_out;
		{
			verilog_sim_build_cache::scoped_eda_permit permit(verilog_sim_build_cache::get_instance());
			y_out = fs_utils::execute_command_sync(cmd, timeout_sec, is_cancelled);
		}
		if (!fs::exists(mapped_json, ec) || fs::file_size(mapped_json, ec) == 0) {
			out_error = std::format("Yosys ASIC synthesis failed for `{}`:\n{}", cfg.top_module, y_out);
			return false;
		}
	}

	if (is_cancelled && is_cancelled()) {
		out_error = "ASIC timing analysis cancelled";
		return false;
	}

	// Step 2: Load mapped JSON for area/clock/RTL src map, repair high-fanout nets, then emit Verilog for OpenSTA
	if (on_progress) {
		on_progress(1, 3, std::format("Buffering & writing gate-level netlist ({})", cfg.top_module));
	}
	nlohmann::json mapped_j;
	{
		std::ifstream ifs{mapped_json};
		try {
			ifs >> mapped_j;
		} catch (const std::exception &e) {
			out_error = std::format("Failed to parse mapped JSON netlist: {}", e.what());
			return false;
		}
	}

	out_report.area.target = cfg.target;
	std::string area_err;
	(void)verilog_area_analyzer::analyze_mapped_netlist(
	    mapped_j, cfg.top_module, project_root, out_report.area, area_err, liberty_path);

	const std::string clk_port = detect_clock_port_from_json(mapped_j, cfg.top_module);
	out_report.clock_port = clk_port;
	const auto cell_rtl_map = build_cell_rtl_map(mapped_j, cfg.top_module, project_root);

	fs::path json_for_verilog = mapped_json;
	const auto buf_spec = select_asic_buffer_cell(cfg.target, liberty_path);
	if (!buf_spec.cell_type.empty()) {
		const size_t nbufs = insert_fanout_buffer_trees(mapped_j, cfg.top_module, clk_port, buf_spec, 16);
		if (nbufs > 0) {
			json_for_verilog = run_dir / "buffered.json";
			std::ofstream ofs{json_for_verilog};
			ofs << mapped_j.dump();
		}
	}

	{
		std::string q_json, q_v;
		if (!fpga_project_settings::quote_yosys_path(json_for_verilog.string(), q_json, qerr) ||
		    !fpga_project_settings::quote_yosys_path(mapped_v.string(), q_v, qerr)) {
			out_error = qerr;
			return false;
		}
		// Strip INIT parameters on blackboxed ASIC SRAM macros (OpenSTA's gate-level Verilog parser
		// rejects `#(.INIT(4096'b...))` parameter overrides) and pass `-norename` so OpenSTA cell
		// names match `mapped.json` for RTL line/snippet correlation.
		const std::string conv_cmd = std::format(
		    "{} -q -p {} 2>&1",
		    fs_utils::escape_shell_arg(yosys_bin),
		    fs_utils::escape_shell_arg(std::format(
		        "read_json {}; setparam -unset INIT t:TURBOSTAR_ASIC_SRAM_512X8_*; "
		        "write_verilog -noattr -noexpr -nohex -nodec -norename {}",
		        q_json, q_v)));
		std::string conv_out = fs_utils::execute_command_sync(conv_cmd, std::min(timeout_sec, 120), is_cancelled);
		if (!fs::exists(mapped_v, ec) || fs::file_size(mapped_v, ec) == 0) {
			out_error = std::format("Failed to emit gate-level Verilog for OpenSTA:\n{}", conv_out);
			return false;
		}
	}

	// Step 3: Run OpenSTA (`sta`)
	if (on_progress) {
		on_progress(2, 3, std::format("Running OpenSTA ({})", cfg.top_module));
	}
	{
		std::ofstream sdc(sdc_path);
		sdc << std::format("create_clock -name clk -period {:.3f} [get_ports {{{}}}]\n", period_ns, clk_port);
	}
	{
		const size_t report_count = std::max<size_t>(1, std::min<size_t>(top_k, 10));
		// Request extra paths so bus-level GroupBySink deduplication surfaces distinct register bottlenecks
		const size_t fetch_count = std::min<size_t>(std::max<size_t>(report_count * 12, 30), 80);
		std::ofstream tcl(tcl_path);
		tcl << std::format("read_liberty {{{}}}\n", liberty_path);
		tcl << std::format("read_verilog {{{}}}\n", mapped_v.string());
		tcl << std::format("link_design {{{}}}\n", cfg.top_module);
		tcl << std::format("read_sdc {{{}}}\n", sdc_path.string());
		tcl << std::format("report_checks -path_delay max -group_path_count {} -fields {{slew cap input_pins fanout}}\n",
		                   fetch_count);
		tcl << "report_worst_slack -max\n";
		tcl << "exit\n";
	}

	const std::string sta_cmd = std::format("{} -exit -no_init -no_splash {} </dev/null 2>&1",
	                                        fs_utils::escape_shell_arg(sta_bin),
	                                        fs_utils::escape_shell_arg(tcl_path.string()));
	std::string sta_out;
	{
		verilog_sim_build_cache::scoped_eda_permit permit(verilog_sim_build_cache::get_instance());
		sta_out = fs_utils::execute_command_sync(sta_cmd, std::min(timeout_sec, 180), is_cancelled);
	}
	if (sta_out.find("Process exited with code 0") == std::string::npos) {
		out_error = std::format("OpenSTA failed for `{}`:\n{}", cfg.top_module, sta_out);
		return false;
	}

	auto raw_paths = parse_sta_report_checks(sta_out);
	if (!raw_paths.empty()) {
		out_report.has_timing_paths = true;
		const auto &worst = raw_paths.front();
		out_report.worst_arrival_ns = worst.data_arrival_ns;
		out_report.worst_slack_ns = worst.slack_ns;
		const double effective_period_ns = period_ns - worst.slack_ns;
		if (effective_period_ns > 0.001) {
			out_report.estimated_fmax_mhz = 1000.0 / effective_period_ns;
		}

		auto lookup_cell = [&](std::string_view raw_cell) -> const cell_rtl_info * {
			// Strip optional OpenSTA trailing annotation like " (rising edge-triggered ...)"
			std::string_view tok = raw_cell;
			if (size_t sp = tok.find(' '); sp != std::string_view::npos) {
				tok = tok.substr(0, sp);
			}
			const std::string norm = normalize_sta_cell_name(tok);
			if (auto it = cell_rtl_map.find(norm); it != cell_rtl_map.end()) {
				return &it->second;
			}
			return nullptr;
		};

		// Enrich startpoints/endpoints/hops with human RTL register names & source lines,
		// and group by sink register bus so top-K surfaces distinct timing bottlenecks.
		const size_t max_keep = std::max<size_t>(1, std::min<size_t>(top_k, 10));
		std::unordered_set<std::string> seen_sink_buses;
		std::vector<opensta_timing_path> grouped_paths;
		grouped_paths.reserve(max_keep);

		for (auto &path : raw_paths) {
			std::string sink_bus;
			if (const auto *sp = lookup_cell(path.startpoint); sp != nullptr && !sp->signal_name.empty()) {
				path.startpoint = (sp->src_line > 0)
				                      ? std::format("{} ({}:{})", sp->signal_name, sp->src_file, sp->src_line)
				                      : sp->signal_name;
			} else {
				path.startpoint = clean_yosys_net_name(normalize_sta_cell_name(path.startpoint));
			}
			if (const auto *ep = lookup_cell(path.endpoint); ep != nullptr && !ep->signal_name.empty()) {
				sink_bus = ep->bus_name;
				path.endpoint = (ep->src_line > 0)
				                    ? std::format("{} ({}:{})", ep->signal_name, ep->src_file, ep->src_line)
				                    : ep->signal_name;
			} else {
				path.endpoint = clean_yosys_net_name(normalize_sta_cell_name(path.endpoint));
				sink_bus = path.endpoint;
			}
			if (!sink_bus.empty() && !seen_sink_buses.insert(sink_bus).second) {
				continue;
			}
			for (auto &hop : path.hops) {
				std::string cell_inst = hop.instance_pin;
				if (size_t slash = cell_inst.rfind('/'); slash != std::string::npos) {
					cell_inst = cell_inst.substr(0, slash);
				}
				if (const auto *ci = lookup_cell(cell_inst); ci != nullptr) {
					if (ci->src_line > 0) {
						hop.src_loc = std::format("{}:{}", ci->src_file, ci->src_line);
						hop.rtl_snippet = read_rtl_line(project_root, ci->src_file, ci->src_line);
					}
					if (hop.rtl_snippet.empty() && !ci->signal_name.empty()) {
						hop.rtl_snippet = ci->signal_name;
					}
				}
			}
			grouped_paths.push_back(std::move(path));
			if (grouped_paths.size() >= max_keep) break;
		}
		out_report.paths = std::move(grouped_paths);
	}

	if (on_progress) {
		on_progress(3, 3, std::format("OpenSTA complete ({:.1f} MHz)", out_report.estimated_fmax_mhz));
	}
	return true;
}

std::string opensta_timing_analyzer::format_markdown(const opensta_timing_report &report,
                                                     size_t max_paths,
                                                     int show_code)
{
	std::ostringstream md;
	md << std::format("## ASIC Pre-PnR Static Timing Analysis (OpenSTA): `{}` ({}", report.module_name, report.target);
	if (!report.liberty_corner.empty()) {
		md << std::format(" / `{}`", report.liberty_corner);
	}
	md << ")\n\n";

	if (report.has_timing_paths) {
		const std::string status = report.worst_slack_ns >= 0.0 ? "MET" : "VIOLATED";
		md << std::format("- **Estimated Pre-PnR Fmax**: **{:.2f} MHz** *(zero-wireload; expect ~20–35% lower post-routing)*\n",
		                  report.estimated_fmax_mhz);
		md << std::format("- **Clock (`{}`)**: `{:.2f} MHz` (`{:.2f} ns`) | **Worst Arrival**: `{:.2f} ns` | **Setup Slack**: `{:+.2f} ns` (**{}**)\n",
		                  report.clock_port, report.target_freq_mhz, report.target_period_ns,
		                  report.worst_arrival_ns, report.worst_slack_ns, status);
	} else {
		md << std::format("- **Timing Paths**: *No reg-to-reg setup paths found on clock `{}` (combinational-only or unconstrained I/O)*\n",
		                  report.clock_port);
	}

	if (report.area.is_asic && report.area.totals.stdcells > 0) {
		const double mm2 = report.area.totals.area_um2 / 1e6;
		const double kge = (report.area.nand2_area_um2 > 0.0)
		                       ? (report.area.totals.area_um2 / report.area.nand2_area_um2 / 1000.0)
		                       : 0.0;
		md << std::format("- **Silicon Area**: **{:.1f} µm²** (`{:.4f} mm²`)", report.area.totals.area_um2, mm2);
		if (kge > 0.0) md << std::format(" | **{:.2f} kGE**", kge);
		md << std::format(" | **StdCells**: `{}` | **FFs**: `{}`\n",
		                  report.area.totals.stdcells, report.area.totals.ffs);
	}
	md << "\n";

	const size_t shown = std::min(report.paths.size(), std::max<size_t>(1, max_paths));
	if (shown > 0) {
		md << std::format("### Top {} Critical Setup Path{}\n\n", shown, shown == 1 ? "" : "s");
		for (size_t i = 0; i < shown; ++i) {
			const auto &p = report.paths[i];
			md << std::format("#### Path {}: `{}` → `{}` (Arrival: `{:.2f} ns`, Slack: `{:+.2f} ns`, {})\n\n",
			                  i + 1, p.startpoint, p.endpoint, p.data_arrival_ns, p.slack_ns,
			                  p.met ? "MET" : "VIOLATED");
			if (!p.hops.empty()) {
				md << "| # | Cell Type | +ns | Arr ns | FO | RTL Location | Snippet |\n";
				md << "|---:|---|---:|---:|---:|---|---|\n";
				const size_t max_hops = std::min<size_t>(p.hops.size(), 25);
				for (size_t hi = 0; hi < max_hops; ++hi) {
					const auto &h = p.hops[hi];
					std::string short_cell = h.cell_type;
					if (size_t dunder = short_cell.find("__"); dunder != std::string::npos) {
						short_cell = short_cell.substr(dunder + 2);
					}
					std::string loc = h.src_loc.empty() ? "—" : std::format("`{}`", h.src_loc);
					std::string snip = (show_code > 0 && !h.rtl_snippet.empty())
					                       ? std::format("`{}`", h.rtl_snippet)
					                       : "—";
					md << std::format("| {} | `{}` | {:.2f} | {:.2f} | {} | {} | {} |\n",
					                  hi + 1, short_cell, h.delay_ns, h.arrival_ns, h.fanout, loc, snip);
				}
				if (p.hops.size() > max_hops) {
					md << std::format("\n*({} additional hops omitted)*\n", p.hops.size() - max_hops);
				}
				md << "\n";
			}
		}
	}

	return md.str();
}

} // namespace verilog
