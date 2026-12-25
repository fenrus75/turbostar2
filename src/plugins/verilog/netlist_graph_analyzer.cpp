#include "plugins/verilog/netlist_graph_analyzer.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/vcd_parser_cache.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/yosys_netlist_reader.h"
#include "plugins/verilog/yosys_ooc_synthesizer.h"
#include "plugins/verilog/nextpnr_timing_analyzer.h"
#include "fs_utils.h"
#include "mapped_file.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <format>
#include <iostream>
#include <unistd.h>

namespace verilog
{

static std::string format_src_loc(std::string_view raw_src)
{
	std::string cleaned = yosys_netlist_reader::clean_src_location(raw_src);
	if (cleaned.empty()) {
		return "";
	}
	size_t colon = cleaned.rfind(':');
	if (colon != std::string::npos) {
		std::string file_part = cleaned.substr(0, colon);
		std::string line_part = cleaned.substr(colon);
		std::filesystem::path fp(file_part);
		return fp.filename().string() + line_part;
	}
	std::filesystem::path fp(cleaned);
	return fp.filename().string();
}

static std::string join_strings(std::span<const std::string> items, std::string_view delim)
{
	std::string res;
	for (size_t i = 0; i < items.size(); ++i) {
		if (i > 0) {
			res += delim;
		}
		res += items[i];
	}
	return res;
}

bool netlist_graph_analyzer::is_sequential_cell_type(std::string_view type) noexcept
{
	if (type.empty()) {
		return false;
	}
	if (type.starts_with("$_") &&
	    (type.find("FF") != std::string_view::npos || type.find("LATCH") != std::string_view::npos)) {
		return true;
	}
	if (type.starts_with("$dff") || type.starts_with("$adff") || type.starts_with("$sdff") ||
	    type.starts_with("$aldff") || type.starts_with("$dffe") || type.starts_with("$adffe") ||
	    type.starts_with("$sdffe") || type.starts_with("$dlatch") || type.starts_with("$adlatch") ||
	    type.starts_with("$sdffce") || type.starts_with("$ff")) {
		return true;
	}
	if (type.starts_with("SB_DFF") || type.starts_with("TRELLIS_FF")) {
		return true;
	}
	if (type.starts_with("FDRE") || type.starts_with("FDSE") || type.starts_with("FDCE") ||
	    type.starts_with("FDPE")) {
		return true;
	}
	// Standard ASIC PDK Liberty flip-flops / latches (GF180MCU, SKY130, IHP SG13G2)
	if (type.find("__dff") != std::string_view::npos || type.find("__dfx") != std::string_view::npos ||
	    type.find("__dfr") != std::string_view::npos || type.find("__dfs") != std::string_view::npos ||
	    type.find("__dfbb") != std::string_view::npos || type.find("__lat") != std::string_view::npos ||
	    type.find("__dlx") != std::string_view::npos || type.find("__dlr") != std::string_view::npos ||
	    type.starts_with("sg13g2_dfr") || type.starts_with("sg13g2_dfs") || type.starts_with("sg13g2_dlh")) {
		return true;
	}
	if (is_ram_cell_type(type)) {
		return true;
	}
	return false;
}

bool netlist_graph_analyzer::is_lut_cell_type(std::string_view type) noexcept
{
	if (type.empty()) {
		return false;
	}
	return type == "$lut" || type == "SB_LUT4" || type.starts_with("LUT") ||
	       type.find("_LUT") != std::string_view::npos;
}

bool netlist_graph_analyzer::is_carry_cell_type(std::string_view type) noexcept
{
	if (type.empty()) {
		return false;
	}
	return type == "SB_CARRY" || type.find("CARRY") != std::string_view::npos ||
	       type.find("CCU2") != std::string_view::npos;
}

bool netlist_graph_analyzer::is_ram_cell_type(std::string_view type) noexcept
{
	if (type.empty()) {
		return false;
	}
	return type.starts_with("$mem") || type.find("RAM") != std::string_view::npos ||
	       type.find("BRAM") != std::string_view::npos || type.find("FIFO") != std::string_view::npos ||
	       type.starts_with("DP16KD") || type.starts_with("PDPW16KD") ||
	       type.find("DPR16X4") != std::string_view::npos;
}

bool netlist_graph_analyzer::is_dsp_cell_type(std::string_view type) noexcept
{
	if (type.empty()) {
		return false;
	}
	return type.starts_with("SB_MAC") || type.find("DSP") != std::string_view::npos ||
	       type.find("MULT") != std::string_view::npos;
}

bool netlist_graph_analyzer::is_clock_pin(std::string_view /* cell_type */, std::string_view port_name) noexcept
{
	return port_name == "C" || port_name == "c" || port_name == "CLK" || port_name == "clk" ||
	       port_name == "CLKA" || port_name == "CLKB" || port_name == "WCK" ||
	       port_name == "clock" || port_name == "Clock" || port_name.ends_with("CLK") ||
	       port_name.ends_with("clk") || port_name.ends_with("_clock");
}

bool netlist_graph_analyzer::is_sequential_sink_pin(std::string_view cell_type, std::string_view port_name) noexcept
{
	if (is_clock_pin(cell_type, port_name)) {
		return false;
	}
	// Any input to a sequential cell that is not a clock pin is a timing sink (data, enable, reset, etc.)
	if (is_sequential_cell_type(cell_type)) {
		return true;
	}
	return port_name == "D" || port_name == "d" || port_name == "AD" || port_name == "D_IN" ||
	       port_name == "DATA" || port_name == "ENABLE" || port_name == "EN" || port_name == "E" ||
	       port_name == "RESET" || port_name == "R" || port_name == "SET" || port_name == "S" ||
	       port_name == "CLR" || port_name == "PRE" || port_name == "SR" || port_name == "CE" ||
	       port_name == "ARST" || port_name == "SRST" || port_name == "ALOAD";
}

bool netlist_graph_analyzer::is_sequential_source_pin(std::string_view cell_type, std::string_view port_name) noexcept
{
	if (!is_sequential_cell_type(cell_type)) {
		return false;
	}
	return port_name == "Q" || port_name == "q" || port_name == "QN" || port_name == "Q_N" ||
	       port_name == "DATA_OUT" || port_name == "Q_OUT" || port_name == "O" ||
	       port_name == "RD_DATA" || port_name == "RDATA" || port_name.starts_with("DO") ||
	       port_name.ends_with("_RD_DATA");
}

bool netlist_graph_analyzer::load_from_file(std::string_view untrusted_path, std::string &out_error, std::string_view module_name)
{
	std::string safe_path(untrusted_path);
	std::error_code ec;
	auto abs_p = std::filesystem::absolute(safe_path, ec);
	netlist_dir_ = (!ec && abs_p.has_parent_path()) ? abs_p.parent_path().string() : std::filesystem::path(safe_path).parent_path().string();

	mapped_file mf;
	std::string map_err;
	if (!mf.open(safe_path, map_err, /*populate=*/true)) {
		out_error = std::format("Failed to open file: {}", safe_path);
		return false;
	}

	try {
		nlohmann::json j = nlohmann::json::parse(mf.string_view());
		return load_from_json(j, out_error, module_name);
	} catch (const std::exception &ex) {
		out_error = std::format("JSON parse error in {}: {}", safe_path, ex.what());
		return false;
	}
}

bool netlist_graph_analyzer::load_from_json_string(std::string_view untrusted_json, std::string &out_error, std::string_view module_name)
{
	try {
		nlohmann::json j = nlohmann::json::parse(untrusted_json);
		return load_from_json(j, out_error, module_name);
	} catch (const std::exception &ex) {
		out_error = std::format("JSON parse error: {}", ex.what());
		return false;
	}
}

bool netlist_graph_analyzer::load_from_json(const nlohmann::json &j, std::string &out_error, std::string_view module_name)
{
	if (!j.contains("modules") || !j["modules"].is_object()) {
		out_error = "Netlist JSON does not contain a 'modules' object";
		return false;
	}

	const auto &modules = j["modules"];
	if (modules.empty()) {
		out_error = "No modules found in netlist JSON";
		return false;
	}

	const nlohmann::json *chosen_mod = nullptr;
	std::string chosen_name;

	if (!module_name.empty()) {
		auto it = modules.find(std::string(module_name));
		if (it != modules.end() && it->is_object()) {
			chosen_mod = &(*it);
			chosen_name = std::string(module_name);
		} else {
			out_error = std::format("Module '{}' not found in netlist", module_name);
			return false;
		}
	} else {
		// Look for module with "top": 1 attribute
		for (const auto &[name, m] : modules.items()) {
			if (m.is_object() && m.contains("attributes") && m["attributes"].is_object()) {
				const auto &attrs = m["attributes"];
				if (attrs.contains("top")) {
					auto top_val = attrs["top"];
					if ((top_val.is_number() && top_val.get<int>() == 1) ||
					    (top_val.is_string() && top_val.get<std::string>() == "00000000000000000000000000000001")) {
						chosen_mod = &m;
						chosen_name = name;
						break;
					}
				}
			}
		}

		// Fallback to first module
		if (!chosen_mod) {
			auto it = modules.begin();
			chosen_mod = &(*it);
			chosen_name = it.key();
		}
	}

	module_name_ = chosen_name;
	build_graph(*chosen_mod);
	analyze_paths();
	return true;
}

void netlist_graph_analyzer::build_graph(const nlohmann::json &mod_obj)
{
	cells_.clear();
	bit_drivers_.clear();
	bit_loads_.clear();
	bit_output_port_loads_.clear();
	bit_to_net_name_.clear();
	bit_to_src_loc_.clear();
	bit_to_user_name_.clear();
	net_alias_map_.clear();
	input_ports_.clear();
	output_ports_.clear();
	memo_downstream_.clear();
	recursion_stack_.clear();
	memo_upstream_.clear();
	upstream_recursion_stack_.clear();
	all_reg_to_reg_paths_.clear();
	all_in_to_reg_paths_.clear();
	all_reg_to_out_paths_.clear();
	all_in_to_out_paths_.clear();
	max_reg_to_reg_depth_ = 0;
	area_summary_ = {};
	auto corr_tables = yosys_netlist_reader::build_correlation_tables(mod_obj, netlist_dir_);

	// Pre-scan cells to identify which RTL source file drives each bit ID
	std::map<int, std::string> bit_driver_file;
	if (mod_obj.contains("cells") && mod_obj["cells"].is_object()) {
		for (const auto &[cname, cobj] : mod_obj["cells"].items()) {
			std::string csrc;
			if (cobj.contains("attributes") && cobj["attributes"].is_object()) {
				csrc = format_src_loc(cobj["attributes"].value("src", ""));
			}
			if (csrc.empty() || yosys_netlist_reader::is_library_source(csrc)) continue;
			size_t colon = csrc.find(':');
			std::string cfile = (colon != std::string::npos) ? csrc.substr(0, colon) : csrc;
			if (cobj.contains("connections") && cobj["connections"].is_object()) {
				for (const auto &[pname, conn_arr] : cobj["connections"].items()) {
					if ((pname == "Q" || pname == "q" || pname == "Y" || pname == "y" || pname == "O" || pname == "CO" || pname == "COUT") && conn_arr.is_array()) {
						for (const auto &b : conn_arr) {
							if (b.is_number_integer() && b.get<int>() > 0) {
								bit_driver_file[b.get<int>()] = cfile;
							}
						}
					}
				}
			}
		}
	}

	auto resolve_alias = [this](std::string_view name) -> std::string {
		std::string s(name);
		size_t brk = s.rfind('[');
		std::string base = (brk != std::string::npos && s.ends_with(']')) ? s.substr(0, brk) : s;
		std::string sfx = (brk != std::string::npos && s.ends_with(']')) ? s.substr(brk) : "";
		auto it = net_alias_map_.find(base);
		if (it != net_alias_map_.end()) {
			return it->second + sfx;
		}
		return s;
	};

	// 1. Parse netnames
	if (mod_obj.contains("netnames") && mod_obj["netnames"].is_object()) {
		struct user_net_cand {
			std::string name;
			std::string file;
			std::string clean_src;
			std::vector<int> bits;
		};
		std::vector<user_net_cand> user_nets;
		std::map<std::vector<int>, std::vector<size_t>> by_bits;

		// Pass 1: true user-defined RTL nets (hide_name == 0, not _SB_ or cells_map.v)
		for (const auto &[net_name, net_obj] : mod_obj["netnames"].items()) {
			if (net_obj.value("hide_name", 0) == 0 && net_obj.contains("bits") && net_obj["bits"].is_array()) {
				std::string raw_src;
				if (net_obj.contains("attributes") && net_obj["attributes"].is_object()) {
					raw_src = net_obj["attributes"].value("src", "");
				}
				if (net_name.find("_SB_") != std::string::npos || net_name.find("$SB_") != std::string::npos ||
				    net_name.find("$sb_") != std::string::npos || net_name.find("$func$") != std::string::npos ||
				    yosys_netlist_reader::is_library_source(raw_src)) {
					continue;
				}
				std::string clean_src = format_src_loc(raw_src);
				size_t colon = clean_src.find(':');
				std::string nfile = (colon != std::string::npos) ? clean_src.substr(0, colon) : clean_src;

				std::vector<int> bvec;
				for (const auto &b : net_obj["bits"]) {
					bvec.push_back(b.is_number_integer() ? b.get<int>() : -1);
				}

				size_t idx = user_nets.size();
				user_nets.push_back({net_name, nfile, clean_src, bvec});
				if (!bvec.empty()) {
					by_bits[bvec].push_back(idx);
				}
			}
		}

		// For each equivalence class of user nets sharing identical bits, select the best canonical net
		for (const auto &[bvec, indices] : by_bits) {
			std::set<std::string> drv_files;
			for (int b : bvec) {
				auto it = bit_driver_file.find(b);
				if (it != bit_driver_file.end() && !it->second.empty()) {
					drv_files.insert(it->second);
				}
			}

			// Collect leaf names of nets declared in the driving module's file
			std::set<std::string> drv_leaf_names;
			for (size_t idx : indices) {
				const auto &un = user_nets[idx];
				if (!un.file.empty() && drv_files.contains(un.file)) {
					size_t dot = un.name.rfind('.');
					drv_leaf_names.insert(dot != std::string::npos ? un.name.substr(dot + 1) : un.name);
				}
			}

			auto score_cand = [&](const user_net_cand &un) {
				size_t dot = un.name.rfind('.');
				std::string leaf = (dot != std::string::npos) ? un.name.substr(dot + 1) : un.name;
				bool matches_drv = (!un.file.empty() && drv_files.contains(un.file)) || drv_leaf_names.contains(leaf);
				int drv_rank = matches_drv ? 0 : 1;
				int dot_count = static_cast<int>(std::count(un.name.begin(), un.name.end(), '.'));
				return std::make_tuple(drv_rank, dot_count, un.name);
			};

			size_t best_idx = indices.front();
			for (size_t idx : indices) {
				if (score_cand(user_nets[idx]) < score_cand(user_nets[best_idx])) {
					best_idx = idx;
				}
			}

			const auto &best_un = user_nets[best_idx];
			for (size_t idx : indices) {
				if (user_nets[idx].name != best_un.name) {
					net_alias_map_[user_nets[idx].name] = best_un.name;
				}
			}
		}

		// Populate bit_to_user_name_ and bit_to_net_name_ using canonical user nets
		for (const auto &un : user_nets) {
			std::string canon_base = net_alias_map_.contains(un.name) ? net_alias_map_[un.name] : un.name;
			for (size_t i = 0; i < un.bits.size(); ++i) {
				int bit_id = un.bits[i];
				if (bit_id > 0) {
					std::string bit_lbl = (un.bits.size() > 1) ? std::format("{}[{}]", canon_base, i) : canon_base;
					if (!bit_to_user_name_.contains(bit_id)) {
						bit_to_user_name_[bit_id] = bit_lbl;
					} else {
						int cur_dots = static_cast<int>(std::count(bit_to_user_name_[bit_id].begin(), bit_to_user_name_[bit_id].end(), '.'));
						int new_dots = static_cast<int>(std::count(bit_lbl.begin(), bit_lbl.end(), '.'));
						if (new_dots < cur_dots) {
							bit_to_user_name_[bit_id] = bit_lbl;
						}
					}
					bit_to_net_name_[bit_id] = bit_to_user_name_[bit_id];
					if (!un.clean_src.empty() && !bit_to_src_loc_.contains(bit_id)) {
						bit_to_src_loc_[bit_id] = un.clean_src;
					}
				}
			}
		}

		// Pass 2: internal / dressed / techmapped nets
		for (const auto &[net_name, net_obj] : mod_obj["netnames"].items()) {
			if (net_obj.contains("bits") && net_obj["bits"].is_array()) {
				const auto &bits = net_obj["bits"];
				std::string raw_src;
				if (net_obj.contains("attributes") && net_obj["attributes"].is_object()) {
					raw_src = net_obj["attributes"].value("src", "");
				}
				// Skip cells_map.v multi-bit LUT input vectors (A[3:0]), as their bits are unrelated LUT inputs
				if (bits.size() > 1 && raw_src.find("cells_map.v") != std::string::npos) {
					continue;
				}
				std::string clean_n = net_name;
				if (clean_n.starts_with("$abc$")) {
					size_t p = clean_n.find('$', 5);
					if (p != std::string::npos && p + 1 < clean_n.size()) {
						clean_n = clean_n.substr(p + 1);
					}
				}
				if (raw_src.empty()) {
					size_t sv_pos = net_name.find(".sv:");
					if (sv_pos == std::string::npos) {
						sv_pos = net_name.find(".v:");
					}
					if (sv_pos != std::string::npos) {
						size_t start_p = net_name.rfind('$', sv_pos);
						if (start_p == std::string::npos) {
							start_p = 0;
						} else {
							start_p++;
						}
						size_t end_p = net_name.find('$', sv_pos);
						if (end_p == std::string::npos) {
							end_p = net_name.size();
						}
						raw_src = net_name.substr(start_p, end_p - start_p);
					}
				}
				std::string clean_src = format_src_loc(raw_src);
				bool is_sb_net = (clean_n.find("_SB_") != std::string::npos || clean_n.find("$SB_") != std::string::npos);
				for (size_t i = 0; i < bits.size(); ++i) {
					if (bits[i].is_number_integer()) {
						int bit_id = bits[i].get<int>();
						if (bit_id > 0) {
							std::string bit_lbl = (bits.size() > 1 && !is_sb_net) ? std::format("{}[{}]", clean_n, i) : clean_n;
							std::string norm_lbl = resolve_alias(nextpnr_timing_analyzer::normalize_net_name(bit_lbl));
							if (!bit_to_net_name_.contains(bit_id)) {
								bit_to_net_name_[bit_id] = norm_lbl;
							}
							if (!clean_src.empty() && !bit_to_src_loc_.contains(bit_id)) {
								bit_to_src_loc_[bit_id] = clean_src;
							}
						}
					}
				}
			}
		}
	}

	// 2. Parse primary module ports
	if (mod_obj.contains("ports") && mod_obj["ports"].is_object()) {
		for (const auto &[port_name, port_obj] : mod_obj["ports"].items()) {
			std::string dir = port_obj.value("direction", "input");
			std::vector<int> bits;
			if (port_obj.contains("bits") && port_obj["bits"].is_array()) {
				for (const auto &b : port_obj["bits"]) {
					if (b.is_number_integer()) {
						bits.push_back(b.get<int>());
					} else {
						bits.push_back(-1); // Constant
					}
				}
			}

			port_timing_info pinfo;
			pinfo.name = port_name;
			pinfo.direction = dir;
			pinfo.bit_width = bits.empty() ? 1 : bits.size();
			pinfo.bit_ids = bits;

			if (dir == "input") {
				input_ports_.push_back(pinfo);
				for (size_t i = 0; i < bits.size(); ++i) {
					int bit_id = bits[i];
					if (bit_id > 0) {
						bit_driver drv;
						drv.type = bit_driver::driver_type::primary_input;
						drv.name = port_name;
						drv.pin_name = (bits.size() > 1) ? std::format("{}[{}]", port_name, i) : port_name;
						drv.src = bit_to_src_loc_.contains(bit_id) ? bit_to_src_loc_[bit_id] : "";
						bit_drivers_[bit_id] = std::move(drv);
					}
				}
			} else if (dir == "output") {
				output_ports_.push_back(pinfo);
				for (int bit_id : bits) {
					if (bit_id > 0) {
						bit_output_port_loads_[bit_id].push_back(port_name);
					}
				}
			}
		}
	}

	// 3. Parse cells
	if (mod_obj.contains("cells") && mod_obj["cells"].is_object()) {
		for (const auto &[cell_name, cell_obj] : mod_obj["cells"].items()) {
			internal_cell c;
			c.name = cell_name;
			c.type = cell_obj.value("type", "");
			c.is_sequential = is_sequential_cell_type(c.type);

			if (cell_obj.contains("attributes") && cell_obj["attributes"].is_object()) {
				c.src_raw = cell_obj["attributes"].value("src", "");
			}

			std::map<std::string, std::string> port_dirs;
			if (cell_obj.contains("port_directions") && cell_obj["port_directions"].is_object()) {
				for (const auto &[pname, pdir] : cell_obj["port_directions"].items()) {
					if (pdir.is_string()) {
						port_dirs[pname] = pdir.get<std::string>();
					}
				}
			}

			if (cell_obj.contains("connections") && cell_obj["connections"].is_object()) {
				for (const auto &[pname, conn_arr] : cell_obj["connections"].items()) {
					if (!conn_arr.is_array()) {
						continue;
					}
					std::vector<int> con_bits;
					for (const auto &b : conn_arr) {
						if (b.is_number_integer()) {
							con_bits.push_back(b.get<int>());
						} else {
							con_bits.push_back(-1);
						}
					}

					auto it_pdir = port_dirs.find(pname);
					std::string pdir = (it_pdir != port_dirs.end()) ? it_pdir->second : "";
					if (pdir.empty()) {
						// Infer direction by pin name conventions
						if (pname == "Q" || pname == "q" || pname == "Y" || pname == "y" || pname == "O" ||
						    pname == "CO" || pname == "COUT") {
							pdir = "output";
						} else {
							pdir = "input";
						}
					}

					if (pdir == "output") {
						c.output_conns[pname] = con_bits;
						for (int b : con_bits) {
							if (b > 0) {
								c.all_output_bits.push_back(b);
							}
						}
					} else {
						c.input_conns[pname] = con_bits;
						for (int b : con_bits) {
							if (b > 0) {
								c.all_input_bits.push_back(b);
							}
						}
					}
				}
			}

			// If sequential cell, resolve human register name and declaration line
			if (c.is_sequential) {
				c.register_src = format_src_loc(c.src_raw);
				if (corr_tables.dff_to_reg_name.contains(c.name)) {
					c.register_name = corr_tables.dff_to_reg_name.at(c.name);
				}
				if (c.register_name.empty()) {
					for (const auto &[pname, con_bits] : c.output_conns) {
						if (is_sequential_source_pin(c.type, pname)) {
							for (int b : con_bits) {
								if (b > 0 && bit_to_user_name_.contains(b)) {
									c.register_name = bit_to_user_name_[b];
									if (c.register_src.empty() && bit_to_src_loc_.contains(b)) {
										c.register_src = bit_to_src_loc_[b];
									}
									break;
								}
							}
							if (!c.register_name.empty()) {
								break;
							}
						}
					}
				}
				if (c.register_name.empty()) {
					std::string inferred = yosys_netlist_reader::infer_register_from_src(c.src_raw, c.name, netlist_dir_);
					if (!inferred.empty()) {
						c.register_name = inferred;
					}
				}
				if (c.register_name.empty()) {
					for (const auto &[pname, con_bits] : c.output_conns) {
						for (int b : con_bits) {
							if (b > 0 && bit_to_net_name_.contains(b)) {
								const auto &n = bit_to_net_name_[b];
								if (!n.starts_with("$") && !n.starts_with("new_n")) {
									c.register_name = n;
									if (c.register_src.empty() && bit_to_src_loc_.contains(b)) {
										c.register_src = bit_to_src_loc_[b];
									}
									break;
								}
							}
						}
						if (!c.register_name.empty()) {
							break;
						}
					}
				}
				if (c.register_name.empty()) {
					c.register_name = c.name;
				}
				c.register_name = resolve_alias(nextpnr_timing_analyzer::normalize_net_name(c.register_name));
				for (const auto &[pname, con_bits] : c.output_conns) {
					if (is_sequential_source_pin(c.type, pname)) {
						for (int b : con_bits) {
							if (b > 0) {
								if (!bit_to_user_name_.contains(b)) {
									bit_to_user_name_[b] = c.register_name;
								}
								bit_to_net_name_[b] = c.register_name;
							}
						}
					}
				}
			} else {
				for (const auto &[pname, con_bits] : c.output_conns) {
					for (int b : con_bits) {
						if (b > 0 && !bit_to_net_name_.contains(b)) {
							bit_to_net_name_[b] = resolve_alias(nextpnr_timing_analyzer::normalize_net_name(c.name));
						}
					}
				}
			}
			size_t cell_idx = cells_.size();
			cells_.push_back(std::move(c));

			const auto &stored_cell = cells_.back();
			area_summary_.total_cells++;
			if (is_ram_cell_type(stored_cell.type)) {
				area_summary_.ram_count++;
			} else if (is_dsp_cell_type(stored_cell.type)) {
				area_summary_.dsp_count++;
			} else if (stored_cell.is_sequential) {
				area_summary_.ff_count++;
			} else if (is_carry_cell_type(stored_cell.type)) {
				area_summary_.carry_count++;
			} else if (is_lut_cell_type(stored_cell.type)) {
				area_summary_.lut_count++;
			} else {
				area_summary_.other_comb_count++;
			}
			// Register output drivers for each bit driven by this cell
			for (const auto &[pname, con_bits] : stored_cell.output_conns) {
				for (size_t pin_idx = 0; pin_idx < con_bits.size(); ++pin_idx) {
					int bit_id = con_bits[pin_idx];
					if (bit_id > 0) {
						bit_driver drv;
						drv.pin_name = pname;
						drv.cell_idx = cell_idx;
						if (stored_cell.is_sequential) {
							if (is_sequential_source_pin(stored_cell.type, pname)) {
								drv.type = bit_driver::driver_type::cell_q;
								drv.name = stored_cell.register_name.empty() ? stored_cell.name : stored_cell.register_name;
								drv.src = stored_cell.register_src.empty() ? format_src_loc(stored_cell.src_raw) : stored_cell.register_src;
							} else {
								drv.type = bit_driver::driver_type::cell_comb;
								drv.name = stored_cell.name;
								drv.src = format_src_loc(stored_cell.src_raw);
							}
						} else {
							drv.type = bit_driver::driver_type::cell_comb;
							drv.name = stored_cell.name;
							drv.src = format_src_loc(stored_cell.src_raw);
						}
						bit_drivers_[bit_id] = std::move(drv);
					}
				}
			}

			// Register loads for each bit consumed by this cell
			for (const auto &[pname, con_bits] : stored_cell.input_conns) {
				for (size_t pin_idx = 0; pin_idx < con_bits.size(); ++pin_idx) {
					int bit_id = con_bits[pin_idx];
					if (bit_id > 0) {
						cell_pin_ref ref;
						ref.cell_idx = cell_idx;
						ref.port_name = pname;
						ref.pin_idx = pin_idx;
						bit_loads_[bit_id].push_back(std::move(ref));
					}
				}
			}
		}
	}
}

netlist_graph_analyzer::downstream_cache_entry netlist_graph_analyzer::compute_downstream(int bit_id)
{
	if (bit_id <= 0) {
		return {};
	}

	auto it = memo_downstream_.find(bit_id);
	if (it != memo_downstream_.end() && it->second.computed) {
		return it->second;
	}

	if (recursion_stack_.contains(bit_id)) {
		// Combinational loop detected; break cycle gracefully
		downstream_cache_entry loop_res;
		loop_res.computed = true;
		return loop_res;
	}

	recursion_stack_.insert(bit_id);

	downstream_cache_entry res;
	res.computed = true;

	// Check direct output port loads
	auto out_it = bit_output_port_loads_.find(bit_id);
	if (out_it != bit_output_port_loads_.end()) {
		for (const auto &out_port : out_it->second) {
			if (0 > res.worst_out.depth) {
				res.worst_out.depth = 0;
				res.worst_out.endpoint_name = out_port;
				res.worst_out.end_kind = endpoint_kind::output_port;
			}
		}
	}

	// Check cell pin loads
	auto load_it = bit_loads_.find(bit_id);
	if (load_it != bit_loads_.end()) {
		for (const auto &ref : load_it->second) {
			if (ref.cell_idx >= cells_.size()) {
				continue;
			}
			const auto &c = cells_[ref.cell_idx];

			if (c.is_sequential) {
				if (is_clock_pin(c.type, ref.port_name)) {
					res.reaches_clock = true;
				} else if (is_sequential_sink_pin(c.type, ref.port_name)) {
					// Sequential data/enable/reset sink reached
					if (0 > res.worst_reg.depth) {
						res.worst_reg.depth = 0;
						std::string ep_reg = c.register_name.empty() ? std::format("{}.{}", c.name, ref.port_name) : c.register_name;
						res.worst_reg.endpoint_name = nextpnr_timing_analyzer::normalize_net_name(ep_reg);
						res.worst_reg.end_kind = endpoint_kind::register_cell;
						res.worst_reg.end_src = c.register_src.empty() ? format_src_loc(c.src_raw) : c.register_src;
					}
				}
			} else {
				// Combinational cell: propagate forward through all output bits of c
				path_hop hop;
				hop.cell_name = "";
				hop.cell_type = (c.type == "$lut") ? "LUT" : c.type;

				std::set<std::string> hint_set;
				for (int in_b : c.all_input_bits) {
					if (in_b > 0 && bit_to_user_name_.contains(in_b)) {
						hint_set.insert(bit_to_user_name_[in_b]);
					}
				}
				if (!hint_set.empty()) {
					std::vector<std::string> hint_vec(hint_set.begin(), hint_set.end());
					hop.input_hints = join_strings(hint_vec, ", ");
				}

				for (int out_bit : c.all_output_bits) {
					if (out_bit <= 0) {
						continue;
					}
					hop.net_name = bit_to_net_name_.contains(out_bit) ? bit_to_net_name_[out_bit] : std::format("wire_{}", out_bit);
					if (bit_to_src_loc_.contains(out_bit)) {
						hop.src_location = bit_to_src_loc_[out_bit];
					} else {
						hop.src_location = format_src_loc(c.src_raw);
						if (hop.src_location.empty()) {
							for (int in_b : c.all_input_bits) {
								if (in_b > 0 && bit_to_src_loc_.contains(in_b)) {
									hop.src_location = bit_to_src_loc_[in_b];
									break;
								}
							}
						}
					}

					auto next_down = compute_downstream(out_bit);
					if (next_down.reaches_clock) {
						res.reaches_clock = true;
					}

					if (next_down.worst_reg.depth >= 0) {
						int new_depth = next_down.worst_reg.depth + 1;
						if (new_depth > res.worst_reg.depth) {
							res.worst_reg.depth = new_depth;
							res.worst_reg.endpoint_name = next_down.worst_reg.endpoint_name;
							res.worst_reg.end_kind = next_down.worst_reg.end_kind;
							res.worst_reg.end_src = next_down.worst_reg.end_src;
							res.worst_reg.hops = next_down.worst_reg.hops;
							res.worst_reg.hops.insert(res.worst_reg.hops.begin(), hop);
						}
					}

					if (next_down.worst_out.depth >= 0) {
						int new_depth = next_down.worst_out.depth + 1;
						if (new_depth > res.worst_out.depth) {
							res.worst_out.depth = new_depth;
							res.worst_out.endpoint_name = next_down.worst_out.endpoint_name;
							res.worst_out.end_kind = next_down.worst_out.end_kind;
							res.worst_out.end_src = next_down.worst_out.end_src;
							res.worst_out.hops = next_down.worst_out.hops;
							res.worst_out.hops.insert(res.worst_out.hops.begin(), hop);
						}
					}
				}
			}
		}
	}

	recursion_stack_.erase(bit_id);
	memo_downstream_[bit_id] = res;
	return res;
}

netlist_graph_analyzer::upstream_cache_entry netlist_graph_analyzer::compute_upstream(int bit_id)
{
	if (bit_id <= 0) {
		return {};
	}

	auto it = memo_upstream_.find(bit_id);
	if (it != memo_upstream_.end() && it->second.computed) {
		return it->second;
	}

	if (upstream_recursion_stack_.contains(bit_id)) {
		upstream_cache_entry loop_res;
		loop_res.computed = true;
		return loop_res;
	}

	upstream_recursion_stack_.insert(bit_id);

	upstream_cache_entry res;
	res.computed = true;

	auto it_drv = bit_drivers_.find(bit_id);
	if (it_drv != bit_drivers_.end()) {
		const auto &drv = it_drv->second;
		if (drv.type == bit_driver::driver_type::primary_input) {
			res.worst_in.depth = 0;
			res.worst_in.startpoint_name = drv.name;
			res.worst_in.start_kind = endpoint_kind::input_port;
		} else if (drv.type == bit_driver::driver_type::cell_q) {
			res.worst_reg.depth = 0;
			res.worst_reg.startpoint_name = drv.name;
			res.worst_reg.start_kind = endpoint_kind::register_cell;
			res.worst_reg.start_src = drv.src;
		} else if (drv.type == bit_driver::driver_type::cell_comb) {
			if (drv.cell_idx < cells_.size()) {
				const auto &c = cells_[drv.cell_idx];
				path_hop hop;
				hop.cell_name = "";
				hop.cell_type = (c.type == "$lut") ? "LUT" : c.type;
				hop.net_name = bit_to_net_name_.contains(bit_id) ? bit_to_net_name_[bit_id] : std::format("wire_{}", bit_id);
				if (bit_to_src_loc_.contains(bit_id)) {
					hop.src_location = bit_to_src_loc_[bit_id];
				} else {
					hop.src_location = format_src_loc(c.src_raw);
					if (hop.src_location.empty()) {
						for (int in_b : c.all_input_bits) {
							if (in_b > 0 && bit_to_src_loc_.contains(in_b)) {
								hop.src_location = bit_to_src_loc_[in_b];
								break;
							}
						}
					}
				}
				std::set<std::string> hint_set;
				for (int in_b : c.all_input_bits) {
					if (in_b > 0 && bit_to_user_name_.contains(in_b)) {
						hint_set.insert(bit_to_user_name_[in_b]);
					}
				}
				if (!hint_set.empty()) {
					std::vector<std::string> hint_vec(hint_set.begin(), hint_set.end());
					hop.input_hints = join_strings(hint_vec, ", ");
				}

				for (int in_bit : c.all_input_bits) {
					if (in_bit <= 0) {
						continue;
					}
					auto prev_up = compute_upstream(in_bit);
					if (prev_up.worst_reg.depth >= 0) {
						int new_depth = prev_up.worst_reg.depth + 1;
						if (new_depth > res.worst_reg.depth) {
							res.worst_reg.depth = new_depth;
							res.worst_reg.startpoint_name = prev_up.worst_reg.startpoint_name;
							res.worst_reg.start_kind = prev_up.worst_reg.start_kind;
							res.worst_reg.start_src = prev_up.worst_reg.start_src;
							res.worst_reg.hops = prev_up.worst_reg.hops;
							res.worst_reg.hops.push_back(hop);
						}
					}
					if (prev_up.worst_in.depth >= 0) {
						int new_depth = prev_up.worst_in.depth + 1;
						if (new_depth > res.worst_in.depth) {
							res.worst_in.depth = new_depth;
							res.worst_in.startpoint_name = prev_up.worst_in.startpoint_name;
							res.worst_in.start_kind = prev_up.worst_in.start_kind;
							res.worst_in.start_src = prev_up.worst_in.start_src;
							res.worst_in.hops = prev_up.worst_in.hops;
							res.worst_in.hops.push_back(hop);
						}
					}
				}
			}
		}
	}

	upstream_recursion_stack_.erase(bit_id);
	memo_upstream_[bit_id] = res;
	return res;
}

void netlist_graph_analyzer::analyze_paths()
{
	// 1. Analyze primary input ports
	for (auto &pin : input_ports_) {
		pin.layers = -1;
		pin.endpoint = endpoint_kind::unconnected;
		pin.endpoint_desc = "Unconnected";

		// Search across all bits of this input port
		int worst_reg_depth = -1;
		std::string reg_sink_name;
		std::string reg_sink_src;
		std::string reg_start_name;
		std::string reg_start_src;
		std::vector<path_hop> worst_reg_hops;

		int worst_out_depth = -1;
		std::string out_sink_name;
		std::string out_start_name;
		std::string out_start_src;
		std::vector<path_hop> worst_out_hops;

		bool connects_to_clock = false;

		for (const auto &[bit_id, drv] : bit_drivers_) {
			if (drv.type == bit_driver::driver_type::primary_input && drv.name == pin.name) {
				auto down = compute_downstream(bit_id);
				if (down.reaches_clock) {
					connects_to_clock = true;
				}
				if (down.worst_reg.depth > worst_reg_depth) {
					worst_reg_depth = down.worst_reg.depth;
					reg_sink_name = down.worst_reg.endpoint_name;
					reg_sink_src = down.worst_reg.end_src;
					reg_start_name = drv.pin_name.empty() ? pin.name : drv.pin_name;
					reg_start_src = drv.src;
					worst_reg_hops = down.worst_reg.hops;
				}
				if (down.worst_out.depth > worst_out_depth) {
					worst_out_depth = down.worst_out.depth;
					out_sink_name = down.worst_out.endpoint_name;
					out_start_name = drv.pin_name.empty() ? pin.name : drv.pin_name;
					out_start_src = drv.src;
					worst_out_hops = down.worst_out.hops;
				}
			}
		}

		if (worst_reg_depth >= 0) {
			pin.layers = worst_reg_depth;
			pin.endpoint = endpoint_kind::register_cell;
			pin.endpoint_desc = "Register";
			pin.bound_signal_or_cell = reg_sink_name;

			timing_path tp;
			tp.category = path_category::in_to_reg;
			tp.depth = worst_reg_depth;
			tp.startpoint = reg_start_name;
			tp.start_kind = endpoint_kind::input_port;
			tp.start_src = reg_start_src;
			tp.endpoint = reg_sink_name;
			tp.end_kind = endpoint_kind::register_cell;
			tp.end_src = reg_sink_src;
			tp.hops = worst_reg_hops;
			all_in_to_reg_paths_.push_back(std::move(tp));
		} else if (worst_out_depth >= 0) {
			pin.layers = worst_out_depth;
			pin.endpoint = endpoint_kind::output_port;
			pin.endpoint_desc = "Output";
			pin.bound_signal_or_cell = out_sink_name;
		} else if (connects_to_clock) {
			pin.layers = -1;
			pin.endpoint = endpoint_kind::clock;
			pin.endpoint_desc = "Clock";
		}

		// Always record input to output path if one exists
		if (worst_out_depth >= 0) {
			timing_path tp;
			tp.category = path_category::in_to_out;
			tp.depth = worst_out_depth;
			tp.startpoint = out_start_name;
			tp.start_kind = endpoint_kind::input_port;
			tp.start_src = out_start_src;
			tp.endpoint = out_sink_name;
			tp.end_kind = endpoint_kind::output_port;
			tp.hops = worst_out_hops;
			all_in_to_out_paths_.push_back(std::move(tp));
		}
	}

	// 2. Analyze register Q outputs (Reg -> Reg and Reg -> Out)
	for (size_t c_idx = 0; c_idx < cells_.size(); ++c_idx) {
		const auto &c = cells_[c_idx];
		if (!c.is_sequential) {
			continue;
		}

		for (const auto &[pname, con_bits] : c.output_conns) {
			if (!is_sequential_source_pin(c.type, pname)) {
				continue;
			}

			for (size_t pin_idx = 0; pin_idx < con_bits.size(); ++pin_idx) {
				int q_bit = con_bits[pin_idx];
				if (q_bit <= 0) {
					continue;
				}

				auto down = compute_downstream(q_bit);
				std::string raw_reg_name = c.register_name.empty() ? std::format("{}.{}[{}]", c.name, pname, pin_idx) : c.register_name;
				std::string reg_name = nextpnr_timing_analyzer::normalize_net_name(raw_reg_name);
				std::string reg_src = c.register_src.empty() ? format_src_loc(c.src_raw) : c.register_src;

				if (down.worst_reg.depth >= 0) {
					timing_path tp;
					tp.category = path_category::reg_to_reg;
					tp.depth = down.worst_reg.depth;
					tp.startpoint = reg_name;
					tp.start_kind = endpoint_kind::register_cell;
					tp.start_src = reg_src;
					tp.endpoint = down.worst_reg.endpoint_name;
					tp.end_kind = endpoint_kind::register_cell;
					tp.end_src = down.worst_reg.end_src;
					tp.hops = down.worst_reg.hops;

					if (tp.depth > max_reg_to_reg_depth_) {
						max_reg_to_reg_depth_ = tp.depth;
					}
					all_reg_to_reg_paths_.push_back(std::move(tp));
				}
			}
		}
	}

	// 3. Analyze primary output ports using upstream trace
	for (auto &pout : output_ports_) {
		pout.layers = -1;
		pout.endpoint = endpoint_kind::unconnected;
		pout.endpoint_desc = "Unconnected";

		int worst_depth_reg = -1;
		std::string reg_src_name;
		std::string reg_src_src;
		std::vector<path_hop> reg_hops;

		int worst_depth_in = -1;
		std::string in_src_name;
		std::string in_src_src;
		std::vector<path_hop> in_hops;

		for (int bit_id : pout.bit_ids) {
			if (bit_id <= 0) {
				continue;
			}
			auto up = compute_upstream(bit_id);
			if (up.worst_reg.depth > worst_depth_reg) {
				worst_depth_reg = up.worst_reg.depth;
				reg_src_name = up.worst_reg.startpoint_name;
				reg_src_src = up.worst_reg.start_src;
				reg_hops = up.worst_reg.hops;
			}
			if (up.worst_in.depth > worst_depth_in) {
				worst_depth_in = up.worst_in.depth;
				in_src_name = up.worst_in.startpoint_name;
				in_src_src = up.worst_in.start_src;
				in_hops = up.worst_in.hops;
			}
		}

		if (worst_depth_reg >= 0) {
			pout.layers = worst_depth_reg;
			pout.endpoint = endpoint_kind::register_cell;
			pout.endpoint_desc = "Register";
			pout.bound_signal_or_cell = reg_src_name;

			timing_path tp;
			tp.category = path_category::reg_to_out;
			tp.depth = worst_depth_reg;
			tp.startpoint = reg_src_name;
			tp.start_kind = endpoint_kind::register_cell;
			tp.start_src = reg_src_src;
			tp.endpoint = pout.name;
			tp.end_kind = endpoint_kind::output_port;
			tp.hops = reg_hops;
			all_reg_to_out_paths_.push_back(std::move(tp));
		} else if (worst_depth_in >= 0) {
			pout.layers = worst_depth_in;
			pout.endpoint = endpoint_kind::input_port;
			pout.endpoint_desc = "Input";
			pout.bound_signal_or_cell = in_src_name;

			timing_path tp;
			tp.category = path_category::in_to_out;
			tp.depth = worst_depth_in;
			tp.startpoint = in_src_name;
			tp.start_kind = endpoint_kind::input_port;
			tp.start_src = in_src_src;
			tp.endpoint = pout.name;
			tp.end_kind = endpoint_kind::output_port;
			tp.hops = in_hops;
			all_in_to_out_paths_.push_back(std::move(tp));
		} else {
			bool is_floating = false;
			for (int bit_id : pout.bit_ids) {
				if (bit_id > 0 && !bit_drivers_.contains(bit_id)) {
					is_floating = true;
					break;
				}
			}
			if (is_floating) {
				pout.layers = -1;
				pout.endpoint = endpoint_kind::floating;
				pout.endpoint_desc = "Floating";
			} else {
				pout.layers = 0;
				pout.endpoint = endpoint_kind::constant;
				pout.endpoint_desc = "Constant";
			}
		}
	}
}

std::vector<timing_path> netlist_graph_analyzer::get_worst_paths(std::optional<path_category> category, size_t top_k) const
{
	std::vector<timing_path> candidates;

	auto append_filtered = [&](const std::vector<timing_path> &paths) {
		for (const auto &p : paths) {
			if (!category.has_value() || p.category == category.value()) {
				candidates.push_back(p);
			}
		}
	};

	append_filtered(all_reg_to_reg_paths_);
	append_filtered(all_in_to_reg_paths_);
	append_filtered(all_reg_to_out_paths_);
	append_filtered(all_in_to_out_paths_);

	std::sort(candidates.begin(), candidates.end(), [](const timing_path &a, const timing_path &b) {
		if (a.depth != b.depth) {
			return a.depth > b.depth;
		}
		if (a.category != b.category) {
			return static_cast<int>(a.category) < static_cast<int>(b.category);
		}
		return a.startpoint < b.startpoint;
	});

	if (candidates.size() > top_k) {
		candidates.resize(top_k);
	}

	// Detect and annotate shared bottlenecks among returned paths
	for (size_t i = 1; i < candidates.size(); ++i) {
		for (size_t j = 0; j < i; ++j) {
			if (candidates[i].endpoint == candidates[j].endpoint &&
			    candidates[i].depth == candidates[j].depth &&
			    !candidates[i].endpoint.empty()) {
				candidates[i].note = std::format("Shared bottleneck with Path #{} (converging on `{}`)",
				                                 j + 1, candidates[i].endpoint);
				break;
			}
		}
	}
	return candidates;
}

std::vector<bottleneck_group> netlist_graph_analyzer::get_worst_bottlenecks(std::optional<path_category> category, size_t top_k) const
{
	std::vector<timing_path> candidates;

	auto append_filtered = [&](const std::vector<timing_path> &paths) {
		for (const auto &p : paths) {
			if (!category.has_value() || p.category == category.value()) {
				candidates.push_back(p);
			}
		}
	};

	append_filtered(all_reg_to_reg_paths_);
	append_filtered(all_in_to_reg_paths_);
	append_filtered(all_reg_to_out_paths_);
	append_filtered(all_in_to_out_paths_);

	// Group candidates by endpoint
	std::map<std::string, std::vector<timing_path>> by_endpoint;
	for (auto &p : candidates) {
		if (p.endpoint.empty()) {
			continue;
		}
		by_endpoint[p.endpoint].push_back(std::move(p));
	}

	std::vector<bottleneck_group> groups;
	groups.reserve(by_endpoint.size());

	for (auto &[endpoint, paths] : by_endpoint) {
		if (paths.empty()) {
			continue;
		}

		size_t max_depth = 0;
		for (const auto &p : paths) {
			if (p.depth > max_depth) {
				max_depth = p.depth;
			}
		}

		bottleneck_group grp;
		grp.endpoint = endpoint;
		grp.end_kind = paths.front().end_kind;
		grp.end_src = paths.front().end_src;
		grp.depth = max_depth;

		std::vector<path_category> seen_cats;
		std::vector<source_signal_info> unique_sources;
		const timing_path *rep_path = nullptr;

		for (const auto &p : paths) {
			if (p.depth == max_depth) {
				if (!rep_path) {
					rep_path = &p;
				}
				if (std::find(seen_cats.begin(), seen_cats.end(), p.category) == seen_cats.end()) {
					seen_cats.push_back(p.category);
				}
				bool found_src = false;
				for (const auto &s : unique_sources) {
					if (s.name == p.startpoint) {
						found_src = true;
						break;
					}
				}
				if (!found_src && !p.startpoint.empty()) {
					unique_sources.push_back({p.startpoint, p.start_src, p.category});
				}
			}
		}

		if (rep_path) {
			grp.hops = rep_path->hops;
		}

		grp.categories = std::move(seen_cats);
		grp.sources = std::move(unique_sources);

		groups.push_back(std::move(grp));
	}

	// Sort groups: depth descending, then source count descending, then endpoint ascending
	std::sort(groups.begin(), groups.end(), [](const bottleneck_group &a, const bottleneck_group &b) {
		if (a.depth != b.depth) {
			return a.depth > b.depth;
		}
		if (a.sources.size() != b.sources.size()) {
			return a.sources.size() > b.sources.size();
		}
		return a.endpoint < b.endpoint;
	});

	if (groups.size() > top_k) {
		groups.resize(top_k);
	}

	return groups;
}

std::string netlist_graph_analyzer::compact_signal_names(std::span<const std::string> names)
{
	if (names.empty()) {
		return "";
	}

	struct entry {
		std::string base;
		std::vector<int> indices;
		bool is_scalar{false};
	};

	std::vector<entry> groups;

	for (const auto &name : names) {
		std::string norm_name = nextpnr_timing_analyzer::normalize_net_name(name);
		if (norm_name.empty()) {
			continue;
		}
		if (norm_name.starts_with('$') || norm_name.starts_with("wire_") ||
		    norm_name.starts_with("new_n") || norm_name.starts_with("SB_") ||
		    norm_name.starts_with("_SB_")) {
			continue;
		}

		size_t b_open = norm_name.find('[');
		size_t b_close = norm_name.rfind(']');
		int idx = -1;
		std::string base = norm_name;

		if (b_open != std::string::npos && b_close == norm_name.size() - 1 && b_close > b_open + 1) {
			std::string idx_str = norm_name.substr(b_open + 1, b_close - b_open - 1);
			bool all_digits = !idx_str.empty();
			for (char c : idx_str) {
				if (c < '0' || c > '9') {
					all_digits = false;
					break;
				}
			}
			if (all_digits) {
				idx = std::stoi(idx_str);
				base = norm_name.substr(0, b_open);
			}
		}

		auto it = std::find_if(groups.begin(), groups.end(), [&](const entry &e) {
			return e.base == base;
		});

		if (it == groups.end()) {
			entry e;
			e.base = base;
			if (idx >= 0) {
				e.indices.push_back(idx);
			} else {
				e.is_scalar = true;
			}
			groups.push_back(std::move(e));
		} else {
			if (idx >= 0) {
				it->indices.push_back(idx);
			} else {
				it->is_scalar = true;
			}
		}
	}

	std::string res;
	for (auto &grp : groups) {
		std::sort(grp.indices.rbegin(), grp.indices.rend());
		grp.indices.erase(std::unique(grp.indices.begin(), grp.indices.end()), grp.indices.end());

		if (grp.is_scalar && grp.indices.empty()) {
			if (!res.empty()) {
				res += ", ";
			}
			res += std::format("`{}`", grp.base);
		} else if (!grp.indices.empty()) {
			size_t n = grp.indices.size();
			size_t start_i = 0;
			while (start_i < n) {
				size_t end_i = start_i;
				while (end_i + 1 < n && grp.indices[end_i + 1] == grp.indices[end_i] - 1) {
					end_i++;
				}
				if (!res.empty()) {
					res += ", ";
				}
				if (start_i == end_i) {
					res += std::format("`{}[{}]`", grp.base, grp.indices[start_i]);
				} else {
					res += std::format("`{}[{}:{}]`", grp.base, grp.indices[start_i], grp.indices[end_i]);
				}
				start_i = end_i + 1;
			}
			if (grp.is_scalar) {
				if (!res.empty()) {
					res += ", ";
				}
				res += std::format("`{}`", grp.base);
			}
		}
	}
	return res;
}

std::string netlist_graph_analyzer::format_source_ranges(std::span<const source_signal_info> sources)
{
	if (sources.empty()) {
		return "";
	}

	struct group_info {
		std::string base;
		std::string src_location;
		std::vector<int> indices;
		bool is_scalar{false};
	};

	std::vector<group_info> groups;

	for (const auto &s : sources) {
		std::string norm_name = nextpnr_timing_analyzer::normalize_net_name(s.name);
		if (norm_name.empty()) {
			continue;
		}
		std::string norm_src = nextpnr_timing_analyzer::clean_display_location(s.src_location);

		size_t b_open = norm_name.find('[');
		size_t b_close = norm_name.rfind(']');
		int idx = -1;
		std::string base = norm_name;

		if (b_open != std::string::npos && b_close == norm_name.size() - 1 && b_close > b_open + 1) {
			std::string idx_str = norm_name.substr(b_open + 1, b_close - b_open - 1);
			bool all_digits = !idx_str.empty();
			for (char c : idx_str) {
				if (c < '0' || c > '9') {
					all_digits = false;
					break;
				}
			}
			if (all_digits) {
				idx = std::stoi(idx_str);
				base = norm_name.substr(0, b_open);
			}
		}

		auto it = std::find_if(groups.begin(), groups.end(), [&](const group_info &g) {
			return g.base == base && g.src_location == norm_src;
		});

		if (it == groups.end()) {
			group_info g;
			g.base = base;
			g.src_location = norm_src;
			if (idx >= 0) {
				g.indices.push_back(idx);
			} else {
				g.is_scalar = true;
			}
			groups.push_back(std::move(g));
		} else {
			if (idx >= 0) {
				it->indices.push_back(idx);
			} else {
				it->is_scalar = true;
			}
		}
	}

	std::string res;
	for (auto &grp : groups) {
		std::sort(grp.indices.rbegin(), grp.indices.rend());
		grp.indices.erase(std::unique(grp.indices.begin(), grp.indices.end()), grp.indices.end());

		std::string loc_str = grp.src_location.empty() ? "" : std::format(" (`{}`)", grp.src_location);

		if (grp.is_scalar && grp.indices.empty()) {
			if (!res.empty()) {
				res += ", ";
			}
			res += std::format("`{}`{}", grp.base, loc_str);
		} else if (!grp.indices.empty()) {
			size_t n = grp.indices.size();
			size_t start_i = 0;
			while (start_i < n) {
				size_t end_i = start_i;
				while (end_i + 1 < n && grp.indices[end_i + 1] == grp.indices[end_i] - 1) {
					end_i++;
				}
				if (!res.empty()) {
					res += ", ";
				}
				if (start_i == end_i) {
					res += std::format("`{}[{}]`{}", grp.base, grp.indices[start_i], loc_str);
				} else {
					res += std::format("`{}[{}:{}]`{}", grp.base, grp.indices[start_i], grp.indices[end_i], loc_str);
				}
				start_i = end_i + 1;
			}
			if (grp.is_scalar) {
				if (!res.empty()) {
					res += ", ";
				}
				res += std::format("`{}`{}", grp.base, loc_str);
			}
		}
	}
	return res;
}

std::string netlist_graph_analyzer::format_area_markdown(std::string_view target_mode) const
{
	std::string md = "\n## Area Summary\n\n";
	if (target_mode == "Generic Gates") {
		md += std::format("- **Comb Gates**: {} | **Flip-Flops**: {}",
		                  area_summary_.other_comb_count + area_summary_.lut_count,
		                  area_summary_.ff_count);
	} else {
		md += std::format("- **LUTs**: {} | **Flip-Flops**: {}",
		                  area_summary_.lut_count,
		                  area_summary_.ff_count);
		if (area_summary_.carry_count > 0 || target_mode == "iCE40" || target_mode == "ECP5" || target_mode == "XC7") {
			md += std::format(" | **Carry**: {}", area_summary_.carry_count);
		}
		if (area_summary_.other_comb_count > 0) {
			md += std::format(" | **Other Comb**: {}", area_summary_.other_comb_count);
		}
	}
	if (area_summary_.ram_count > 0) {
		md += std::format(" | **RAM**: {}", area_summary_.ram_count);
	}
	if (area_summary_.dsp_count > 0) {
		md += std::format(" | **DSP**: {}", area_summary_.dsp_count);
	}
	md += std::format(" | **Total Cells**: {}\n", area_summary_.total_cells);
	md += "_Note: Area is for this module only; cross-module optimizations may reduce final area._\n";
	return md;
}

std::string netlist_graph_analyzer::generate_timing_markdown(std::string_view target_mode, bool include_area) const
{
	std::string md;
	md += std::format("# Timing: `{}`\n\n", module_name_);
	md += std::format("Target: {}\n", target_mode);
	md += std::format("Max Internal Reg -> Reg Depth: {}\n\n", max_reg_to_reg_depth_);

	md += "## Inputs\n\n";
	md += "| Name | Width | Layers to | Sinks to |\n";
	md += "| :--- | :---: | :---: | :--- |\n";
	for (const auto &inp : input_ports_) {
		std::string layers_str = (inp.layers < 0) ? "-" : std::to_string(inp.layers);
		md += std::format("| `{}` | {} | {} | {} |\n", inp.name, inp.bit_width, layers_str, inp.endpoint_desc);
	}
	md += "\n";

	md += "## Outputs\n\n";
	md += "| Name | Width | Layers from | Driven from |\n";
	md += "| :--- | :---: | :---: | :--- |\n";
	for (const auto &outp : output_ports_) {
		std::string layers_str = (outp.layers < 0) ? "-" : std::to_string(outp.layers);
		md += std::format("| `{}` | {} | {} | {} |\n", outp.name, outp.bit_width, layers_str, outp.endpoint_desc);
	}

	if (include_area) {
		md += format_area_markdown(target_mode);
	}

	return md;
}

std::string netlist_graph_analyzer::format_port_timing_tag(const port_timing_info &port, int port_depth_goal)
{
	int layers = std::max(0, port.layers);
	// When port_depth_goal > 0:
	//   layers == 0           -> "0 -> Reg" / "0 <- Reg" (registered boundary, zero jitter)
	//   1 <= layers <= goal   -> "comb -> Reg" / "comb <- Reg" (within budget, zero jitter)
	//   layers > goal         -> "N -> Reg!" / "N <- Reg!" (exact depth alarm)
	const bool bucket_comb = (port_depth_goal > 0 && layers > 0 && layers <= port_depth_goal);
	const bool over_goal = (port_depth_goal > 0 && layers > port_depth_goal);
	const std::string_view bang = over_goal ? "!" : "";

	if (port.direction == "input") {
		switch (port.endpoint) {
		case endpoint_kind::clock:
			return "clock";
		case endpoint_kind::register_cell:
			return bucket_comb ? "comb -> Reg" : std::format("{} -> Reg{}", layers, bang);
		case endpoint_kind::output_port:
			return bucket_comb ? "comb -> Out" : std::format("{} -> Out (comb){}", layers, bang);
		case endpoint_kind::unconnected:
		case endpoint_kind::floating:
			return "unused";
		default:
			if (port.layers < 0) return "unused";
			return bucket_comb ? std::format("comb -> {}", port.endpoint_desc)
			                   : std::format("{} -> {}{}", layers, port.endpoint_desc, bang);
		}
	} else {
		switch (port.endpoint) {
		case endpoint_kind::register_cell:
			return bucket_comb ? "comb <- Reg" : std::format("{} <- Reg{}", layers, bang);
		case endpoint_kind::input_port:
			return bucket_comb ? "comb <- In" : std::format("{} <- In (comb){}", layers, bang);
		case endpoint_kind::constant:
			return "const";
		case endpoint_kind::floating:
			return "FLOATING";
		case endpoint_kind::unconnected:
			return "unused";
		default:
			if (port.layers < 0) return "unused";
			return bucket_comb ? std::format("comb <- {}", port.endpoint_desc)
			                   : std::format("{} <- {}{}", layers, port.endpoint_desc, bang);
		}
	}
}

std::optional<port_timing_change> netlist_graph_analyzer::classify_port_timing_change(
    std::string_view module_name,
    std::string_view port_name,
    std::string_view old_tag,
    std::string_view new_tag,
    int port_depth_goal,
    int new_layers)
{
	auto trim_sv = [](std::string_view sv) -> std::string_view {
		while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
		while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
		return sv;
	};

	std::string_view otag = trim_sv(old_tag);
	std::string_view ntag = trim_sv(new_tag);
	if (otag.empty() || ntag.empty() || otag == ntag) {
		return std::nullopt;
	}

	enum class timing_tier : uint8_t {
		other,
		zero,
		in_spec,
		over_spec,
	};

	auto parse_tier = [port_depth_goal](std::string_view tag) -> std::pair<timing_tier, int> {
		if (tag == "clock" || tag == "const" || tag == "unused") {
			return {timing_tier::other, -1};
		}
		if (tag == "FLOATING") {
			return {timing_tier::over_spec, 999999};
		}
		if (tag.starts_with("comb") && (tag.size() == 4 || tag[4] == ' ')) {
			return {timing_tier::in_spec, -1};
		}
		if (!tag.empty() && tag[0] >= '0' && tag[0] <= '9') {
			int val = 0;
			size_t i = 0;
			while (i < tag.size() && tag[i] >= '0' && tag[i] <= '9') {
				if (val < 100000) {
					val = val * 10 + (tag[i] - '0');
				}
				++i;
			}
			if (val == 0) {
				return {timing_tier::zero, 0};
			}
			const bool has_bang = (tag.find('!') != std::string_view::npos);
			if (has_bang || (port_depth_goal > 0 && val > port_depth_goal)) {
				return {timing_tier::over_spec, val};
			}
			return {timing_tier::in_spec, val};
		}
		return {timing_tier::other, -1};
	};

	const auto [old_tier, old_depth] = parse_tier(otag);
	const auto [new_tier, new_depth] = parse_tier(ntag);

	std::optional<port_timing_change_kind> kind;
	if (new_tier == timing_tier::over_spec && old_tier != timing_tier::over_spec) {
		kind = port_timing_change_kind::regressed_over_spec;
	} else if (old_tier == timing_tier::over_spec && new_tier == timing_tier::over_spec &&
	           old_depth >= 0 && new_depth > old_depth) {
		kind = port_timing_change_kind::regressed_over_spec;
	} else if (old_tier == timing_tier::zero && new_tier == timing_tier::in_spec) {
		kind = port_timing_change_kind::regressed_from_zero;
	} else if (old_tier == timing_tier::over_spec &&
	           (new_tier == timing_tier::in_spec || new_tier == timing_tier::zero)) {
		kind = port_timing_change_kind::improved_into_spec;
	} else if (old_tier == timing_tier::in_spec && new_tier == timing_tier::zero) {
		kind = port_timing_change_kind::improved_to_zero;
	}

	if (!kind.has_value()) {
		return std::nullopt;
	}

	port_timing_change chg;
	chg.module_name = std::string(module_name);
	chg.port_name = std::string(port_name);
	chg.old_tag = std::string(otag);
	chg.new_tag = std::string(ntag);
	chg.kind = *kind;
	chg.new_layers = (new_depth >= 0) ? new_depth : std::max(0, new_layers);
	return chg;
}

std::string netlist_graph_analyzer::format_notable_changes_markdown(std::span<const port_timing_change> changes,
                                                                    size_t max_items)
{
	if (changes.empty() || max_items == 0) {
		return "";
	}

	std::vector<port_timing_change> sorted(changes.begin(), changes.end());
	std::stable_sort(sorted.begin(), sorted.end(), [](const port_timing_change &a, const port_timing_change &b) {
		if (a.kind != b.kind) {
			return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
		}
		// On regressions, surface the deepest port first.
		if (a.kind == port_timing_change_kind::regressed_over_spec ||
		    a.kind == port_timing_change_kind::regressed_from_zero) {
			if (a.new_layers != b.new_layers) {
				return a.new_layers > b.new_layers;
			}
		}
		if (a.module_name != b.module_name) {
			return a.module_name < b.module_name;
		}
		return a.port_name < b.port_name;
	});

	auto kind_label = [](port_timing_change_kind k) -> std::string_view {
		switch (k) {
		case port_timing_change_kind::regressed_over_spec: return "[REGRESSION: over goal]";
		case port_timing_change_kind::regressed_from_zero: return "[REGRESSION: lost reg]";
		case port_timing_change_kind::improved_into_spec:  return "[IMPROVED: in goal]";
		case port_timing_change_kind::improved_to_zero:    return "[IMPROVED: registered]";
		}
		return "[CHANGED]";
	};

	std::string md = "\n#### Notable Port Timing Changes\n";
	const size_t show = std::min(sorted.size(), max_items);
	for (size_t i = 0; i < show; ++i) {
		const auto &c = sorted[i];
		md += std::format("- **{}** `{}.{}`: `{}` -> `{}`\n",
		                  kind_label(c.kind), c.module_name, c.port_name, c.old_tag, c.new_tag);
	}
	if (sorted.size() > show) {
		md += std::format("_- ... and {} more port timing change(s)._\n", sorted.size() - show);
	}
	return md;
}

std::string netlist_graph_analyzer::annotate_verilog_source(std::string_view untrusted_sv_content,
                                                            size_t &out_ports_annotated,
                                                            int port_depth_goal,
                                                            std::vector<port_timing_change> *out_changes) const
{
	out_ports_annotated = 0;
	if (untrusted_sv_content.empty() || module_name_.empty()) {
		return std::string(untrusted_sv_content);
	}

	std::map<std::string, const port_timing_info *> port_map;
	for (const auto &p : input_ports_) {
		port_map[p.name] = &p;
	}
	for (const auto &p : output_ports_) {
		port_map[p.name] = &p;
	}
	if (port_map.empty()) {
		return std::string(untrusted_sv_content);
	}

	// Split content into lines preserving line endings
	bool use_crlf = (untrusted_sv_content.find("\r\n") != std::string_view::npos);
	bool trailing_nl = untrusted_sv_content.ends_with('\n');
	std::vector<std::string> lines;
	{
		size_t pos = 0;
		while (pos < untrusted_sv_content.size()) {
			size_t nl = untrusted_sv_content.find('\n', pos);
			if (nl == std::string_view::npos) {
				std::string_view l = untrusted_sv_content.substr(pos);
				if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
				lines.emplace_back(l);
				break;
			}
			std::string_view l = untrusted_sv_content.substr(pos, nl - pos);
			if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
			lines.emplace_back(l);
			pos = nl + 1;
		}
	}

	struct sv_tok {
		std::string text;
		size_t line_idx;
	};
	std::vector<sv_tok> toks;
	std::vector<bool> line_starts_in_block_comment(lines.size(), false);
	std::vector<bool> line_ends_in_block_comment(lines.size(), false);
	std::vector<size_t> line_comment_pos(lines.size(), std::string::npos);

	bool in_block = false;
	for (size_t li = 0; li < lines.size(); ++li) {
		line_starts_in_block_comment[li] = in_block;
		const std::string &ln = lines[li];
		bool in_str = false;
		size_t i = 0;
		while (i < ln.size()) {
			if (in_block) {
				if (i + 1 < ln.size() && ln[i] == '*' && ln[i + 1] == '/') {
					in_block = false;
					i += 2;
				} else {
					++i;
				}
				continue;
			}
			if (in_str) {
				if (ln[i] == '\\' && i + 1 < ln.size()) {
					i += 2;
				} else if (ln[i] == '"') {
					in_str = false;
					++i;
				} else {
					++i;
				}
				continue;
			}
			if (i + 1 < ln.size() && ln[i] == '/' && ln[i + 1] == '/') {
				line_comment_pos[li] = i;
				break;
			}
			if (i + 1 < ln.size() && ln[i] == '/' && ln[i + 1] == '*') {
				in_block = true;
				i += 2;
				continue;
			}
			if (ln[i] == '"') {
				in_str = true;
				++i;
				continue;
			}
			char c = ln[i];
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {
				size_t start = i++;
				while (i < ln.size()) {
					char cc = ln[i];
					if ((cc >= 'a' && cc <= 'z') || (cc >= 'A' && cc <= 'Z') ||
					    (cc >= '0' && cc <= '9') || cc == '_' || cc == '$') {
						++i;
					} else {
						break;
					}
				}
				toks.push_back({ln.substr(start, i - start), li});
			} else if (c == '(' || c == ')' || c == '[' || c == ']' || c == '#' || c == ',' || c == ';' || c == '=') {
				toks.push_back({std::string(1, c), li});
				++i;
			} else {
				++i;
			}
		}
		line_ends_in_block_comment[li] = in_block;
	}

	std::map<size_t, std::vector<const port_timing_info *>> line_to_ports;
	std::set<std::string> matched_ports;

	for (size_t i = 0; i + 1 < toks.size(); ++i) {
		if (toks[i].text != "module" || toks[i + 1].text != module_name_) {
			continue;
		}
		size_t idx = i + 2;
		// Skip optional #( ... ) parameter list
		if (idx + 1 < toks.size() && toks[idx].text == "#" && toks[idx + 1].text == "(") {
			idx += 2;
			int pdepth = 1;
			while (idx < toks.size() && pdepth > 0) {
				if (toks[idx].text == "(") ++pdepth;
				else if (toks[idx].text == ")") --pdepth;
				++idx;
			}
		}
		// Match port list ( ... )
		size_t port_open = std::string::npos;
		size_t port_close = std::string::npos;
		if (idx < toks.size() && toks[idx].text == "(") {
			port_open = idx++;
			int pdepth = 1;
			while (idx < toks.size() && pdepth > 0) {
				if (toks[idx].text == "(") ++pdepth;
				else if (toks[idx].text == ")") {
					--pdepth;
					if (pdepth == 0) {
						port_close = idx;
					}
				}
				++idx;
			}
		}

		bool is_ansi = false;
		if (port_open != std::string::npos && port_close != std::string::npos) {
			for (size_t k = port_open + 1; k < port_close; ++k) {
				if (toks[k].text == "input" || toks[k].text == "output" || toks[k].text == "inout") {
					is_ansi = true;
					break;
				}
			}
		}

		auto try_match_port_token = [&](size_t k) {
			auto it = port_map.find(toks[k].text);
			if (it == port_map.end() || matched_ports.contains(toks[k].text)) {
				return;
			}
			// Look ahead past any unpacked dimensions [ ... ]
			size_t next_k = k + 1;
			while (next_k < toks.size() && toks[next_k].text == "[") {
				int bdepth = 1;
				++next_k;
				while (next_k < toks.size() && bdepth > 0) {
					if (toks[next_k].text == "[") ++bdepth;
					else if (toks[next_k].text == "]") --bdepth;
					++next_k;
				}
			}
			if (next_k < toks.size()) {
				const std::string &nt = toks[next_k].text;
				if (nt == "," || nt == ")" || nt == ";" || nt == "=") {
					matched_ports.insert(toks[k].text);
					line_to_ports[toks[k].line_idx].push_back(it->second);
				}
			}
		};

		if (is_ansi && port_open != std::string::npos && port_close != std::string::npos) {
			int pdepth = 0;
			int bdepth = 0;
			for (size_t k = port_open + 1; k < port_close; ++k) {
				if (toks[k].text == "(") ++pdepth;
				else if (toks[k].text == ")") --pdepth;
				else if (toks[k].text == "[") ++bdepth;
				else if (toks[k].text == "]") --bdepth;
				else if (pdepth == 0 && bdepth == 0) {
					try_match_port_token(k);
				}
			}
		} else {
			// Non-ANSI: scan body up to endmodule for input/output/inout declarations
			bool in_port_decl = false;
			int pdepth = 0;
			int bdepth = 0;
			for (size_t k = idx; k < toks.size() && toks[k].text != "endmodule"; ++k) {
				if (toks[k].text == "input" || toks[k].text == "output" || toks[k].text == "inout") {
					in_port_decl = true;
					pdepth = 0;
					bdepth = 0;
					continue;
				}
				if (!in_port_decl) continue;
				if (toks[k].text == ";") {
					in_port_decl = false;
					continue;
				}
				if (toks[k].text == "(") ++pdepth;
				else if (toks[k].text == ")") --pdepth;
				else if (toks[k].text == "[") ++bdepth;
				else if (toks[k].text == "]") --bdepth;
				else if (pdepth == 0 && bdepth == 0) {
					try_match_port_token(k);
				}
			}
			// Fallback to header port list if any port wasn't matched in body
			if (port_open != std::string::npos && port_close != std::string::npos) {
				for (size_t k = port_open + 1; k < port_close; ++k) {
					try_match_port_token(k);
				}
			}
		}
		break;
	}

	if (line_to_ports.empty()) {
		return std::string(untrusted_sv_content);
	}

	auto rtrim_str = [](std::string_view sv) -> std::string {
		while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
			sv.remove_suffix(1);
		}
		return std::string(sv);
	};

	auto trim_str = [](std::string_view sv) -> std::string {
		while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
			sv.remove_prefix(1);
		}
		while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
			sv.remove_suffix(1);
		}
		return std::string(sv);
	};

	auto strip_timing_tags = [&](std::string_view comment) -> std::string {
		std::string res;
		size_t pos = 0;
		while (pos < comment.size()) {
			size_t tag_start = comment.find("[timing:", pos);
			if (tag_start == std::string_view::npos) {
				res.append(comment.substr(pos));
				break;
			}
			res.append(comment.substr(pos, tag_start - pos));
			size_t tag_end = comment.find(']', tag_start);
			if (tag_end == std::string_view::npos) {
				break;
			}
			pos = tag_end + 1;
		}
		return rtrim_str(res);
	};

	auto vis_col_width = [](std::string_view sv) -> size_t {
		size_t col = 0;
		for (char c : sv) {
			if (c == '\t') {
				col = (col / 8 + 1) * 8;
			} else {
				++col;
			}
		}
		return col;
	};

	struct line_edit_info {
		std::string code_part;
		std::string user_comment;
		std::string tag_str;
		size_t vis_col{0};
	};
	std::map<size_t, line_edit_info> edits;
	size_t max_align_col = 0;

	for (const auto &[li, ports_vec] : line_to_ports) {
		// Never append a `// [timing: ...]` comment to a line that ends inside an open `/* ...` block comment.
		if (line_ends_in_block_comment[li]) {
			continue;
		}
		line_edit_info info;
		size_t cpos = line_comment_pos[li];
		std::map<std::string, std::string> old_port_tags;
		if (cpos == std::string::npos) {
			info.code_part = rtrim_str(lines[li]);
		} else {
			info.code_part = rtrim_str(std::string_view(lines[li]).substr(0, cpos));
			std::string_view comment_body = std::string_view(lines[li]).substr(cpos + 2);
			if (out_changes != nullptr) {
				size_t tag_start = comment_body.find("[timing:");
				if (tag_start != std::string_view::npos) {
					size_t tag_end = comment_body.find(']', tag_start);
					if (tag_end != std::string_view::npos && tag_end > tag_start + 8) {
						std::string inner = trim_str(comment_body.substr(tag_start + 8, tag_end - (tag_start + 8)));
						if (ports_vec.size() == 1 && inner.find(':') == std::string::npos) {
							old_port_tags[ports_vec[0]->name] = std::move(inner);
						} else {
							size_t seg_pos = 0;
							while (seg_pos < inner.size()) {
								size_t comma = inner.find(',', seg_pos);
								std::string_view seg = (comma == std::string::npos)
								                           ? std::string_view(inner).substr(seg_pos)
								                           : std::string_view(inner).substr(seg_pos, comma - seg_pos);
								size_t colon = seg.find(':');
								if (colon != std::string_view::npos) {
									std::string pname = trim_str(seg.substr(0, colon));
									std::string ptag = trim_str(seg.substr(colon + 1));
									if (!pname.empty() && !ptag.empty()) {
										old_port_tags[std::move(pname)] = std::move(ptag);
									}
								} else if (ports_vec.size() == 1 && seg_pos == 0 && comma == std::string::npos) {
									old_port_tags[ports_vec[0]->name] = trim_str(seg);
								}
								if (comma == std::string::npos) {
									break;
								}
								seg_pos = comma + 1;
							}
						}
					}
				}
			}
			std::string cleaned_comment = strip_timing_tags(comment_body);
			if (!trim_str(cleaned_comment).empty()) {
				info.user_comment = cleaned_comment;
			}
		}

		if (ports_vec.size() == 1) {
			std::string new_tag = format_port_timing_tag(*ports_vec[0], port_depth_goal);
			if (out_changes != nullptr) {
				if (auto oit = old_port_tags.find(ports_vec[0]->name); oit != old_port_tags.end()) {
					if (auto chg = classify_port_timing_change(module_name_, ports_vec[0]->name, oit->second, new_tag,
					                                           port_depth_goal, ports_vec[0]->layers)) {
						out_changes->push_back(std::move(*chg));
					}
				}
			}
			info.tag_str = std::format("[timing: {}]", new_tag);
		} else {
			std::string joined;
			for (size_t p_i = 0; p_i < ports_vec.size(); ++p_i) {
				if (p_i > 0) joined += ", ";
				std::string new_tag = format_port_timing_tag(*ports_vec[p_i], port_depth_goal);
				if (out_changes != nullptr) {
					if (auto oit = old_port_tags.find(ports_vec[p_i]->name); oit != old_port_tags.end()) {
						if (auto chg = classify_port_timing_change(module_name_, ports_vec[p_i]->name, oit->second,
						                                           new_tag, port_depth_goal, ports_vec[p_i]->layers)) {
							out_changes->push_back(std::move(*chg));
						}
					}
				}
				joined += std::format("{}: {}", ports_vec[p_i]->name, new_tag);
			}
			info.tag_str = std::format("[timing: {}]", joined);
		}
		out_ports_annotated += ports_vec.size();

		info.vis_col = vis_col_width(info.code_part);
		if (info.user_comment.empty() && info.vis_col <= 80) {
			max_align_col = std::max(max_align_col, info.vis_col);
		}
		edits[li] = std::move(info);
	}

	if (max_align_col == 0) {
		for (const auto &[li, info] : edits) {
			if (info.user_comment.empty()) {
				max_align_col = std::max(max_align_col, info.vis_col);
			}
		}
	}
	size_t target_col = max_align_col + 2;

	for (const auto &[li, info] : edits) {
		if (!info.user_comment.empty()) {
			std::string sp = info.user_comment.starts_with(' ') ? "" : " ";
			lines[li] = std::format("{} //{}{} {}", info.code_part, sp, info.user_comment, info.tag_str);
		} else {
			size_t pad = (info.vis_col + 1 <= target_col) ? (target_col - info.vis_col) : 1;
			lines[li] = std::format("{}{}// {}", info.code_part, std::string(pad, ' '), info.tag_str);
		}
	}

	std::string sep = use_crlf ? "\r\n" : "\n";
	std::string result;
	result.reserve(untrusted_sv_content.size() + edits.size() * 28);
	for (size_t li = 0; li < lines.size(); ++li) {
		result += lines[li];
		if (li + 1 < lines.size() || trailing_nl) {
			result += sep;
		}
	}
	return result;
}

bool netlist_graph_analyzer::update_verilog_file_annotations(std::string_view safe_sv_path,
                                                             size_t &out_ports_annotated,
                                                             std::string &out_error,
                                                             int port_depth_goal,
                                                             std::vector<port_timing_change> *out_changes) const
{
	out_ports_annotated = 0;
	std::string err;
	auto mf = mapped_file::get_cached(safe_sv_path, err, /*populate=*/false);
	if (!mf) {
		out_error = std::format("Failed to open '{}' for reading: {}", safe_sv_path, err);
		return false;
	}
	std::string_view original_sv = mf->string_view();
	std::string updated = annotate_verilog_source(original_sv, out_ports_annotated, port_depth_goal, out_changes);
	if (updated != original_sv) {
		mf.reset();
		std::filesystem::path p(safe_sv_path);
		static std::atomic<uint64_t> write_seq{0};
		std::filesystem::path tmp_p = p;
		tmp_p += std::format(".turbostar_tmp.{}.{}", static_cast<long>(getpid()),
		                     write_seq.fetch_add(1, std::memory_order_relaxed));
		{
			std::ofstream ofs(tmp_p, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open()) {
				out_error = std::format("Failed to open temporary file '{}' for writing", tmp_p.string());
				return false;
			}
			ofs.write(updated.data(), static_cast<std::streamsize>(updated.size()));
			ofs.flush();
			if (!ofs.good()) {
				ofs.close();
				std::error_code rm_ec;
				std::filesystem::remove(tmp_p, rm_ec);
				out_error = std::format("Failed to write updated annotations to '{}'", safe_sv_path);
				return false;
			}
		}
		std::error_code ren_ec;
		std::filesystem::rename(tmp_p, p, ren_ec);
		if (ren_ec) {
			std::error_code rm_ec;
			std::filesystem::remove(tmp_p, rm_ec);
			out_error = std::format("Failed to replace '{}' atomically: {}", safe_sv_path, ren_ec.message());
			return false;
		}
		mapped_file::notify_changed(safe_sv_path);
		vcd_parser_cache::record_comment_only_edit(safe_sv_path);
	}
	return true;
}

std::string netlist_graph_analyzer::generate_logic_depth_report_markdown(std::string_view target_mode,
                                                                         size_t top_k,
                                                                         bool group_by_sink,
                                                                         bool collapse,
                                                                         int show_code,
                                                                         std::string_view base_dir) const
{
	std::string md_tables = generate_timing_markdown(target_mode, false);

	auto format_cat = [](path_category cat) -> std::string {
		switch (cat) {
		case path_category::reg_to_reg: return "Reg -> Reg";
		case path_category::in_to_reg: return "In -> Reg";
		case path_category::reg_to_out: return "Reg -> Out";
		case path_category::in_to_out: return "In -> Out";
		}
		return "";
	};

	auto format_cats = [&](std::span<const path_category> cats) -> std::string {
		std::string s;
		for (size_t i = 0; i < cats.size(); ++i) {
			if (i > 0) s += ", ";
			s += format_cat(cats[i]);
		}
		return s;
	};

	auto is_carry_cell = [](std::string_view cell_type) -> bool {
		return cell_type.find("CARRY") != std::string_view::npos ||
		       cell_type.find("CCU2") != std::string_view::npos;
	};

	auto format_depth_breakdown = [&](size_t depth, std::span<const path_hop> hops) -> std::string {
		if (target_mode == "Generic Gates") {
			return (depth == 1) ? "1 gate" : std::format("{} gates", depth);
		}
		size_t carry_hops = 0;
		size_t lut_hops = 0;
		for (const auto &h : hops) {
			if (is_carry_cell(h.cell_type)) {
				carry_hops++;
			} else {
				lut_hops++;
			}
		}
		if (carry_hops > 0 && lut_hops > 0) {
			return std::format("{} ({} {} + {} carry)", depth, lut_hops, (lut_hops == 1) ? "LUT" : "LUTs", carry_hops);
		}
		if (carry_hops > 0) {
			return std::format("{} ({} carry)", depth, carry_hops);
		}
		return (depth == 1) ? "1 LUT" : std::format("{} LUTs", depth);
	};

	auto format_end_loc = [&](std::string_view raw_src, std::string_view signal_hint) -> std::string {
		std::string loc = nextpnr_timing_analyzer::clean_display_location(raw_src, base_dir);
		if (loc.empty()) return "";
		if (show_code == 1 && !yosys_netlist_reader::is_library_source(raw_src)) {
			std::string snip = yosys_netlist_reader::extract_source_snippet(raw_src, signal_hint, base_dir, 1);
			if (!snip.empty()) {
				return std::format("(`{}` | `{}`)", loc, snip);
			}
		}
		return std::format("(`{}`)", loc);
	};

	auto format_hops_chain = [&](std::span<const path_hop> hops) -> std::string {
		struct collapsed_stage {
			std::string raw_src;
			std::string src_location;
			size_t count{0};
			size_t lut_count{0};
			size_t carry_count{0};
			std::vector<std::string> input_hints;
			std::string out_net;
		};
		std::vector<collapsed_stage> stages;

		for (const auto &hop : hops) {
			std::string hop_loc = nextpnr_timing_analyzer::clean_display_location(hop.src_location, base_dir);
			bool is_carry = is_carry_cell(hop.cell_type);
			bool can_merge = false;
			if (!stages.empty()) {
				if (!hop_loc.empty() && stages.back().src_location == hop_loc) {
					can_merge = true;
				} else if (collapse && hop_loc.empty() && stages.back().src_location.empty()) {
					can_merge = true;
				}
			}

			if (can_merge) {
				stages.back().count++;
				if (is_carry) {
					stages.back().carry_count++;
				} else {
					stages.back().lut_count++;
				}
				if (!hop.input_hints.empty()) {
					stages.back().input_hints.push_back(hop.input_hints);
				}
				if (!hop.net_name.empty()) {
					stages.back().out_net = hop.net_name;
				}
			} else {
				collapsed_stage st;
				st.raw_src = hop.src_location;
				st.src_location = hop_loc;
				st.count = 1;
				if (is_carry) {
					st.carry_count = 1;
				} else {
					st.lut_count = 1;
				}
				if (!hop.input_hints.empty()) {
					st.input_hints.push_back(hop.input_hints);
				}
				st.out_net = hop.net_name;
				stages.push_back(std::move(st));
			}
		}

		std::string chain_md;
		for (size_t s_idx = 0; s_idx < stages.size(); ++s_idx) {
			const auto &st = stages[s_idx];
			std::string stage_units;
			if (target_mode == "Generic Gates") {
				stage_units = (st.count == 1) ? "1 gate" : std::format("{} gates", st.count);
			} else if (st.carry_count > 0 && st.lut_count > 0) {
				stage_units = std::format("{} {} + {} carry", st.lut_count, (st.lut_count == 1) ? "LUT" : "LUTs", st.carry_count);
			} else if (st.carry_count > 0) {
				stage_units = std::format("{} carry", st.carry_count);
			} else {
				stage_units = (st.count == 1) ? "1 LUT" : std::format("{} LUTs", st.count);
			}

			std::string loc_str = st.src_location.empty() ? "[logic]" : std::format("`{}`", st.src_location);
			std::string hint_str;
			if (!st.input_hints.empty()) {
				std::vector<std::string> token_hints;
				for (const auto &h : st.input_hints) {
					size_t pos = 0;
					while (pos < h.size()) {
						size_t comma = h.find(',', pos);
						std::string sub = (comma == std::string::npos) ? h.substr(pos) : h.substr(pos, comma - pos);
						while (!sub.empty() && sub.front() == ' ') sub.erase(sub.begin());
						while (!sub.empty() && sub.back() == ' ') sub.pop_back();
						if (!sub.empty()) {
							std::string norm_sub = nextpnr_timing_analyzer::normalize_net_name(sub);
							if (!norm_sub.empty() && norm_sub.find('$') == std::string::npos &&
							    !norm_sub.starts_with("wire_") && !norm_sub.starts_with("new_n") &&
							    !norm_sub.starts_with("SB_") && !norm_sub.starts_with("_SB_")) {
								token_hints.push_back(norm_sub);
							}
						}
						if (comma == std::string::npos) break;
						pos = comma + 1;
					}
				}
				if (!token_hints.empty()) {
					std::string compacted = compact_signal_names(token_hints);
					if (!compacted.empty()) {
						hint_str = std::format(", from {}", compacted);
					}
				}
			}

			std::string out_str;
			std::string norm_out = nextpnr_timing_analyzer::normalize_net_name(st.out_net);
			if (!norm_out.empty() && norm_out.find('$') == std::string::npos &&
			    !norm_out.starts_with("new_n") && !norm_out.starts_with("wire_")) {
				out_str = std::format(" -> `{}`", norm_out);
			}

			std::string inline_code_str;
			std::string multiline_code_block;
			if (show_code > 0 && !st.raw_src.empty() && !yosys_netlist_reader::is_library_source(st.raw_src)) {
				std::string snippet = yosys_netlist_reader::extract_source_snippet(
					st.raw_src, norm_out, base_dir, show_code);
				if (!snippet.empty()) {
					if (show_code == 1 && snippet.find('\n') == std::string::npos) {
						inline_code_str = std::format(" | `{}`", snippet);
					} else {
						std::string indented;
						size_t pos = 0;
						while (pos < snippet.size()) {
							size_t nl = snippet.find('\n', pos);
							std::string_view line_v = (nl == std::string::npos)
								? std::string_view(snippet).substr(pos)
								: std::string_view(snippet).substr(pos, nl - pos);
							indented += std::format("     {}\n", line_v);
							if (nl == std::string::npos) break;
							pos = nl + 1;
						}
						multiline_code_block = std::format("     ```systemverilog\n{}     ```\n", indented);
					}
				}
			}

			chain_md += std::format("  {}. {} ({}{}){}{}\n{}", s_idx + 1, loc_str, stage_units, hint_str, out_str, inline_code_str, multiline_code_block);
		}
		return chain_md;
	};

	std::string paths_md;

	if (group_by_sink) {
		auto bottlenecks = get_worst_bottlenecks(std::nullopt, top_k);
		if (!bottlenecks.empty()) {
			paths_md += "\n## Worst Combinational Paths (Grouped by Bottleneck Sink)\n\n";

			const auto &top = bottlenecks.front();
			std::string top_cats = format_cats(top.categories);
			std::string top_depth_str = format_depth_breakdown(top.depth, top.hops);
			if (top.sources.size() > 1) {
				paths_md += std::format("**Critical Path Summary**: {}, {} (converging on `{}` from {} source signals)\n\n",
				                        top_cats, top_depth_str,
				                        nextpnr_timing_analyzer::normalize_net_name(top.endpoint),
				                        top.sources.size());
			} else if (top.sources.size() == 1) {
				paths_md += std::format("**Critical Path Summary**: {}, {} (from `{}` to `{}`)\n\n",
				                        top_cats, top_depth_str,
				                        nextpnr_timing_analyzer::normalize_net_name(top.sources.front().name),
				                        nextpnr_timing_analyzer::normalize_net_name(top.endpoint));
			}

			for (size_t i = 0; i < bottlenecks.size(); ++i) {
				const auto &b = bottlenecks[i];
				std::string cat_str = format_cats(b.categories);
				std::string depth_str = format_depth_breakdown(b.depth, b.hops);
				std::string norm_b_endpoint = nextpnr_timing_analyzer::normalize_net_name(b.endpoint);

				if (b.sources.size() > 1) {
					paths_md += std::format("### Path #{} [{}] Depth: {} — Converging on `{}`\n",
					                        i + 1, cat_str, depth_str, norm_b_endpoint);
					std::string src_list = format_source_ranges(b.sources);
					paths_md += std::format("- **Sources** ({} source bits, all converge here): {}\n",
					                        b.sources.size(), src_list);
				} else if (b.sources.size() == 1) {
					paths_md += std::format("### Path #{} [{}] Depth: {}\n", i + 1, cat_str, depth_str);
					std::string norm_start = nextpnr_timing_analyzer::normalize_net_name(b.sources.front().name);
					paths_md += std::format("- **Start**: `{}` {}\n", norm_start,
					                        format_end_loc(b.sources.front().src_location, norm_start));
				} else {
					paths_md += std::format("### Path #{} [{}] Depth: {}\n", i + 1, cat_str, depth_str);
				}

				paths_md += format_hops_chain(b.hops);

				paths_md += std::format("- **End**: `{}` {}\n", norm_b_endpoint,
				                        format_end_loc(b.end_src, norm_b_endpoint));
				if (!b.note.empty()) {
					paths_md += std::format("  > Note: {}\n", b.note);
				}
				paths_md += "\n";
			}
		}
	} else {
		auto worst_paths = get_worst_paths(std::nullopt, top_k);
		if (!worst_paths.empty()) {
			paths_md += "\n## Worst Combinational Paths\n\n";

			const auto &top = worst_paths.front();
			std::string top_cat_str = format_cat(top.category);
			std::string top_depth_str = format_depth_breakdown(top.depth, top.hops);
			paths_md += std::format("**Critical Path Summary**: {}, {} (from `{}` to `{}`)\n\n",
			                        top_cat_str, top_depth_str,
			                        nextpnr_timing_analyzer::normalize_net_name(top.startpoint),
			                        nextpnr_timing_analyzer::normalize_net_name(top.endpoint));

			for (size_t i = 0; i < worst_paths.size(); ++i) {
				const auto &p = worst_paths[i];
				std::string cat_str = format_cat(p.category);
				std::string depth_str = format_depth_breakdown(p.depth, p.hops);

				std::string norm_start = nextpnr_timing_analyzer::normalize_net_name(p.startpoint);
				std::string norm_end = nextpnr_timing_analyzer::normalize_net_name(p.endpoint);

				paths_md += std::format("### Path #{} [{}] Depth: {}\n", i + 1, cat_str, depth_str);
				paths_md += std::format("- **Start**: `{}` {}\n", norm_start,
				                        format_end_loc(p.start_src, norm_start));

				paths_md += format_hops_chain(p.hops);

				paths_md += std::format("- **End**: `{}` {}\n", norm_end,
				                        format_end_loc(p.end_src, norm_end));
				if (!p.note.empty()) {
					paths_md += std::format("  > Note: {}\n", p.note);
				}
				paths_md += "\n";
			}
		}
	}

	return md_tables + paths_md + format_area_markdown(target_mode);
}
bool netlist_graph_analyzer::is_synthesis_source_file(const std::filesystem::path &p)
{
	std::string fname = p.filename().string();
	if (fname.ends_with('~') || fname.ends_with(".bak") || fname.ends_with(".org") ||
	    fname.ends_with(".twoport") || fname.ends_with(".orig") || fname.starts_with(".#") ||
	    fname.starts_with('.')) {
		return false;
	}
	if (fname.starts_with("tb_") || fname.ends_with("_tb.sv") || fname.ends_with("_tb.v") ||
	    fname.find("testbench") != std::string::npos) {
		return false;
	}
	for (const auto &part : p) {
		std::string s = part.string();
		if (s == ".git" || s == ".antigravitycli" || s == ".turbostar" || s == "build" ||
		    s == "obj_dir" || s == "tb" || s == "testbench" || s == "templates") {
			return false;
		}
	}
	auto ext = p.extension().string();
	return (ext == ".sv" || ext == ".v");
}

bool netlist_graph_analyzer::synthesize_and_load(std::string_view module_name, std::span<const std::string> source_files,
                                                 std::string_view target_mode, std::string &out_error,
                                                 int timeout_sec, std::function<bool()> is_cancelled,
                                                 bool no_flatten, bool no_abc9)
{
	if (!module_name.empty() && !fpga_project_settings::is_valid_verilog_identifier(module_name)) {
		out_error = std::format("Invalid Verilog module identifier '{}'", module_name);
		return false;
	}

	std::string yosys_bin = fpga_project_settings::detect_system_tools("", /*probe_versions=*/false).yosys_path;
	if (yosys_bin.empty()) {
		yosys_bin = fs_utils::find_executable("yosys");
	}
	if (yosys_bin.empty()) {
		out_error = "yosys executable not found in PATH or oss-cad-suite";
		return false;
	}

	std::vector<std::string> files_to_use;
	if (!source_files.empty()) {
		for (const auto &f : source_files) {
			files_to_use.push_back(f);
		}
	} else {
		// Discover synthesizable .sv and .v files in project dir or current dir
		std::string proj_dir = fs_utils::get_project_dir();
		if (proj_dir.empty()) {
			proj_dir = ".";
		}
		try {
			for (const auto &entry : std::filesystem::recursive_directory_iterator(proj_dir)) {
				if (entry.is_regular_file() && is_synthesis_source_file(entry.path())) {
					files_to_use.push_back(entry.path().string());
				}
			}
		} catch (const std::exception &e) {
			out_error = std::format("Error scanning for Verilog files: {}", e.what());
			return false;
		}
	}

	if (files_to_use.empty()) {
		out_error = "No Verilog/SystemVerilog source files found to synthesize";
		return false;
	}

	// Ensure SystemVerilog packages precede modules (and inter-package imports are ordered)
	// before invoking read_slang / read_verilog.
	verilog_module_scanner::order_sources_packages_first(files_to_use);

	std::string proj_dir_for_inc = fs_utils::get_project_dir();
	if (proj_dir_for_inc.empty()) {
		proj_dir_for_inc = ".";
	}
	fpga_target_config cfg;
	std::string cfg_err;
	(void)fpga_project_settings::load_from_project(proj_dir_for_inc, cfg, cfg_err);
	const auto include_dirs = fpga_project_settings::collect_include_dirs(proj_dir_for_inc, cfg.sv_path, files_to_use);
	const std::string yosys_inc_flags = fpga_project_settings::format_yosys_include_flags(include_dirs);

	std::string file_args;
	for (const auto &f : files_to_use) {
		std::string quoted_f;
		std::string qerr;
		if (!fpga_project_settings::quote_yosys_path(f, quoted_f, qerr)) {
			out_error = std::format("Invalid source file path for Yosys: {}", qerr);
			return false;
		}
		file_args += " " + quoted_f;
	}

	std::error_code tmp_ec;
	std::filesystem::path tmp_dir(fs_utils::get_project_tmp_dir());
	bool tmp_usable = !tmp_dir.empty() && !tmp_dir.string().starts_with("/tmp/");
	if (tmp_usable) {
		std::filesystem::create_directories(tmp_dir, tmp_ec);
		if (tmp_ec || ::access(tmp_dir.c_str(), W_OK) != 0) {
			tmp_usable = false;
		}
		tmp_ec.clear();
	}
	// Under systemd-run PrivateTmp=true or read-only HOME sandboxes (e.g. nested test invocations),
	// fall back to <project>/.turbostar_tmp which is always mounted writable.
	if (!tmp_usable) {
		std::string proj_root = fs_utils::get_project_dir();
		if (proj_root.empty()) {
			proj_root = ".";
		}
		tmp_dir = std::filesystem::absolute(proj_root, tmp_ec) / ".turbostar_tmp";
		tmp_ec.clear();
		std::filesystem::create_directories(tmp_dir, tmp_ec);
		tmp_ec.clear();
	}
	std::string safe_mod_tag = module_name.empty() ? "top" : std::string(module_name);
	for (char &c : safe_mod_tag) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
			c = '_';
		}
	}
	static std::atomic<uint64_t> tmp_json_seq{0};
	std::string tmp_json =
	    (tmp_dir / std::format("turbostar_yosys_{}_{}_{}.json", safe_mod_tag, static_cast<long>(getpid()),
	                           tmp_json_seq.fetch_add(1, std::memory_order_relaxed)))
	        .string();

	struct scoped_file_cleanup {
		std::string path;
		~scoped_file_cleanup()
		{
			if (!path.empty()) {
				std::error_code rm_ec;
				std::filesystem::remove(path, rm_ec);
			}
		}
	} cleanup{tmp_json};

	std::string quoted_tmp_json;
	std::string qjson_err;
	if (!fpga_project_settings::quote_yosys_path(tmp_json, quoted_tmp_json, qjson_err)) {
		out_error = std::format("Invalid temporary netlist path for Yosys: {}", qjson_err);
		return false;
	}

	std::string quoted_liberty;
	if (fpga_project_settings::is_asic_target(target_mode)) {
		const std::string lib_path = fpga_project_settings::resolve_asic_liberty_file(target_mode);
		if (lib_path.empty()) {
			out_error = std::format("Could not locate Liberty (.lib) file for ASIC target '{}'", target_mode);
			return false;
		}
		std::string qlib_err;
		if (!fpga_project_settings::quote_yosys_path(lib_path, quoted_liberty, qlib_err)) {
			out_error = qlib_err;
			return false;
		}
	}

	std::string synth_pipeline = fpga_project_settings::build_yosys_fpga_synth_script({
	    .target = target_mode,
	    .top_module = module_name,
	    .quoted_out_json = quoted_tmp_json,
	    .safe_yosys_args = "",
	    .quoted_liberty_file = quoted_liberty,
	    .no_flatten = no_flatten,
	    .no_abc9 = no_abc9,
	    .run_check = false,
	});
	if (!synth_pipeline.empty()) {
		// Handled by build_yosys_fpga_synth_script (iCE40, ECP5, XC7/Artix-7, Gowin)
	} else if (target_mode == "Generic LUT6") {
		std::string top_arg = module_name.empty() ? "-auto-top" : std::format("-top {}", module_name);
		if (no_flatten) {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; abc -lut 6 -dress; flatten; opt_clean; write_json {}",
			                             top_arg, quoted_tmp_json);
		} else {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; flatten; opt; fsm; opt; memory -nomap; opt; techmap; abc -lut 6 -dress; write_json {}",
			                             top_arg, quoted_tmp_json);
		}
	} else if (target_mode == "Generic Gates") {
		std::string top_arg = module_name.empty() ? "-auto-top" : std::format("-top {}", module_name);
		if (no_flatten) {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; flatten; opt_clean; write_json {}",
			                             top_arg, quoted_tmp_json);
		} else {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; flatten; opt; fsm; opt; memory -nomap; opt; techmap; write_json {}",
			                             top_arg, quoted_tmp_json);
		}
	} else {
		// Default: Generic LUT4
		std::string top_arg = module_name.empty() ? "-auto-top" : std::format("-top {}", module_name);
		if (no_flatten) {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; fsm; opt; memory -nomap; opt; techmap; abc -lut 4 -dress; flatten; opt_clean; write_json {}",
			                             top_arg, quoted_tmp_json);
		} else {
			synth_pipeline = std::format("hierarchy -check {}; proc; opt; flatten; opt; fsm; opt; memory -nomap; opt; techmap; abc -lut 4 -dress; write_json {}",
			                             top_arg, quoted_tmp_json);
		}
	}

	const bool use_slang = fpga_project_settings::yosys_supports_slang(yosys_bin);
	if (no_flatten && !module_name.empty()) {
		yosys_ooc_result ooc_res;
		yosys_ooc_synthesizer::synthesize(
		    yosys_ooc_options{
		        .yosys_bin = yosys_bin,
		        .use_slang = use_slang,
		        .yosys_inc_flags = yosys_inc_flags,
		        .source_files = files_to_use,
		        .target = target_mode,
		        .top_module = module_name,
		        .out_json_path = tmp_json,
		        .safe_yosys_args = "",
		        .no_abc9 = no_abc9,
		        .run_check = false,
		        .timeout_sec = timeout_sec,
		        .min_ooc_cells = 10,
		        .cache_dir = "",
		        .is_cancelled = is_cancelled,
		        .on_progress = nullptr,
		    },
		    ooc_res);
		if (ooc_res.used_ooc) {
			if (!ooc_res.ok) {
				out_error = !ooc_res.failed_module.empty()
				                ? std::format("Yosys OOC synthesis failed on module '{}': {}\n{}",
				                              ooc_res.failed_module, ooc_res.error, ooc_res.combined_log)
				                : std::format("Yosys OOC synthesis failed: {}\n{}", ooc_res.error, ooc_res.combined_log);
				return false;
			}
			return load_from_file(tmp_json, out_error, module_name);
		}
	}

	std::string script;
	if (use_slang) {
		std::string top_opt = module_name.empty() ? "" : std::format(" --top {}", module_name);
		script = std::format("read_slang --single-unit{}{}{}{}; {}",
		                     no_flatten ? " --keep-hierarchy" : "", yosys_inc_flags, top_opt, file_args, synth_pipeline);
	} else {
		script = std::format("read_verilog -sv{}{}; {}", yosys_inc_flags, file_args, synth_pipeline);
	}
	std::string cmd = std::format("{}{} -q -p {} 2>&1",
	                              fs_utils::escape_shell_arg(yosys_bin),
	                              use_slang ? fpga_project_settings::yosys_slang_cli_flag(yosys_bin) : std::string_view{},
	                              fs_utils::escape_shell_arg(script));

	std::string yosys_out;
	{
		verilog_sim_build_cache::scoped_eda_permit permit(verilog_sim_build_cache::get_instance());
		yosys_out = fs_utils::execute_command_sync(cmd, timeout_sec, is_cancelled);
	}

	const bool yosys_ok = (yosys_out.find("Process exited with code 0") != std::string::npos);
	uintmax_t json_size = std::filesystem::file_size(tmp_json, tmp_ec);
	if (!yosys_ok || tmp_ec || json_size == 0) {
		out_error = std::format("Yosys synthesis failed. Output:\n{}", yosys_out);
		return false;
	}

	return load_from_file(tmp_json, out_error, module_name);
}

} // namespace verilog
