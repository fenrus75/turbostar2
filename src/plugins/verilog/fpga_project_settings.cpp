#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/verilog_module_scanner.h"
#include "fs_utils.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <format>
#include <algorithm>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <unistd.h>

namespace verilog {

namespace fs = std::filesystem;

namespace {
bool g_is_cli_mode = false;

std::string probe_tool_version(std::string_view exe_path, std::string_view flag)
{
	if (exe_path.empty()) {
		return "";
	}
	std::string cmd = fs_utils::format_command("{} {} 2>&1", exe_path, flag);
	std::string raw = fs_utils::execute_command_sync(cmd, /*timeout_seconds=*/2);
	std::string_view out = raw;
	while (!out.empty()) {
		size_t nl = out.find('\n');
		std::string_view line = (nl == std::string_view::npos) ? out : out.substr(0, nl);
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
			line.remove_prefix(1);
		}
		while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
			line.remove_suffix(1);
		}
		if (!line.empty()) {
			if (line.starts_with("usage:") || line.starts_with("Usage:") ||
			    line.starts_with("error:") || line.starts_with("Error:") ||
			    line.starts_with("sh:")) {
				return "";
			}
			if (line.size() > 80) {
				line = line.substr(0, 80);
			}
			return std::string(line);
		}
		if (nl == std::string_view::npos) {
			break;
		}
		out.remove_prefix(nl + 1);
	}
	return "";
}
} // namespace

void fpga_project_settings::set_cli_mode(bool cli) noexcept
{
	g_is_cli_mode = cli;
}

bool fpga_project_settings::is_cli_mode() noexcept
{
	return g_is_cli_mode;
}

bool fpga_project_settings::format_safe_cli_args(std::string_view untrusted_args, std::string &out_escaped, std::string &out_error)
{
	out_escaped.clear();
	out_error.clear();
	size_t pos = 0;
	while (pos < untrusted_args.size()) {
		while (pos < untrusted_args.size() && std::isspace(static_cast<unsigned char>(untrusted_args[pos]))) {
			++pos;
		}
		if (pos >= untrusted_args.size()) {
			break;
		}
		size_t end = pos;
		while (end < untrusted_args.size() && !std::isspace(static_cast<unsigned char>(untrusted_args[end]))) {
			++end;
		}
		std::string_view tok = untrusted_args.substr(pos, end - pos);
		if (tok.find("..") != std::string_view::npos) {
			out_error = std::format("Unsafe '..' sequence in CLI argument '{}'", tok);
			return false;
		}
		for (unsigned char c : tok) {
			bool ok = std::isalnum(c) ||
			          std::string_view("/._-:=+,@").find(static_cast<char>(c)) != std::string_view::npos;
			if (!ok) {
				out_error = std::format("Disallowed character in CLI argument '{}'", tok);
				return false;
			}
		}
		if (!out_escaped.empty()) {
			out_escaped.push_back(' ');
		}
		out_escaped += fs_utils::escape_shell_arg(tok);
		pos = end;
	}
	return true;
}

bool fpga_project_settings::is_valid_verilog_identifier(std::string_view untrusted_ident) noexcept
{
	if (untrusted_ident.empty() || untrusted_ident.size() > 256) {
		return false;
	}
	unsigned char first = static_cast<unsigned char>(untrusted_ident.front());
	if (!std::isalpha(first) && first != '_') {
		return false;
	}
	for (unsigned char c : untrusted_ident.substr(1)) {
		if (!std::isalnum(c) && c != '_' && c != '$') {
			return false;
		}
	}
	return true;
}

bool fpga_project_settings::is_asic_target(std::string_view target) noexcept
{
	auto eq_ci = [](std::string_view a, std::string_view b) noexcept {
		if (a.size() != b.size()) return false;
		for (size_t i = 0; i < a.size(); ++i) {
			if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
				return false;
			}
		}
		return true;
	};
	return eq_ci(target, "gf180mcu") || eq_ci(target, "gf180") || eq_ci(target, "sky130") ||
	       eq_ci(target, "ihp_sg13g2") || eq_ci(target, "ihp-sg13g2") || eq_ci(target, "sg13g2");
}

bool fpga_project_settings::is_xc7_target(std::string_view target) noexcept
{
	std::string low(target);
	for (char &c : low) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return low == "xc7" || low == "artix7" || low == "artix-7" || low == "xilinx";
}

std::string fpga_project_settings::find_himbaechel_with_uarch(std::string_view uarch)
{
	if (uarch.empty()) {
		return "";
	}
	std::string want(uarch);
	for (char &c : want) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}

	// Collect all candidate `nextpnr-himbaechel` binaries across PATH + standard install locations
	std::vector<fs::path> candidates;
	if (const char *path_env = std::getenv("PATH"); path_env && *path_env) {
		std::string_view pv(path_env);
		size_t pos = 0;
		while (pos <= pv.size()) {
			size_t colon = pv.find(':', pos);
			std::string_view dir = (colon == std::string_view::npos) ? pv.substr(pos) : pv.substr(pos, colon - pos);
			if (!dir.empty()) {
				candidates.push_back(fs::path(dir) / "nextpnr-himbaechel");
			}
			if (colon == std::string_view::npos) break;
			pos = colon + 1;
		}
	}
	if (const char *home = std::getenv("HOME"); home && *home) {
		candidates.push_back(fs::path(home) / ".local" / "bin" / "nextpnr-himbaechel");
	}
	candidates.emplace_back("/usr/local/bin/nextpnr-himbaechel");
	candidates.emplace_back("/usr/bin/nextpnr-himbaechel");

	static std::mutex cache_mtx;
	static std::unordered_map<std::string, std::string> uarch_cache;

	std::set<std::string> seen;
	std::error_code ec;
	for (const auto &cand : candidates) {
		if (!fs::is_regular_file(cand, ec) || ::access(cand.c_str(), X_OK) != 0) {
			ec.clear();
			continue;
		}
		fs::path canon = fs::weakly_canonical(cand, ec);
		if (ec) {
			canon = cand;
			ec.clear();
		}
		const std::string key = canon.string();
		if (!seen.insert(key).second) {
			continue;
		}

		std::string uarches_out;
		{
			std::lock_guard<std::mutex> lock(cache_mtx);
			auto it = uarch_cache.find(key);
			if (it != uarch_cache.end()) {
				uarches_out = it->second;
			}
		}
		if (uarches_out.empty()) {
			const std::string cmd = std::format("{} --list-uarch 2>&1", fs_utils::escape_shell_arg(key));
			uarches_out = fs_utils::execute_command_sync(cmd, 5);
			for (char &c : uarches_out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			std::lock_guard<std::mutex> lock(cache_mtx);
			uarch_cache[key] = uarches_out;
		}

		// Parse "info: supported uarches: ..." token-by-token to avoid substring false positives
		size_t pos = uarches_out.find("supported uarches:");
		if (pos != std::string::npos) {
			std::string_view rest = std::string_view(uarches_out).substr(pos + 18);
			size_t nl = rest.find('\n');
			if (nl != std::string_view::npos) rest = rest.substr(0, nl);
			size_t i = 0;
			while (i < rest.size()) {
				while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t' || rest[i] == ',' || rest[i] == '\r')) ++i;
				size_t j = i;
				while (j < rest.size() && rest[j] != ' ' && rest[j] != '\t' && rest[j] != ',' && rest[j] != '\r') ++j;
				if (j > i && rest.substr(i, j - i) == want) {
					return key;
				}
				i = j;
			}
		}
	}
	return "";
}

std::vector<std::string> fpga_project_settings::detect_himbaechel_xilinx_chipdbs(
    std::string_view project_root,
    std::string_view himbaechel_bin)
{
	std::vector<std::string> found;
	std::set<std::string> seen;
	std::error_code ec;

	auto add_file = [&](const fs::path &p) {
		if (!fs::is_regular_file(p, ec)) {
			ec.clear();
			return;
		}
		fs::path canon = fs::weakly_canonical(p, ec);
		if (ec) {
			canon = p;
			ec.clear();
		}
		if (seen.insert(canon.string()).second) {
			found.push_back(canon.string());
		}
	};

	std::vector<fs::path> search_dirs;
	if (!project_root.empty()) {
		search_dirs.emplace_back(project_root);
	}
	if (const char *home = std::getenv("HOME"); home && *home) {
		search_dirs.push_back(fs::path(home) / ".local" / "share" / "nextpnr" / "himbaechel" / "xilinx");
	}
	if (!himbaechel_bin.empty()) {
		fs::path bin_dir = fs::path(himbaechel_bin).parent_path();
		if (!bin_dir.empty()) {
			search_dirs.push_back(bin_dir.parent_path() / "share" / "nextpnr" / "himbaechel" / "xilinx");
		}
	}
	search_dirs.emplace_back("/usr/local/share/nextpnr/himbaechel/xilinx");
	search_dirs.emplace_back("/usr/share/nextpnr/himbaechel/xilinx");

	for (const auto &dir : search_dirs) {
		if (!fs::is_directory(dir, ec)) {
			ec.clear();
			continue;
		}
		for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
			if (!entry.is_regular_file(ec)) {
				ec.clear();
				continue;
			}
			std::string low = entry.path().filename().string();
			for (char &c : low) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			if (low.starts_with("chipdb-xc7") && low.ends_with(".bin")) {
				add_file(entry.path());
			}
		}
		ec.clear();
	}

	std::sort(found.begin(), found.end());
	return found;
}

std::string fpga_project_settings::resolve_himbaechel_xilinx_device(std::string_view device, std::string_view package)
{
	std::string dev(device);
	for (char &c : dev) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	if (dev.starts_with("chipdb-")) {
		dev = dev.substr(7);
	}
	if (dev.ends_with(".bin")) {
		dev = dev.substr(0, dev.size() - 4);
	}

	std::string pkg(package);
	for (char &c : pkg) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}

	// Normalize shorthand device names (e.g. "a100t" / "100t" -> "xc7a100t")
	if (!dev.starts_with("xc7")) {
		if ((dev.starts_with("a") || dev.starts_with("s") || dev.starts_with("z")) && dev.size() >= 3 &&
		    std::isdigit(static_cast<unsigned char>(dev[1]))) {
			dev = "xc7" + dev;
		} else if (!dev.empty() && std::isdigit(static_cast<unsigned char>(dev[0])) && dev.ends_with("t")) {
			dev = "xc7a" + dev;
		} else {
			// Empty or leftover non-Xilinx device (e.g. "85k" from ECP5 config)
			dev = "xc7a100t";
		}
	}

	// If already a full part name with package & speed grade (e.g. "xc7a100tcsg324-1"), validate & return it
	auto is_safe_part = [](std::string_view s) {
		if (s.empty() || s.size() > 32) return false;
		for (char c : s) {
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') return false;
		}
		return true;
	};
	if (dev.find('-') != std::string::npos && is_safe_part(dev)) {
		return dev;
	}

	// Combine die + explicit package if provided (e.g. device="xc7a100t", package="fgg484-1" or "fgg484")
	if (!pkg.empty() && is_safe_part(pkg) && is_safe_part(dev)) {
		std::string combined = dev + pkg;
		if (combined.find('-') == std::string::npos) {
			combined += "-1";
		}
		return combined;
	}

	// Default common package + speed grade per Xilinx 7-Series die
	if (dev == "xc7a100t") return "xc7a100tcsg324-1";
	if (dev == "xc7a50t") return "xc7a50tcsg324-1";
	if (dev == "xc7a35t") return "xc7a35tcpg236-1";
	if (dev == "xc7a200t") return "xc7a200tfbg484-1";
	if (dev == "xc7s50") return "xc7s50csga324-1";
	if (dev == "xc7z010") return "xc7z010clg400-1";
	if (dev == "xc7z020") return "xc7z020clg400-1";
	if (is_safe_part(dev) && dev.size() > 8) {
		return dev + "-1";
	}
	return "xc7a100tcsg324-1";
}

bool fpga_project_settings::generate_himbaechel_autopins_script(std::string_view out_py_path)
{
	std::ofstream ofs{std::string(out_py_path), std::ios::binary | std::ios::trunc};
	if (!ofs) {
		return false;
	}
	// Assign free single-ended IOB33.PAD BELs and LVCMOS33 to any unconstrained top-level I/O buffers.
	// Respects any explicit BEL/LOC/PACKAGE_PIN/IOSTANDARD attributes already set via XDC.
	ofs << "pads = [b for b in ctx.getBels() if ctx.getBelType(b) == 'PAD' and '.IOB33.PAD' in str(b)]\n"
	       "idx = 0\n"
	       "for name, cell in ctx.cells:\n"
	       "    if cell.type in ('$nextpnr_ibuf', '$nextpnr_obuf', '$nextpnr_iobuf'):\n"
	       "        if 'BEL' not in cell.attrs and 'LOC' not in cell.attrs and 'PACKAGE_PIN' not in cell.attrs:\n"
	       "            if idx < len(pads):\n"
	       "                cell.setAttr('BEL', str(pads[idx]))\n"
	       "                idx += 1\n"
	       "        if 'IOSTANDARD' not in cell.attrs:\n"
	       "            cell.setAttr('IOSTANDARD', 'LVCMOS33')\n";
	return static_cast<bool>(ofs);
}

std::vector<std::string> fpga_project_settings::find_yosys_xilinx_cell_libs(std::string_view yosys_bin)
{
	std::vector<std::string> libs;
	std::error_code ec;
	std::vector<fs::path> share_dirs;

	if (!yosys_bin.empty()) {
		fs::path ypath(yosys_bin);
		fs::path canon = fs::weakly_canonical(ypath, ec);
		if (!ec) ypath = canon;
		ec.clear();
		if (ypath.has_parent_path()) {
			fs::path bin_dir = ypath.parent_path();
			if (bin_dir.has_parent_path()) {
				share_dirs.push_back(bin_dir.parent_path() / "share" / "yosys" / "xilinx");
			}
		}
	}
	share_dirs.emplace_back("/usr/local/share/yosys/xilinx");
	share_dirs.emplace_back("/usr/share/yosys/xilinx");

	for (const auto &dir : share_dirs) {
		fs::path sim_v = dir / "cells_sim.v";
		fs::path xtra_v = dir / "cells_xtra.v";
		if (fs::is_regular_file(sim_v, ec)) {
			libs.push_back(sim_v.string());
			if (fs::is_regular_file(xtra_v, ec)) {
				libs.push_back(xtra_v.string());
			}
			return libs;
		}
		ec.clear();
	}
	return libs;
}

std::string_view fpga_project_settings::yosys_xilinx_pre_read_cmd(std::string_view target) noexcept
{
	return is_xc7_target(target)
	           ? std::string_view("read_verilog -lib -specify +/xilinx/cells_sim.v; ")
	           : std::string_view{};
}

std::string fpga_project_settings::yosys_xilinx_slang_flags(std::string_view target, std::string_view yosys_bin)
{
	if (!is_xc7_target(target)) {
		return "";
	}
	std::string out = " -Wno-undefined-param-override";

	// Locate cells_xtra.v next to yosys and generate a cached copy without `parameter real` lines
	// (read_slang errors when converting `real` blackbox parameters to RTLIL bitvectors).
	std::string xtra_path;
	for (const auto &lib : find_yosys_xilinx_cell_libs(yosys_bin)) {
		if (lib.ends_with("cells_xtra.v")) {
			xtra_path = lib;
			break;
		}
	}
	if (xtra_path.empty()) {
		return out;
	}

	std::error_code ec;
	fs::path cache_dir(fs_utils::get_project_tmp_dir());
	if (cache_dir.empty()) {
		cache_dir = fs::temp_directory_path(ec);
		ec.clear();
	}
	fs::create_directories(cache_dir, ec);
	ec.clear();
	const fs::path slang_xtra = cache_dir / "yosys_xilinx_cells_xtra_slang.v";

	const std::string expected_header = std::format("// turbostar-source: {}", xtra_path);
	bool need_gen = !fs::is_regular_file(slang_xtra, ec);
	if (!need_gen) {
		std::ifstream hdr_in(slang_xtra);
		std::string first_line;
		if (!std::getline(hdr_in, first_line) || first_line != expected_header) {
			need_gen = true;
		}
	}
	if (!need_gen) {
		auto src_t = fs::last_write_time(xtra_path, ec);
		auto dst_t = fs::last_write_time(slang_xtra, ec);
		if (!ec && src_t > dst_t) {
			need_gen = true;
		}
		ec.clear();
	}
	if (need_gen) {
		std::ifstream ifs(xtra_path);
		if (ifs.is_open()) {
			const fs::path tmp_out = cache_dir / std::format("yosys_xilinx_cells_xtra_slang.{}.tmp",
			                                                 static_cast<long>(getpid()));
			std::ofstream ofs(tmp_out, std::ios::binary | std::ios::trunc);
			ofs << expected_header << "\n";
			std::string line;
			while (std::getline(ifs, line)) {
				if (line.find("parameter real ") != std::string::npos) {
					continue;
				}
				ofs << line << "\n";
			}
			ofs.close();
			if (ofs) {
				fs::rename(tmp_out, slang_xtra, ec);
				ec.clear();
			} else {
				fs::remove(tmp_out, ec);
				ec.clear();
			}
		}
	}

	std::string quoted_xtra, qerr;
	if (fs::is_regular_file(slang_xtra, ec) && quote_yosys_path(slang_xtra.string(), quoted_xtra, qerr)) {
		out += " -v " + quoted_xtra;
		static constexpr const char *kXc7BlackboxPrims[] = {
		    "PLLE2_BASE", "PLLE2_ADV", "MMCME2_BASE", "MMCME2_ADV",
		    "ISERDESE2",  "OSERDESE2", "IDELAYE2",    "ODELAYE2",   "IDELAYCTRL",
		    "IOBUFDS",    "OBUFDS",    "IBUFDS",      "IBUFDS_DIFF_OUT", "OBUFTDS",
		    "ODDR",       "IDDR",      "IDDR_2CLK",
		    "BUFGCE",     "BUFGCTRL",  "BUFH",        "BUFHCE",     "BUFIO", "BUFR", "BUFMR",
		    "STARTUPE2",  "BSCANE2",   "DNA_PORT",    "EFUSE_USR",  "ICAPE2", "XADC",
		};
		for (const char *prim : kXc7BlackboxPrims) {
			out += " --blackboxed-module ";
			out += prim;
		}
	}
	return out;
}

std::string fpga_project_settings::yosys_xilinx_real_param_setparam_cmd(
    std::string_view target,
    std::span<const std::string> source_files)
{
	if (!is_xc7_target(target) || source_files.empty()) {
		return "";
	}

	auto is_ident_char = [](unsigned char c) noexcept {
		return std::isalnum(c) != 0 || c == '_' || c == '$';
	};
	auto is_xc7_real_prim = [](std::string_view tok) noexcept {
		return tok == "PLLE2_BASE" || tok == "PLLE2_ADV" ||
		       tok == "MMCME2_BASE" || tok == "MMCME2_ADV" ||
		       tok == "IDELAYE2" || tok == "ODELAYE2";
	};
	auto is_xc7_real_param = [](std::string_view p) noexcept {
		return p == "CLKFBOUT_MULT_F" || p == "CLKFBOUT_PHASE" ||
		       p == "CLKIN1_PERIOD" || p == "CLKIN2_PERIOD" ||
		       p == "CLKOUT0_DIVIDE_F" ||
		       p == "CLKOUT0_DUTY_CYCLE" || p == "CLKOUT1_DUTY_CYCLE" ||
		       p == "CLKOUT2_DUTY_CYCLE" || p == "CLKOUT3_DUTY_CYCLE" ||
		       p == "CLKOUT4_DUTY_CYCLE" || p == "CLKOUT5_DUTY_CYCLE" ||
		       p == "CLKOUT6_DUTY_CYCLE" ||
		       p == "CLKOUT0_PHASE" || p == "CLKOUT1_PHASE" ||
		       p == "CLKOUT2_PHASE" || p == "CLKOUT3_PHASE" ||
		       p == "CLKOUT4_PHASE" || p == "CLKOUT5_PHASE" ||
		       p == "CLKOUT6_PHASE" ||
		       p == "REF_JITTER1" || p == "REF_JITTER2" ||
		       p == "REFCLK_FREQUENCY";
	};
	auto parse_clean_real_literal = [](std::string_view raw) -> std::string {
		// Trim whitespace
		size_t b = 0;
		size_t e = raw.size();
		while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
		while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
		std::string_view s = raw.substr(b, e - b);
		if (s.empty()) {
			return "";
		}
		std::string clean;
		clean.reserve(s.size());
		size_t i = 0;
		if (s[i] == '+' || s[i] == '-') {
			clean.push_back(s[i++]);
		}
		bool saw_digit = false;
		bool saw_dot = false;
		bool saw_exp = false;
		while (i < s.size()) {
			char c = s[i++];
			if (c == '_') {
				continue;
			}
			if (std::isdigit(static_cast<unsigned char>(c))) {
				saw_digit = true;
				clean.push_back(c);
			} else if (c == '.' && !saw_dot && !saw_exp) {
				saw_dot = true;
				clean.push_back(c);
			} else if ((c == 'e' || c == 'E') && saw_digit && !saw_exp) {
				saw_exp = true;
				saw_digit = false;
				clean.push_back(c);
				if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
					clean.push_back(s[i++]);
				}
			} else {
				return "";
			}
		}
		if (!saw_digit) {
			return "";
		}
		return clean;
	};

	std::string out;
	std::set<std::string> emitted;
	for (const auto &src_path : source_files) {
		std::ifstream ifs(src_path, std::ios::binary);
		if (!ifs.is_open()) {
			continue;
		}
		std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
		if (raw.find("PLLE2_") == std::string::npos &&
		    raw.find("MMCME2_") == std::string::npos &&
		    raw.find("IDELAYE2") == std::string::npos &&
		    raw.find("ODELAYE2") == std::string::npos) {
			continue;
		}

		// Strip // and /* ... */ comments while preserving string literals
		std::string clean;
		clean.reserve(raw.size());
		for (size_t i = 0; i < raw.size();) {
			if (raw[i] == '"') {
				clean.push_back(raw[i++]);
				while (i < raw.size()) {
					if (raw[i] == '\\' && i + 1 < raw.size()) {
						clean.push_back(raw[i++]);
						clean.push_back(raw[i++]);
					} else if (raw[i] == '"') {
						clean.push_back(raw[i++]);
						break;
					} else {
						clean.push_back(raw[i++]);
					}
				}
			} else if (i + 1 < raw.size() && raw[i] == '/' && raw[i + 1] == '/') {
				i += 2;
				while (i < raw.size() && raw[i] != '\n') ++i;
			} else if (i + 1 < raw.size() && raw[i] == '/' && raw[i + 1] == '*') {
				i += 2;
				while (i + 1 < raw.size() && !(raw[i] == '*' && raw[i + 1] == '/')) ++i;
				if (i + 1 < raw.size()) i += 2;
				clean.push_back(' ');
			} else {
				clean.push_back(raw[i++]);
			}
		}

		auto skip_ws = [&](size_t &pos) {
			while (pos < clean.size() && std::isspace(static_cast<unsigned char>(clean[pos]))) {
				++pos;
			}
		};

		for (size_t i = 0; i < clean.size();) {
			if (!is_ident_char(static_cast<unsigned char>(clean[i]))) {
				++i;
				continue;
			}
			size_t tok_start = i;
			while (i < clean.size() && is_ident_char(static_cast<unsigned char>(clean[i]))) {
				++i;
			}
			std::string_view prim(clean.data() + tok_start, i - tok_start);
			if (!is_xc7_real_prim(prim)) {
				continue;
			}
			size_t p = i;
			skip_ws(p);
			if (p >= clean.size() || clean[p] != '#') {
				continue;
			}
			++p;
			skip_ws(p);
			if (p >= clean.size() || clean[p] != '(') {
				continue;
			}
			const size_t param_body_start = p + 1;
			int depth = 1;
			++p;
			while (p < clean.size() && depth > 0) {
				if (clean[p] == '(') ++depth;
				else if (clean[p] == ')') --depth;
				++p;
			}
			if (depth != 0) {
				continue;
			}
			const size_t param_body_end = p - 1;
			skip_ws(p);
			if (p >= clean.size() || !is_ident_char(static_cast<unsigned char>(clean[p]))) {
				continue;
			}
			const size_t inst_start = p;
			while (p < clean.size() && is_ident_char(static_cast<unsigned char>(clean[p]))) {
				++p;
			}
			std::string_view inst_name(clean.data() + inst_start, p - inst_start);
			if (!is_valid_verilog_identifier(inst_name)) {
				continue;
			}

			// Parse .PARAM(VAL) pairs inside param_body
			size_t q = param_body_start;
			while (q < param_body_end) {
				if (clean[q] != '.') {
					++q;
					continue;
				}
				++q;
				skip_ws(q);
				const size_t pname_start = q;
				while (q < param_body_end && is_ident_char(static_cast<unsigned char>(clean[q]))) {
					++q;
				}
				std::string_view pname(clean.data() + pname_start, q - pname_start);
				skip_ws(q);
				if (q >= param_body_end || clean[q] != '(') {
					continue;
				}
				const size_t val_start = q + 1;
				int vdepth = 1;
				++q;
				while (q < param_body_end && vdepth > 0) {
					if (clean[q] == '(') ++vdepth;
					else if (clean[q] == ')') --vdepth;
					++q;
				}
				if (vdepth != 0) {
					break;
				}
				const size_t val_end = q - 1;
				if (!is_xc7_real_param(pname)) {
					continue;
				}
				std::string lit = parse_clean_real_literal(
				    std::string_view(clean.data() + val_start, val_end - val_start));
				if (lit.empty()) {
					continue;
				}
				std::string cmd = std::format(
				    "setparam -set {} \"{}\" */c:{} */c:*.{} %u */t:{} %i; ",
				    pname, lit, inst_name, inst_name, prim);
				if (emitted.insert(cmd).second) {
					out += cmd;
				}
			}
			i = p;
		}
	}
	return out;
}

bool fpga_project_settings::resolve_prjxray_family_db(
    std::string_view db_root,
    std::string_view part,
    std::string &out_family_db,
    std::string &out_part_yaml)
{
	out_family_db.clear();
	out_part_yaml.clear();
	if (db_root.empty() || part.empty()) {
		return false;
	}
	std::string lower_part;
	lower_part.reserve(part.size());
	for (unsigned char c : part) {
		lower_part.push_back(static_cast<char>(std::tolower(c)));
	}
	std::string_view family = "artix7";
	if (lower_part.starts_with("xc7s")) {
		family = "spartan7";
	} else if (lower_part.starts_with("xc7z")) {
		family = "zynq7";
	} else if (lower_part.starts_with("xc7k")) {
		family = "kintex7";
	}

	std::error_code ec;
	fs::path base(db_root);
	std::vector<fs::path> candidates;
	// If db_root already points at the family directory (e.g. .../prjxray-db/artix7), check it first
	candidates.push_back(base);
	candidates.push_back(base / family);

	for (const auto &fam_dir : candidates) {
		fs::path part_yaml = fam_dir / lower_part / "part.yaml";
		if (fs::is_regular_file(part_yaml, ec)) {
			out_family_db = fam_dir.string();
			out_part_yaml = part_yaml.string();
			return true;
		}
		ec.clear();
	}
	return false;
}

std::vector<std::string> fpga_project_settings::expand_extra_sources(
    std::string_view project_root,
    std::span<const std::string> extra_sources)
{
	std::vector<std::string> result;
	if (extra_sources.empty()) {
		return result;
	}
	std::error_code ec;
	fs::path root = fs::weakly_canonical(fs::path(project_root.empty() ? "." : project_root), ec);
	if (ec) {
		root = fs::path(project_root.empty() ? "." : project_root);
		ec.clear();
	}

	std::set<std::string> seen;
	auto add_rtl_file = [&](const fs::path &p) {
		fs::path canon = fs::weakly_canonical(p, ec);
		if (ec || !fs::is_regular_file(canon, ec)) {
			ec.clear();
			return;
		}
		// Enforce workspace boundary so extra_sources cannot escape project_root
		if (!fs_utils::is_path_within_root(canon, root)) {
			return;
		}
		std::string ext = canon.extension().string();
		for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (ext != ".sv" && ext != ".v") {
			return;
		}
		if (seen.insert(canon.string()).second) {
			result.push_back(canon.string());
		}
	};

	for (const auto &entry : extra_sources) {
		if (entry.empty()) continue;
		fs::path raw(entry);
		fs::path cand = raw.is_absolute() ? raw : (root / raw);
		if (fs::is_regular_file(cand, ec)) {
			add_rtl_file(cand);
			continue;
		}
		ec.clear();
		if (fs::is_directory(cand, ec)) {
			std::vector<fs::path> dir_files;
			for (auto it = fs::recursive_directory_iterator(
			         cand, fs::directory_options::skip_permission_denied, ec);
			     !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
				if (it->is_directory(ec)) {
					std::string dn = it->path().filename().string();
					if (!dn.empty() && dn[0] == '.') {
						it.disable_recursion_pending();
					}
					continue;
				}
				if (it->is_regular_file(ec)) {
					dir_files.push_back(it->path());
				}
			}
			ec.clear();
			std::sort(dir_files.begin(), dir_files.end());
			for (const auto &f : dir_files) {
				add_rtl_file(f);
			}
		}
		ec.clear();
	}
	return result;
}

std::string fpga_project_settings::format_xdc_unsupported_hints(std::string_view pnr_output)
{
	if (pnr_output.empty()) {
		return "";
	}
	std::vector<std::string> xdc_lines;
	std::set<std::string> seen;
	size_t pos = 0;
	while (pos < pnr_output.size()) {
		size_t nl = pnr_output.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos)
		                            ? pnr_output.substr(pos)
		                            : pnr_output.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? pnr_output.size() : (nl + 1);
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
		if (line.empty()) continue;

		std::string low(line);
		for (char &c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		const bool is_warn_or_err =
		    (low.find("warning:") != std::string::npos || low.find("error:") != std::string::npos);
		if (!is_warn_or_err) continue;

		const bool is_xdc_related =
		    low.find("xdc") != std::string::npos ||
		    low.find("set_false_path") != std::string::npos ||
		    low.find("set_max_delay") != std::string::npos ||
		    low.find("set_multicycle_path") != std::string::npos ||
		    low.find("set_input_delay") != std::string::npos ||
		    low.find("set_output_delay") != std::string::npos ||
		    low.find("in_term") != std::string::npos ||
		    low.find("slew") != std::string::npos ||
		    low.find("diff_term") != std::string::npos ||
		    low.find("unrecognized constraint") != std::string::npos ||
		    low.find("unsupported constraint") != std::string::npos ||
		    low.find("unknown property") != std::string::npos ||
		    low.find("ignoring xdc") != std::string::npos;
		if (is_xdc_related && seen.insert(std::string(line)).second) {
			xdc_lines.emplace_back(line);
			if (xdc_lines.size() >= 8) break;
		}
	}
	if (xdc_lines.empty()) {
		return "";
	}
	std::string out = "> [!NOTE] **XDC Constraint Diagnostics (`nextpnr-himbaechel` / `nextpnr-xilinx`)**:\n"
	                  "> Open-source Xilinx PnR supports `PACKAGE_PIN` / `LOC`, `IOSTANDARD`, and `create_clock`; "
	                  "Vivado-only timing/IO directives (e.g. `set_false_path`, `IN_TERM`, `SLEW`, `DRIVE`) may be ignored or rejected:\n";
	for (const auto &l : xdc_lines) {
		out += std::format("> - `{}`\n", l);
	}
	out += "\n";
	return out;
}

std::vector<std::string> fpga_project_settings::detect_xilinx_chipdbs(std::string_view project_root)
{
	std::vector<std::string> found;
	std::set<std::string> seen;
	std::error_code ec;

	auto add_file = [&](const fs::path &p) {
		if (!fs::is_regular_file(p, ec)) {
			ec.clear();
			return;
		}
		fs::path canon = fs::weakly_canonical(p, ec);
		if (ec) {
			canon = p;
			ec.clear();
		}
		if (seen.insert(canon.string()).second) {
			found.push_back(canon.string());
		}
	};

	if (const char *env_cdb = std::getenv("NEXTPNR_XILINX_CHIPDB"); env_cdb && *env_cdb) {
		add_file(fs::path(env_cdb));
	}

	std::vector<fs::path> search_dirs;
	if (!project_root.empty()) {
		search_dirs.emplace_back(project_root);
	}
	if (const char *home = std::getenv("HOME"); home && *home) {
		search_dirs.push_back(fs::path(home) / ".local" / "share" / "nextpnr-xilinx");
		search_dirs.push_back(fs::path(home) / ".local" / "share" / "nextpnr" / "xilinx");
	}
	search_dirs.emplace_back("/usr/local/share/nextpnr-xilinx");
	search_dirs.emplace_back("/usr/share/nextpnr-xilinx");
	search_dirs.emplace_back("/usr/share/nextpnr/xilinx");

	for (const auto &dir : search_dirs) {
		if (!fs::is_directory(dir, ec)) {
			ec.clear();
			continue;
		}
		for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
			if (!entry.is_regular_file(ec)) {
				ec.clear();
				continue;
			}
			std::string low = entry.path().filename().string();
			for (char &c : low) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			if (low.ends_with(".bin") && (low.find("xc7") != std::string::npos || low.find("artix") != std::string::npos)) {
				add_file(entry.path());
			}
		}
		ec.clear();
	}

	std::sort(found.begin(), found.end());
	return found;
}

std::string fpga_project_settings::find_xilinx_chipdb(std::string_view device, std::string_view project_root)
{
	const auto chipdbs = detect_xilinx_chipdbs(project_root);
	if (chipdbs.empty()) {
		return "";
	}
	if (device.empty()) {
		return chipdbs.front();
	}

	std::string dev_low(device);
	for (char &c : dev_low) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	std::string dev_core = dev_low;
	if (!dev_core.starts_with("xc7")) {
		if (dev_core.starts_with("a") && dev_core.size() >= 3 && std::isdigit(static_cast<unsigned char>(dev_core[1]))) {
			dev_core = "xc7" + dev_core;
		} else if (!dev_core.empty() && std::isdigit(static_cast<unsigned char>(dev_core[0]))) {
			dev_core = "xc7a" + dev_core;
		}
	}
	std::string die_prefix = dev_core;
	if (size_t tpos = dev_core.find('t', 4); tpos != std::string::npos) {
		die_prefix = dev_core.substr(0, tpos + 1);
	}

	for (const auto &p : chipdbs) {
		std::string stem = fs::path(p).stem().string();
		for (char &c : stem) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (stem == dev_low || stem == dev_core) {
			return p;
		}
	}
	for (const auto &p : chipdbs) {
		std::string stem = fs::path(p).stem().string();
		for (char &c : stem) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (stem == die_prefix || stem.find(die_prefix) != std::string::npos) {
			return p;
		}
	}
	// If device is non-Xilinx (e.g. leftover "85k" from an ECP5 config), fall back to the first installed chipdb.
	if (!dev_core.starts_with("xc7")) {
		return chipdbs.front();
	}
	return "";
}

bool fpga_project_settings::generate_default_xilinx_xdc(std::string_view synth_json_path,
                                                        std::string_view top_module,
                                                        std::string_view out_xdc_path)
{
	std::ifstream ifs{std::string(synth_json_path), std::ios::binary};
	if (!ifs) {
		return false;
	}
	nlohmann::json j;
	try {
		ifs >> j;
	} catch (...) {
		return false;
	}
	if (!j.contains("modules") || !j["modules"].is_object()) {
		return false;
	}
	const auto &mods = j["modules"];
	const nlohmann::json *top_obj = nullptr;
	if (!top_module.empty() && mods.contains(std::string(top_module))) {
		top_obj = &mods.at(std::string(top_module));
	} else {
		for (const auto &[mname, mobj] : mods.items()) {
			(void)mname;
			if (mobj.is_object() && mobj.contains("attributes") && mobj["attributes"].is_object() &&
			    mobj["attributes"].contains("top")) {
				top_obj = &mobj;
				break;
			}
		}
		if (!top_obj && !mods.empty()) {
			top_obj = &mods.begin().value();
		}
	}
	if (!top_obj || !top_obj->contains("ports") || !(*top_obj)["ports"].is_object()) {
		return false;
	}

	std::ofstream ofs{std::string(out_xdc_path), std::ios::binary | std::ios::trunc};
	if (!ofs) {
		return false;
	}
	for (const auto &[pname, pinfo] : (*top_obj)["ports"].items()) {
		if (!pinfo.is_object() || !pinfo.contains("bits") || !pinfo["bits"].is_array()) {
			continue;
		}
		const size_t nbits = pinfo["bits"].size();
		if (nbits == 1) {
			ofs << std::format("set_property IOSTANDARD LVCMOS33 [get_ports {{{}}}]\n", pname);
		} else {
			for (size_t i = 0; i < nbits; ++i) {
				ofs << std::format("set_property IOSTANDARD LVCMOS33 [get_ports {{{}[{}]}}]\n", pname, i);
			}
		}
	}
	return ofs.good();
}

bool fpga_project_settings::is_valid_target(std::string_view untrusted_target) noexcept
{
	return untrusted_target == "ice40" || untrusted_target == "ecp5" || untrusted_target == "generic" ||
	       untrusted_target == "xilinx" || untrusted_target == "xc7" || untrusted_target == "artix7" ||
	       untrusted_target == "gowin" || is_asic_target(untrusted_target);
}

bool fpga_project_settings::format_safe_device_flag(std::string_view untrusted_device,
                                                    std::string &out_escaped,
                                                    std::string &out_error)
{
	out_escaped.clear();
	out_error.clear();
	if (untrusted_device.empty() || untrusted_device.size() > 128) {
		out_error = "Device name must be 1..128 characters";
		return false;
	}
	if (untrusted_device.find("..") != std::string_view::npos) {
		out_error = std::format("Unsafe '..' sequence in device '{}'", untrusted_device);
		return false;
	}
	for (unsigned char c : untrusted_device) {
		if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') {
			out_error = std::format("Disallowed character in device '{}'", untrusted_device);
			return false;
		}
	}
	std::string flag = untrusted_device.starts_with("-")
	                       ? std::string(untrusted_device)
	                       : std::format("--{}", untrusted_device);
	out_escaped = fs_utils::escape_shell_arg(flag);
	return true;
}

bool fpga_project_settings::format_safe_package_flag(std::string_view untrusted_package,
                                                     std::string &out_escaped,
                                                     std::string &out_error)
{
	out_escaped.clear();
	out_error.clear();
	if (untrusted_package.empty() || untrusted_package.size() > 128) {
		out_error = "Package name must be 1..128 characters";
		return false;
	}
	// Tokenize on spaces/tabs only (reject newlines/control chars)
	std::vector<std::string_view> tokens;
	size_t pos = 0;
	while (pos < untrusted_package.size()) {
		while (pos < untrusted_package.size() && (untrusted_package[pos] == ' ' || untrusted_package[pos] == '\t')) {
			++pos;
		}
		if (pos >= untrusted_package.size()) {
			break;
		}
		size_t end = pos;
		while (end < untrusted_package.size() && untrusted_package[end] != ' ' && untrusted_package[end] != '\t') {
			++end;
		}
		tokens.push_back(untrusted_package.substr(pos, end - pos));
		pos = end;
	}
	if (tokens.empty() || tokens.size() > 2) {
		out_error = std::format("Invalid package specification '{}'", untrusted_package);
		return false;
	}
	for (std::string_view tok : tokens) {
		if (tok.find("..") != std::string_view::npos) {
			out_error = std::format("Unsafe '..' sequence in package '{}'", tok);
			return false;
		}
		for (unsigned char c : tok) {
			if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') {
				out_error = std::format("Disallowed character in package '{}'", tok);
				return false;
			}
		}
	}
	if (tokens.size() == 1 && !tokens[0].starts_with("-")) {
		out_escaped = std::format("--package {}", fs_utils::escape_shell_arg(tokens[0]));
	} else {
		for (std::string_view tok : tokens) {
			if (!out_escaped.empty()) {
				out_escaped.push_back(' ');
			}
			out_escaped += fs_utils::escape_shell_arg(tok);
		}
	}
	return true;
}

bool fpga_project_settings::format_safe_yosys_args(std::string_view untrusted_args,
                                                   std::string &out_safe,
                                                   std::string &out_error)
{
	out_safe.clear();
	out_error.clear();
	size_t pos = 0;
	while (pos < untrusted_args.size()) {
		while (pos < untrusted_args.size() && (untrusted_args[pos] == ' ' || untrusted_args[pos] == '\t')) {
			++pos;
		}
		if (pos >= untrusted_args.size()) {
			break;
		}
		size_t end = pos;
		while (end < untrusted_args.size() && untrusted_args[end] != ' ' && untrusted_args[end] != '\t') {
			++end;
		}
		std::string_view tok = untrusted_args.substr(pos, end - pos);
		if (tok.find("..") != std::string_view::npos) {
			out_error = std::format("Unsafe '..' sequence in Yosys argument '{}'", tok);
			return false;
		}
		for (unsigned char c : tok) {
			bool ok = std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '=';
			if (!ok) {
				out_error = std::format("Disallowed character in Yosys argument '{}'", tok);
				return false;
			}
		}
		if (!out_safe.empty()) {
			out_safe.push_back(' ');
		}
		out_safe.append(tok);
		pos = end;
	}
	return true;
}

bool fpga_project_settings::quote_yosys_path(std::string_view path, std::string &out_quoted, std::string &out_error)
{
	out_quoted.clear();
	out_error.clear();
	if (path.empty()) {
		out_error = "Empty path for Yosys script";
		return false;
	}
	bool has_space = false;
	for (unsigned char c : path) {
		if (c == '"' || c == '\'' || c == '\n' || c == '\r' || c == '\0' || c == ';' || c == '`' || c == '$' ||
		    c == '!') {
			out_error = "Disallowed control or quote character in Yosys path";
			return false;
		}
		if (c == ' ' || c == '\t') {
			has_space = true;
		}
	}
	// Only quote paths containing whitespace; Yosys plugins such as `read_slang`
	// treat literal surrounding double quotes as part of the filename.
	out_quoted = has_space ? std::format("\"{}\"", path) : std::string(path);
	return true;
}

std::vector<std::string> fpga_project_settings::collect_include_dirs(std::string_view project_root,
                                                                     std::string_view sv_path,
                                                                     std::span<const std::string> source_files)
{
	std::vector<std::string> dirs;
	std::set<std::string> seen;
	constexpr size_t kMaxIncludeDirs = 32;

	auto add_dir = [&](const fs::path &p) {
		if (dirs.size() >= kMaxIncludeDirs || p.empty()) {
			return;
		}
		std::error_code ec;
		if (!fs::is_directory(p, ec)) {
			return;
		}
		fs::path canon = fs::weakly_canonical(p, ec);
		std::string s = ec ? p.lexically_normal().string() : canon.string();
		if (!s.empty() && seen.insert(s).second) {
			dirs.push_back(std::move(s));
		}
	};

	const fs::path root_p(project_root);
	add_dir(root_p);

	fs::path sv_dir;
	if (!sv_path.empty()) {
		fs::path cand(sv_path);
		sv_dir = cand.is_absolute() ? cand : (root_p / cand);
		add_dir(sv_dir);

		// Discover subdirectories under sv_path that contain .vh or .svh headers (bounded depth).
		std::error_code ec;
		if (fs::is_directory(sv_dir, ec)) {
			std::set<fs::path> header_dirs;
			fs::recursive_directory_iterator it(sv_dir, fs::directory_options::skip_permission_denied, ec);
			for (fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
				if (it.depth() > 4) {
					it.disable_recursion_pending();
					continue;
				}
				const std::string fname = it->path().filename().string();
				if (it->is_directory(ec)) {
					if ((!fname.empty() && fname.front() == '.') || fname == "build" || fname == "obj_dir") {
						it.disable_recursion_pending();
					}
					continue;
				}
				if (it->is_regular_file(ec)) {
					const std::string ext = it->path().extension().string();
					if (ext == ".vh" || ext == ".svh") {
						header_dirs.insert(it->path().parent_path());
					}
				}
			}
			for (const auto &hd : header_dirs) {
				add_dir(hd);
			}
		}
	}

	for (const auto &src : source_files) {
		if (src.empty()) {
			continue;
		}
		fs::path sp(src);
		if (!sp.is_absolute() && !root_p.empty()) {
			sp = root_p / sp;
		}
		add_dir(sp.parent_path());
	}

	return dirs;
}

std::string fpga_project_settings::format_yosys_include_flags(std::span<const std::string> include_dirs)
{
	std::string out;
	for (const auto &dir : include_dirs) {
		if (dir.empty()) {
			continue;
		}
		std::string quoted;
		std::string err;
		if (quote_yosys_path(std::format("-I{}", dir), quoted, err)) {
			out += " " + quoted;
		}
	}
	return out;
}

yosys_slang_mode fpga_project_settings::yosys_detect_slang_mode(std::string_view yosys_bin)
{
	if (yosys_bin.empty()) {
		return yosys_slang_mode::none;
	}
	static std::mutex cache_mutex;
	static std::map<std::string, yosys_slang_mode> cache;
	std::string key(yosys_bin);
	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		if (auto it = cache.find(key); it != cache.end()) {
			return it->second;
		}
	}

	// 1. Check built-in `read_slang` first (Yosys 0.72+ / oss-cad-suite 2026+ integrates slang natively
	//    and no longer ships `plugins/slang.so`, so `-m slang` fails on those builds).
	std::string builtin_cmd = fs_utils::format_command(
		"{} -q -p \"help read_slang\" >/dev/null 2>&1 && echo SLANG_BUILTIN",
		key
	);
	std::string builtin_out = fs_utils::execute_command_sync(builtin_cmd, 10);
	yosys_slang_mode mode = yosys_slang_mode::none;
	if (builtin_out.find("SLANG_BUILTIN") != std::string::npos) {
		mode = yosys_slang_mode::builtin;
	} else {
		// 2. Fallback: older oss-cad-suite builds ship `read_slang` as a loadable plugin (`-m slang`).
		std::string plugin_cmd = fs_utils::format_command(
			"{} -m slang -q -p \"help read_slang\" >/dev/null 2>&1 && echo SLANG_PLUGIN",
			key
		);
		std::string plugin_out = fs_utils::execute_command_sync(plugin_cmd, 10);
		if (plugin_out.find("SLANG_PLUGIN") != std::string::npos) {
			mode = yosys_slang_mode::plugin;
		}
	}

	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		cache[key] = mode;
	}
	return mode;
}

bool fpga_project_settings::yosys_supports_slang(std::string_view yosys_bin)
{
	return yosys_detect_slang_mode(yosys_bin) != yosys_slang_mode::none;
}

std::string_view fpga_project_settings::yosys_slang_cli_flag(std::string_view yosys_bin)
{
	return (yosys_detect_slang_mode(yosys_bin) == yosys_slang_mode::plugin) ? " -m slang" : "";
}

std::string_view fpga_project_settings::yosys_slang_script_prefix(std::string_view yosys_bin)
{
	return (yosys_detect_slang_mode(yosys_bin) == yosys_slang_mode::plugin) ? "plugin -i slang\n" : "";
}

bool fpga_project_settings::yosys_prep_supports_formal(std::string_view yosys_bin)
{
	if (yosys_bin.empty()) {
		return false;
	}
	static std::mutex cache_mutex;
	static std::map<std::string, bool> cache;
	std::string key(yosys_bin);
	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		if (auto it = cache.find(key); it != cache.end()) {
			return it->second;
		}
	}

	std::string cmd = fs_utils::format_command("{} -p \"help prep\" 2>&1", key);
	std::string out = fs_utils::execute_command_sync(cmd, 10);
	const bool supported = (out.find("    -formal") != std::string::npos);

	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		cache[key] = supported;
	}
	return supported;
}

bool fpga_project_settings::verilator_supports_covergroups(std::string_view verilator_bin)
{
	if (verilator_bin.empty()) {
		return false;
	}
	static std::mutex cache_mutex;
	static std::map<std::string, bool> cache;
	std::string key(verilator_bin);
	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		if (auto it = cache.find(key); it != cache.end()) {
			return it->second;
		}
	}

	// Probe via a tiny temporary .sv file (works inside systemd-run PrivateTmp=true as well)
	std::string probe_cmd = fs_utils::format_command(
		"f=$(mktemp /tmp/vlt_cg_XXXXXX.sv) && "
		"printf 'module _cg_probe; logic x; covergroup cg; cp: coverpoint x {{ bins b0 = {{0}}; }} endgroup cg c = new(); endmodule\\n' > \"$f\" && "
		"{} --lint-only --coverage-user \"$f\" >/dev/null 2>&1 && echo CG_OK; rm -f \"$f\"",
		key
	);
	std::string probe_out = fs_utils::execute_command_sync(probe_cmd, 5);
	const bool supported = (probe_out.find("CG_OK") != std::string::npos);

	{
		std::lock_guard<std::mutex> lock(cache_mutex);
		cache[key] = supported;
	}
	return supported;
}

bool fpga_project_settings::ensure_asic_sram_libmap_files(std::string &out_quoted_lib, std::string &out_quoted_bb)
{
	std::error_code ec;
	fs::path dir(fs_utils::get_project_tmp_dir());
	if (dir.empty() || dir.string().starts_with("/tmp/")) {
		std::string proj = fs_utils::get_project_dir();
		dir = fs::absolute(proj.empty() ? "." : proj, ec) / ".turbostar_tmp";
	}
	fs::create_directories(dir, ec);
	if (ec || ::access(dir.c_str(), W_OK) != 0) {
		return false;
	}

	const fs::path lib_path = dir / "turbostar_asic_sram_v1.txt";
	const fs::path bb_path = dir / "turbostar_asic_sram_bb_v1.v";

	if (!fs::exists(lib_path, ec)) {
		std::ofstream out(lib_path, std::ios::trunc);
		if (!out.is_open()) return false;
		out << R"LIB(ram block \TURBOSTAR_ASIC_SRAM_512X8_1RW {
  abits 9;
  width 8;
  byte 8;
  cost 90;
  init any;
  port srsw "A" {
    clock posedge;
    wrbe_separate;
  }
}
ram block \TURBOSTAR_ASIC_SRAM_512X8_1R1W {
  abits 9;
  width 8;
  byte 8;
  cost 100;
  init any;
  port sw "W" {
    clock posedge;
    wrbe_separate;
  }
  port sr "R" {
    clock posedge;
  }
}
ram block \TURBOSTAR_ASIC_SRAM_512X8_TDP {
  abits 9;
  width 8;
  byte 8;
  cost 120;
  init any;
  port srsw "A" {
    clock posedge;
    wrbe_separate;
  }
  port srsw "B" {
    clock posedge;
    wrbe_separate;
  }
}
)LIB";
	}
	if (!fs::exists(bb_path, ec)) {
		std::ofstream out(bb_path, std::ios::trunc);
		if (!out.is_open()) return false;
		out << R"BB((* blackbox *)
module TURBOSTAR_ASIC_SRAM_512X8_1RW #(parameter [4095:0] INIT = 4096'bx) (
  input PORT_A_CLK,
  input [8:0] PORT_A_ADDR,
  input PORT_A_WR_EN,
  input PORT_A_WR_BE,
  input [7:0] PORT_A_WR_DATA,
  output [7:0] PORT_A_RD_DATA
);
endmodule
(* blackbox *)
module TURBOSTAR_ASIC_SRAM_512X8_1R1W #(parameter [4095:0] INIT = 4096'bx) (
  input PORT_W_CLK,
  input [8:0] PORT_W_ADDR,
  input PORT_W_WR_EN,
  input PORT_W_WR_BE,
  input [7:0] PORT_W_WR_DATA,
  input PORT_R_CLK,
  input [8:0] PORT_R_ADDR,
  output [7:0] PORT_R_RD_DATA
);
endmodule
(* blackbox *)
module TURBOSTAR_ASIC_SRAM_512X8_TDP #(parameter [4095:0] INIT = 4096'bx) (
  input PORT_A_CLK,
  input [8:0] PORT_A_ADDR,
  input PORT_A_WR_EN,
  input PORT_A_WR_BE,
  input [7:0] PORT_A_WR_DATA,
  output [7:0] PORT_A_RD_DATA,
  input PORT_B_CLK,
  input [8:0] PORT_B_ADDR,
  input PORT_B_WR_EN,
  input PORT_B_WR_BE,
  input [7:0] PORT_B_WR_DATA,
  output [7:0] PORT_B_RD_DATA
);
endmodule
)BB";
	}

	std::string qerr;
	return quote_yosys_path(lib_path.string(), out_quoted_lib, qerr) &&
	       quote_yosys_path(bb_path.string(), out_quoted_bb, qerr);
}

std::string fpga_project_settings::build_yosys_fpga_synth_script(const yosys_synth_options &opts)
{
	// Open-source ASIC Liberty standard-cell synthesis (gf180mcu, sky130, ihp_sg13g2)
	if (is_asic_target(opts.target)) {
		if (opts.quoted_liberty_file.empty()) {
			return "";
		}
		const std::string top_opt = opts.top_module.empty() ? "" : std::format(" -top {}", opts.top_module);
		// Generic Yosys `synth` keeps hierarchy by default and accepts `-flatten` (not `-noflatten`).
		const std::string flat_opt = opts.no_flatten ? "" : " -flatten";
		const std::string extra_opt = opts.safe_yosys_args.empty() ? "" : std::format(" {}", opts.safe_yosys_args);
		const std::string abc_d = (opts.clock_period_ps > 0.0) ? std::format(" -D {:.0f}", opts.clock_period_ps) : "";

		std::string q_sram_lib, q_sram_bb;
		std::string synth_stage;
		if (ensure_asic_sram_libmap_files(q_sram_lib, q_sram_bb)) {
			// Strip FPGA-specific ram_style/rom_style attributes (e.g. `distributed`/`lutram`)
			// before `memory_libmap` so Yosys does not error with "no valid mapping found" when
			// there is no LUTRAM cell in the ASIC SRAM library; then intercept large sync-read
			// memories into blackbox 512x8 SRAM macro tiles before `memory_map` so behavioral
			// BRAMs (e.g. 256 KB RAM) do not explode into millions of FFs.
			synth_stage = std::format(
			    "synth{}{}{} -run :fine; "
			    "setattr -unset ram_style t:$mem_v2; setattr -unset rom_style t:$mem_v2; "
			    "setattr -unset syn_ramstyle t:$mem_v2; setattr -unset ramstyle t:$mem_v2; "
			    "memory_libmap -lib {}; read_verilog -lib {}; synth{}{}{} -run fine:",
			    flat_opt, extra_opt, top_opt, q_sram_lib, q_sram_bb, flat_opt, extra_opt, top_opt);
		} else {
			synth_stage = std::format("synth{}{}{}", flat_opt, extra_opt, top_opt);
		}
		// Run ABC with explicit fanout buffering (-N 16) and drive-strength sizing (upsize/dnsize)
		// so pre-PnR OpenSTA does not measure unbuffered 1x cells driving FO=500+ nets.
		const std::string core = std::format(
		    "{}; dfflibmap -liberty {}; abc -liberty {}{} -script "
		    "\"+strash;&get,-n;&fraig,-x;&put;scorr;dc2;dretime;strash;&get,-n;&dch,-f;&nf,{{D}};&put;buffer,-N,16;upsize,{{D}};dnsize,{{D}}\"; "
		    "opt_clean",
		    synth_stage, opts.quoted_liberty_file, opts.quoted_liberty_file, abc_d);
		if (opts.quoted_out_json.empty()) {
			return core;
		}
		if (opts.no_flatten) {
			return std::format("{}; flatten; opt_clean; {}write_json {}",
			                   core, opts.run_check ? "check; " : "", opts.quoted_out_json);
		}
		return std::format("{}; {}write_json {}", core, opts.run_check ? "check; " : "", opts.quoted_out_json);
	}

	std::string_view synth_cmd;
	std::string_view map_luts_replacement;
	std::string_view resume_label = "map_cells:";

	if (opts.target == "ecp5" || opts.target == "ECP5") {
		synth_cmd = "synth_ecp5";
		map_luts_replacement = "techmap -map +/lattice/latches_map.v; abc -lut 4; clean";
	} else if (opts.target == "ice40" || opts.target == "iCE40") {
		synth_cmd = "synth_ice40";
		map_luts_replacement =
		    "techmap -map +/ice40/latches_map.v; abc -lut 4; ice40_wrapcarry -unwrap; "
		    "techmap -map +/ice40/ff_map.v; clean; opt_lut -tech ice40";
	} else if (opts.target == "gowin" || opts.target == "Gowin") {
		synth_cmd = "synth_gowin";
		map_luts_replacement = "abc -lut 4; clean";
	} else if (opts.target == "xc7" || opts.target == "XC7" || opts.target == "artix7" ||
	           opts.target == "Artix-7" || opts.target == "xilinx") {
		synth_cmd = "synth_xilinx -family xc7";
		map_luts_replacement =
		    "opt_expr -mux_undef -noclkinv; abc -lut 6; clean; xilinx_srl -fixed -minlen 3; "
		    "techmap -map +/xilinx/lut_map.v -map +/xilinx/cells_map.v -D LUT_WIDTH=6; "
		    "xilinx_dffopt; opt_lut_ins -tech xilinx";
		resume_label = "finalize:";
	} else {
		return "";
	}

	std::string pass_flags;
	if (!opts.safe_yosys_args.empty()) {
		pass_flags += " ";
		pass_flags.append(opts.safe_yosys_args);
	}
	if (!opts.no_abc9 && pass_flags.find("-abc9") == std::string::npos &&
	    pass_flags.find("-noabc9") == std::string::npos) {
		pass_flags += " -abc9";
	}
	// `synth_xilinx` does NOT flatten by default (and rejects `-noflatten`); instead pass `-flatten`
	// when flat synthesis is requested. Lattice/Gowin passes flatten by default and take `-noflatten`.
	if (is_xc7_target(opts.target)) {
		if (!opts.no_flatten && pass_flags.find("-flatten") == std::string::npos) {
			pass_flags += " -flatten";
		}
	} else if (opts.no_flatten && pass_flags.find("-noflatten") == std::string::npos) {
		pass_flags += " -noflatten";
	}

	const std::string top_opt = opts.top_module.empty() ? "" : std::format(" -top {}", opts.top_module);
	const std::string base = std::format("{}{}{}", synth_cmd, pass_flags, top_opt);

	if (opts.quoted_out_json.empty()) {
		if (opts.no_abc9) {
			return std::format("{} -run :map_luts; {}; {} -run {}",
			                   base, map_luts_replacement, base, resume_label);
		}
		return base;
	}

	if (opts.no_abc9) {
		// Yosys 0.71+ removed -noabc9 (e.g. synth_ecp5 -> synth_lattice hardcodes abc9 inside map_luts).
		// Split around map_luts and run classic abc -lut {4,6} instead.
		if (opts.no_flatten) {
			return std::format("{} -run :map_luts; {}; {} -run {}; flatten; opt_clean; {}write_json {}",
			                   base, map_luts_replacement, base, resume_label,
			                   opts.run_check ? "check; " : "", opts.quoted_out_json);
		}
		return std::format("{} -run :map_luts; {}; {} -run {} -json {}{}",
		                   base, map_luts_replacement, base, resume_label,
		                   opts.quoted_out_json, opts.run_check ? "; check" : "");
	}

	if (opts.no_flatten) {
		return std::format("{}; flatten; opt_clean; {}write_json {}",
		                   base, opts.run_check ? "check; " : "", opts.quoted_out_json);
	}
	return std::format("{} -json {}{}", base, opts.quoted_out_json, opts.run_check ? "; check" : "");
}

fpga_system_tools fpga_project_settings::detect_system_tools(std::string_view configured_sby_path, bool probe_versions)
{
	fpga_system_tools tools;

	if (!configured_sby_path.empty()) {
		tools.sby_path = fs_utils::find_executable(configured_sby_path);
	}
	if (tools.sby_path.empty()) {
		tools.sby_path = fs_utils::find_executable("sby");
	}

	// If sby lives in an OSS CAD Suite bin directory not on PATH, also probe sibling binaries there
	fs::path sby_dir = tools.sby_path.empty() ? fs::path{} : fs::path(tools.sby_path).parent_path();
	auto find_eda_tool = [&](std::string_view exe) -> std::string {
		std::string p = fs_utils::find_executable(exe);
		if (!p.empty()) {
			return p;
		}
		if (!sby_dir.empty()) {
			std::error_code ec;
			fs::path cand = sby_dir / exe;
			if (fs::exists(cand, ec) && ::access(cand.c_str(), X_OK) == 0) {
				return cand.string();
			}
		}
		return "";
	};

	// Core simulation & lint toolchain
	tools.verilator_path = find_eda_tool("verilator");
	tools.verilator_coverage_path = find_eda_tool("verilator_coverage");
	tools.cxx_compiler_path = fs_utils::find_executable("g++");
	if (tools.cxx_compiler_path.empty()) {
		tools.cxx_compiler_path = fs_utils::find_executable("clang++");
	}
	tools.make_path = fs_utils::find_executable("make");
	tools.ccache_path = fs_utils::find_executable("ccache");

	// Synthesis & place-and-route toolchain
	tools.yosys_path = find_eda_tool("yosys");
	tools.nextpnr_ice40_path = find_eda_tool("nextpnr-ice40");
	tools.nextpnr_generic_path = find_eda_tool("nextpnr-generic");
	tools.nextpnr_ecp5_path = find_eda_tool("nextpnr-ecp5");
	tools.nextpnr_himbaechel_path = find_eda_tool("nextpnr-himbaechel");
	tools.nextpnr_himbaechel_xilinx_path = find_himbaechel_with_uarch("xilinx");
	tools.nextpnr_xilinx_path = find_eda_tool("nextpnr-xilinx");

	// Formal verification & equivalence
	tools.yosys_smtbmc_path = find_eda_tool("yosys-smtbmc");
	tools.eqy_path = find_eda_tool("eqy");

	if (!find_eda_tool("bitwuzla").empty()) {
		tools.available_smt_solvers.push_back("bitwuzla");
	}
	if (!find_eda_tool("yices-smt2").empty()) {
		tools.available_smt_solvers.push_back("yices");
	}
	if (!find_eda_tool("z3").empty()) {
		tools.available_smt_solvers.push_back("z3");
	}

	// Optional hardware-in-the-loop & ecosystem tools
	tools.icepack_path = find_eda_tool("icepack");
	tools.ecppack_path = find_eda_tool("ecppack");
	tools.xc7frames2bit_path = find_eda_tool("xc7frames2bit");
	tools.fasm2frames_path = find_eda_tool("fasm2frames");
	{
		std::error_code ec;
		const char *home = std::getenv("HOME");
		if (tools.fasm2frames_path.empty()) {
			std::vector<fs::path> f2f_cands;
			if (const char *env_xray = std::getenv("PRJXRAY_DIR"); env_xray && *env_xray) {
				f2f_cands.push_back(fs::path(env_xray) / "utils" / "fasm2frames.py");
			}
			if (home && *home) {
				f2f_cands.push_back(fs::path(home) / "git" / "prjxray" / "utils" / "fasm2frames.py");
				f2f_cands.push_back(fs::path(home) / ".local" / "share" / "prjxray" / "utils" / "fasm2frames.py");
			}
			f2f_cands.emplace_back("/usr/share/prjxray/utils/fasm2frames.py");
			f2f_cands.emplace_back("/usr/local/share/prjxray/utils/fasm2frames.py");
			for (const auto &c : f2f_cands) {
				if (fs::is_regular_file(c, ec)) {
					tools.fasm2frames_path = c.string();
					break;
				}
				ec.clear();
			}
		}
		std::vector<fs::path> db_cands;
		if (const char *env_db = std::getenv("PRJXRAY_DB"); env_db && *env_db) {
			db_cands.emplace_back(env_db);
		}
		if (const char *env_db_dir = std::getenv("PRJXRAY_DB_DIR"); env_db_dir && *env_db_dir) {
			db_cands.emplace_back(env_db_dir);
		}
		if (home && *home) {
			db_cands.push_back(fs::path(home) / "git" / "prjxray-db");
			db_cands.push_back(fs::path(home) / ".local" / "share" / "prjxray-db");
		}
		db_cands.emplace_back("/usr/share/prjxray/database");
		db_cands.emplace_back("/usr/local/share/prjxray/database");
		for (const auto &d : db_cands) {
			if (fs::is_directory(d, ec) &&
			    (fs::is_directory(d / "artix7", ec) || fs::is_directory(d / "spartan7", ec) ||
			     fs::is_directory(d / "zynq7", ec) || fs::is_regular_file(d / "settings.sh", ec) ||
			     d.filename() == "artix7" || d.filename() == "spartan7" || d.filename() == "zynq7")) {
				tools.prjxray_db_dir = d.string();
				break;
			}
			ec.clear();
		}
	}
	tools.openfpgaloader_path = find_eda_tool("openFPGALoader");
	tools.verible_lint_path = find_eda_tool("verible-verilog-lint");
	tools.svlint_path = find_eda_tool("svlint");
	tools.iverilog_path = find_eda_tool("iverilog");
	tools.cocotb_config_path = find_eda_tool("cocotb-config");

	// Open-source ASIC STA, PnR, & PDK ecosystem
	tools.opensta_path = find_eda_tool("sta");
	if (tools.opensta_path.empty()) {
		tools.opensta_path = find_eda_tool("opensta");
	}
	tools.openroad_path = find_eda_tool("openroad");
	tools.librelane_path = find_eda_tool("librelane");
	if (tools.librelane_path.empty()) {
		tools.librelane_path = find_eda_tool("openlane");
	}
	tools.magic_path = find_eda_tool("magic");
	tools.netgen_path = find_eda_tool("netgen");
	tools.available_pdks = detect_installed_pdks();

	if (!tools.nextpnr_ice40_path.empty()) {
		tools.available_targets.push_back("ice40");
	}
	if (!tools.nextpnr_generic_path.empty()) {
		tools.available_targets.push_back("generic");
	}
	if (!tools.nextpnr_ecp5_path.empty()) {
		tools.available_targets.push_back("ecp5");
	}
	if (!tools.nextpnr_himbaechel_path.empty()) {
		tools.available_targets.push_back("himbaechel");
	}
	if (!tools.nextpnr_himbaechel_xilinx_path.empty() || !tools.nextpnr_xilinx_path.empty()) {
		tools.available_targets.push_back("xilinx");
		if (!tools.nextpnr_himbaechel_xilinx_path.empty()) {
			tools.himbaechel_xilinx_chipdbs =
			    detect_himbaechel_xilinx_chipdbs("", tools.nextpnr_himbaechel_xilinx_path);
		}
		if (!tools.nextpnr_xilinx_path.empty()) {
			tools.xilinx_chipdbs = detect_xilinx_chipdbs();
		}
	}

	if (probe_versions) {
		tools.verilator_version = probe_tool_version(tools.verilator_path, "--version");
		if (!tools.verilator_path.empty()) {
			tools.verilator_has_covergroups = verilator_supports_covergroups(tools.verilator_path);
		}
		tools.yosys_version = probe_tool_version(tools.yosys_path, "-V");
		if (!tools.yosys_path.empty()) {
			const auto slang_mode = yosys_detect_slang_mode(tools.yosys_path);
			tools.yosys_slang = slang_mode;
			tools.yosys_has_slang = (slang_mode != yosys_slang_mode::none);
		}
		tools.sby_version = probe_tool_version(tools.sby_path, "--version");
		if (!tools.opensta_path.empty()) {
			tools.opensta_version = probe_tool_version(tools.opensta_path, "-version");
		}
	}

	return tools;
}

std::vector<detected_asic_pdk> fpga_project_settings::detect_installed_pdks(
    std::span<const std::string> extra_roots)
{
	auto to_lower_str = [](std::string_view sv) -> std::string {
		std::string s(sv);
		for (char &c : s) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return s;
	};
	auto is_known_pdk_name = [&](std::string_view name) -> bool {
		const std::string low = to_lower_str(name);
		return low.starts_with("sky130") || low.starts_with("gf180mcu") ||
		       low.starts_with("ihp-sg13g2") || low.starts_with("ihp_sg13g2") ||
		       low.starts_with("sg13g2");
	};

	std::vector<fs::path> candidate_roots;
	auto add_root = [&](std::string_view untrusted_dir) {
		if (untrusted_dir.empty() || !fs_utils::is_safe_for_ui(untrusted_dir)) {
			return;
		}
		fs::path p(untrusted_dir);
		std::error_code ec;
		if (fs::exists(p, ec) && fs::is_directory(p, ec)) {
			candidate_roots.push_back(std::move(p));
		}
	};

	for (const auto &r : extra_roots) {
		add_root(r);
	}
	for (const char *env_name : {"PDK_ROOT", "CIEL_HOME", "VOLARE_HOME", "OPEN_PDKS_ROOT"}) {
		if (const char *untrusted_val = std::getenv(env_name); untrusted_val != nullptr && *untrusted_val != '\0') {
			add_root(untrusted_val);
		}
	}
	if (const char *untrusted_home = std::getenv("HOME"); untrusted_home != nullptr && *untrusted_home != '\0') {
		if (fs_utils::is_safe_for_ui(untrusted_home)) {
			fs::path home_p(untrusted_home);
			add_root((home_p / ".ciel").string());
			add_root((home_p / ".volare").string());
		}
	}
	add_root("/usr/share/pdk");

	std::map<std::string, detected_asic_pdk> found;
	auto inspect_pdk_dir = [&](const fs::path &pdk_dir, const std::string &variant_name) {
		if (found.contains(variant_name)) {
			return;
		}
		std::error_code ec;
		const fs::path libs_ref = pdk_dir / "libs.ref";
		const fs::path libs_tech = pdk_dir / "libs.tech";
		const bool has_libs_ref = fs::exists(libs_ref, ec) && fs::is_directory(libs_ref, ec);
		ec.clear();
		const bool has_libs_tech = fs::exists(libs_tech, ec) && fs::is_directory(libs_tech, ec);
		ec.clear();
		if (!has_libs_ref && !has_libs_tech) {
			return;
		}

		detected_asic_pdk info;
		info.name = variant_name;
		info.path = pdk_dir.string();
		if (has_libs_ref) {
			for (const auto &entry : fs::directory_iterator(libs_ref, fs::directory_options::skip_permission_denied, ec)) {
				if (!entry.is_directory(ec)) {
					ec.clear();
					continue;
				}
				const std::string sub = to_lower_str(entry.path().filename().string());
				if (sub.find("_sc_") != std::string::npos || sub.find("stdcell") != std::string::npos) {
					info.has_stdcells = true;
				}
				if (sub.find("sram") != std::string::npos) {
					info.has_sram = true;
				}
			}
		}
		found.emplace(variant_name, std::move(info));
	};

	std::set<std::string> visited_roots;
	for (const auto &root : candidate_roots) {
		std::error_code ec;
		fs::path canon = fs::weakly_canonical(root, ec);
		const std::string key = ec ? root.string() : canon.string();
		if (!visited_roots.insert(key).second) {
			continue;
		}
		// Case 1: root itself is a PDK variant directory (e.g. PDK_ROOT=/opt/pdk/gf180mcuD)
		const std::string root_name = root.filename().string();
		if (is_known_pdk_name(root_name)) {
			inspect_pdk_dir(root, root_name);
		}
		// Case 2: direct children (following symlinks, e.g. ~/.ciel/gf180mcuD -> ciel/gf180mcu/versions/.../gf180mcuD)
		ec.clear();
		for (const auto &entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
			const std::string child_name = entry.path().filename().string();
			if (!is_known_pdk_name(child_name)) {
				continue;
			}
			std::error_code dec;
			if (fs::is_directory(entry.path(), dec)) {
				inspect_pdk_dir(entry.path(), child_name);
			}
		}
	}

	std::vector<detected_asic_pdk> out;
	out.reserve(found.size());
	for (auto &[k, v] : found) {
		out.push_back(std::move(v));
	}
	return out;
}

std::string fpga_project_settings::resolve_asic_liberty_file(
    std::string_view target,
    std::string_view configured_liberty,
    std::span<const std::string> extra_pdk_roots)
{
	std::error_code ec;
	if (!configured_liberty.empty()) {
		fs::path cp(configured_liberty);
		if (fs::exists(cp, ec) && fs::is_regular_file(cp, ec)) {
			return cp.string();
		}
		ec.clear();
	}

	auto to_lower_str = [](std::string_view sv) -> std::string {
		std::string s(sv);
		for (char &c : s) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return s;
	};
	const std::string low_tgt = to_lower_str(target);
	const auto pdks = detect_installed_pdks(extra_pdk_roots);

	// Helper to pick the best typical-corner .lib inside a lib/ directory
	auto pick_best_lib = [&](const fs::path &lib_dir, std::span<const std::string_view> preferred_substrs) -> std::string {
		if (!fs::exists(lib_dir, ec) || !fs::is_directory(lib_dir, ec)) {
			ec.clear();
			return "";
		}
		std::vector<fs::path> libs;
		for (const auto &entry : fs::directory_iterator(lib_dir, fs::directory_options::skip_permission_denied, ec)) {
			if (entry.is_regular_file(ec) && entry.path().extension() == ".lib") {
				libs.push_back(entry.path());
			}
			ec.clear();
		}
		if (libs.empty()) return "";
		std::sort(libs.begin(), libs.end());
		for (std::string_view sub : preferred_substrs) {
			for (const auto &p : libs) {
				if (to_lower_str(p.filename().string()).find(sub) != std::string::npos) {
					return p.string();
				}
			}
		}
		return libs.front().string();
	};

	auto find_pdk_by_pref = [&](std::span<const std::string_view> variant_order) -> const detected_asic_pdk * {
		for (std::string_view want : variant_order) {
			for (const auto &p : pdks) {
				if (to_lower_str(p.name) == want) return &p;
			}
		}
		return nullptr;
	};

	if (low_tgt == "gf180mcu" || low_tgt == "gf180") {
		static constexpr std::string_view kGfOrder[] = {"gf180mcud", "gf180mcuc", "gf180mcub", "gf180mcua"};
		static constexpr std::string_view kGfLibs[] = {"tt_025c_5v00", "tt_025c_3v30", "tt_"};
		if (const auto *pdk = find_pdk_by_pref(kGfOrder)) {
			for (const char *sc : {"gf180mcu_fd_sc_mcu7t5v0", "gf180mcu_fd_sc_mcu9t5v0"}) {
				std::string hit = pick_best_lib(fs::path(pdk->path) / "libs.ref" / sc / "lib", kGfLibs);
				if (!hit.empty()) return hit;
			}
		}
	} else if (low_tgt == "sky130") {
		static constexpr std::string_view kSkyOrder[] = {"sky130a", "sky130b"};
		static constexpr std::string_view kSkyLibs[] = {"tt_025c_1v80", "tt_"};
		if (const auto *pdk = find_pdk_by_pref(kSkyOrder)) {
			for (const char *sc : {"sky130_fd_sc_hd", "sky130_fd_sc_hs", "sky130_fd_sc_ms"}) {
				std::string hit = pick_best_lib(fs::path(pdk->path) / "libs.ref" / sc / "lib", kSkyLibs);
				if (!hit.empty()) return hit;
			}
		}
	} else if (low_tgt == "ihp_sg13g2" || low_tgt == "ihp-sg13g2" || low_tgt == "sg13g2") {
		static constexpr std::string_view kIhpOrder[] = {"ihp-sg13g2", "ihp_sg13g2", "sg13g2"};
		static constexpr std::string_view kIhpLibs[] = {"typ_1p20v_25c", "typ_"};
		if (const auto *pdk = find_pdk_by_pref(kIhpOrder)) {
			std::string hit = pick_best_lib(fs::path(pdk->path) / "libs.ref" / "sg13g2_stdcell" / "lib", kIhpLibs);
			if (!hit.empty()) return hit;
		}
	}
	return "";
}

const fpga_project_settings::liberty_area_table &fpga_project_settings::load_liberty_area_table(
    std::string_view liberty_path)
{
	static std::mutex cache_mu;
	static std::map<std::string, liberty_area_table> cache;
	static const liberty_area_table kEmpty;

	if (liberty_path.empty()) {
		return kEmpty;
	}
	std::string key(liberty_path);
	{
		std::lock_guard<std::mutex> lock(cache_mu);
		if (auto it = cache.find(key); it != cache.end()) {
			return it->second;
		}
	}

	liberty_area_table table;
	table.corner_label = fs::path(key).stem().string();
	std::ifstream ifs{key};
	if (ifs.is_open()) {
		auto to_lower_str = [](std::string_view sv) -> std::string {
			std::string s(sv);
			for (char &c : s) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return s;
		};

		std::string line;
		std::string cur_cell;
		int brace_depth = 0;
		int cell_depth = -1;
		while (std::getline(ifs, line)) {
			// Track cell ("name") { ... } declarations at library top level
			std::string_view sv(line);
			while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
				sv.remove_prefix(1);
			}
			if (cur_cell.empty() && sv.starts_with("cell")) {
				size_t lp = sv.find('(');
				size_t rp = (lp != std::string_view::npos) ? sv.find(')', lp + 1) : std::string_view::npos;
				if (lp != std::string_view::npos && rp != std::string_view::npos) {
					std::string_view cname = sv.substr(lp + 1, rp - lp - 1);
					while (!cname.empty() && (cname.front() == ' ' || cname.front() == '\t' || cname.front() == '"')) {
						cname.remove_prefix(1);
					}
					while (!cname.empty() && (cname.back() == ' ' || cname.back() == '\t' || cname.back() == '"')) {
						cname.remove_suffix(1);
					}
					if (!cname.empty()) {
						cur_cell = std::string(cname);
						cell_depth = brace_depth;
						auto &info = table.cells[cur_cell];
						const std::string low = to_lower_str(cur_cell);
						if (low.find("dff") != std::string::npos || low.find("dfxtp") != std::string::npos ||
						    low.find("dfrtp") != std::string::npos || low.find("dfstp") != std::string::npos ||
						    low.find("dfbbp") != std::string::npos || low.find("dfrbp") != std::string::npos ||
						    low.find("dlx") != std::string::npos || low.find("latq") != std::string::npos) {
							info.is_ff = true;
							if (low.find("dffrn") != std::string::npos || low.find("dffrs") != std::string::npos ||
							    low.find("dffsn") != std::string::npos || low.find("dfrtp") != std::string::npos ||
							    low.find("dfstp") != std::string::npos || low.find("dfbbp") != std::string::npos ||
							    low.find("dfrbp") != std::string::npos || low.find("dfsbp") != std::string::npos ||
							    low.find("sdff") != std::string::npos) {
								info.is_resettable_ff = true;
							}
						}
					}
				}
			} else if (!cur_cell.empty() && brace_depth == cell_depth + 1) {
				if (sv.starts_with("area")) {
					size_t colon = sv.find(':');
					if (colon != std::string_view::npos) {
						std::string_view num = sv.substr(colon + 1);
						while (!num.empty() && (num.front() == ' ' || num.front() == '\t')) num.remove_prefix(1);
						try {
							const double val = std::stod(std::string(num));
							if (val > 0.0) {
								table.cells[cur_cell].area_um2 = val;
								const std::string low = to_lower_str(cur_cell);
								if (low.find("nand2") != std::string::npos &&
								    (table.nand2_area_um2 <= 0.0 || val < table.nand2_area_um2)) {
									table.nand2_area_um2 = val;
								}
								if (table.cells[cur_cell].is_ff &&
								    (table.min_ff_area_um2 <= 0.0 || val < table.min_ff_area_um2)) {
									table.min_ff_area_um2 = val;
								}
							}
						} catch (...) {
						}
					}
				} else if (sv.starts_with("ff") || sv.starts_with("latch")) {
					if (sv.size() >= 3 && (sv[2] == '(' || sv[2] == ' ' || sv[2] == '\t' ||
					                       (sv.starts_with("latch") && sv.size() >= 6 &&
					                        (sv[5] == '(' || sv[5] == ' ' || sv[5] == '\t')))) {
						table.cells[cur_cell].is_ff = true;
					}
				}
			} else if (!cur_cell.empty() && brace_depth == cell_depth + 2 && table.cells[cur_cell].is_ff) {
				if (sv.starts_with("clear") || sv.starts_with("preset")) {
					table.cells[cur_cell].is_resettable_ff = true;
				}
			}

			for (char c : line) {
				if (c == '{') {
					++brace_depth;
				} else if (c == '}') {
					--brace_depth;
					if (!cur_cell.empty() && brace_depth <= cell_depth) {
						cur_cell.clear();
						cell_depth = -1;
					}
				}
			}
		}
	}

	std::lock_guard<std::mutex> lock(cache_mu);
	auto [it, inserted] = cache.emplace(std::move(key), std::move(table));
	return it->second;
}

std::string fpga_project_settings::detect_sv_path(std::string_view project_root)
{
	fs::path root(project_root.empty() ? "." : project_root);
	std::error_code ec;

	auto has_verilog_files = [](const fs::path &dir) -> bool {
		std::error_code ec;
		if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return false;
		for (const auto &entry : fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
			if (entry.is_regular_file(ec)) {
				auto ext = entry.path().extension();
				if (ext == ".sv" || ext == ".v") return true;
			}
		}
		return false;
	};

	for (const auto &cand : {"sv", "rtl", "src"}) {
		fs::path p = root / cand;
		if (has_verilog_files(p)) {
			return cand;
		}
	}
	return "";
}

std::vector<std::string> fpga_project_settings::scan_pcf_files(std::string_view project_root)
{
	std::vector<std::string> pcf_files;
	if (project_root.empty()) {
		project_root = ".";
	}

	std::error_code ec;
	fs::path root_path(project_root);
	if (!fs::exists(root_path, ec) || !fs::is_directory(root_path, ec)) {
		return pcf_files;
	}

	try {
		for (const auto &entry : fs::recursive_directory_iterator(root_path, fs::directory_options::skip_permission_denied, ec)) {
			const auto ext = entry.path().extension();
			if (entry.is_regular_file(ec) && (ext == ".pcf" || ext == ".lpf" || ext == ".xdc")) {
				// Store relative path to project_root if possible
				auto rel = fs::relative(entry.path(), root_path, ec);
				if (!ec) {
					pcf_files.push_back(rel.string());
				} else {
					pcf_files.push_back(entry.path().string());
				}
			}
		}
	} catch (...) {
	}

	std::sort(pcf_files.begin(), pcf_files.end());
	return pcf_files;
}

bool fpga_project_settings::load_from_project(std::string_view project_root, fpga_target_config &out_cfg, std::string &out_error)
{
	fs::path root(project_root.empty() ? "." : project_root);
	std::vector<std::string> candidates = {"turbostar.json", "project.json"};

	fs::path found_path;
	for (const auto &cand : candidates) {
		fs::path p = root / cand;
		std::error_code ec;
		if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
			found_path = p;
			break;
		}
	}

	if (found_path.empty()) {
		out_error = "No turbostar.json or project.json found in project root";
		return false;
	}

	std::ifstream f(found_path);
	if (!f.is_open()) {
		out_error = std::format("Failed to open config file '{}'", found_path.string());
		return false;
	}

	nlohmann::json j; // untrusted project config JSON from disk
	try {
		f >> j;
	} catch (const std::exception &e) {
		out_error = std::format("JSON parse error in '{}': {}", found_path.string(), e.what());
		return false;
	}

	out_cfg.active_config_file = found_path.string();

	const nlohmann::json *fpga_ptr = nullptr;
	if (j.contains("fpga") && j["fpga"].is_object()) {
		fpga_ptr = &j["fpga"];
	} else if (j.contains("fpga_target") && j["fpga_target"].is_object()) {
		fpga_ptr = &j["fpga_target"];
	} else {
		out_error = std::format("Config file '{}' does not contain an 'fpga' configuration object", found_path.string());
		return false;
	}

	const auto &fpga = *fpga_ptr;
	out_cfg.target = fpga.value("target", "");
	out_cfg.device = fpga.value("device", "");
	out_cfg.package = fpga.value("package", "");
	if (fpga.contains("top_module")) {
		out_cfg.top_module = fpga.value("top_module", "");
	} else if (fpga.contains("top")) {
		out_cfg.top_module = fpga.value("top", "");
	}

	if (fpga.contains("freq_mhz")) {
		out_cfg.freq_mhz = fpga.value("freq_mhz", 0.0);
	} else if (fpga.contains("freq")) {
		out_cfg.freq_mhz = fpga.value("freq", 0.0);
	}

	if (fpga.contains("pcf_file")) {
		out_cfg.pcf_file = fpga.value("pcf_file", "");
	} else if (fpga.contains("xdc_file")) {
		out_cfg.pcf_file = fpga.value("xdc_file", "");
	} else if (fpga.contains("lpf_file")) {
		out_cfg.pcf_file = fpga.value("lpf_file", "");
	} else if (fpga.contains("constraint_file")) {
		out_cfg.pcf_file = fpga.value("constraint_file", "");
	} else if (fpga.contains("pcf")) {
		out_cfg.pcf_file = fpga.value("pcf", "");
	}

	if (fpga.contains("sv_path")) {
		out_cfg.sv_path = fpga.value("sv_path", "");
	} else if (fpga.contains("default_sv_path")) {
		out_cfg.sv_path = fpga.value("default_sv_path", "");
	} else if (fpga.contains("source_dir")) {
		out_cfg.sv_path = fpga.value("source_dir", "");
	} else if (fpga.contains("rtl_dir")) {
		out_cfg.sv_path = fpga.value("rtl_dir", "");
	}

	if (out_cfg.sv_path.empty()) {
		out_cfg.sv_path = detect_sv_path(project_root);
	}

	out_cfg.yosys_synth_args = fpga.value("yosys_synth_args", "");
	out_cfg.nextpnr_args = fpga.value("nextpnr_args", "");
	out_cfg.sby_path = fpga.value("sby_path", "");
	std::string ti = fpga.value("toggle_info", "coverage");
	if (ti != "always" && ti != "coverage" && ti != "never") {
		ti = "coverage";
	}
	out_cfg.toggle_info = std::move(ti);
	if (fpga.contains("port_depth_goal") && fpga["port_depth_goal"].is_number_integer()) {
		out_cfg.port_depth_goal = std::clamp(fpga["port_depth_goal"].get<int>(), 0, 100);
	}
	if (fpga.contains("no_flatten") && fpga["no_flatten"].is_boolean()) {
		out_cfg.no_flatten = fpga["no_flatten"].get<bool>();
	}
	if (fpga.contains("no_abc9") && fpga["no_abc9"].is_boolean()) {
		out_cfg.no_abc9 = fpga["no_abc9"].get<bool>();
	}
	if (fpga.contains("liberty_file") && fpga["liberty_file"].is_string()) {
		out_cfg.liberty_file = fpga["liberty_file"].get<std::string>();
	}
	out_cfg.extra_sources.clear();
	for (const char *key : {"extra_sources", "synth_sources", "board_sources"}) {
		if (fpga.contains(key) && fpga[key].is_array()) {
			for (const auto &item : fpga[key]) {
				if (item.is_string()) {
					std::string s = item.get<std::string>();
					if (!s.empty()) {
						out_cfg.extra_sources.push_back(std::move(s));
					}
				}
			}
			break;
		}
	}
	if (fpga.contains("post_fasm_script") && fpga["post_fasm_script"].is_string()) {
		out_cfg.post_fasm_script = fpga["post_fasm_script"].get<std::string>();
	}
	if (fpga.contains("prjxray_db") && fpga["prjxray_db"].is_string()) {
		out_cfg.prjxray_db = fpga["prjxray_db"].get<std::string>();
	}
	return true;
}

bool fpga_project_settings::save_to_project(std::string_view project_root, const fpga_target_config &cfg, std::string &out_path_used, std::string &out_error)
{
	fs::path root(project_root.empty() ? "." : project_root);
	fs::path target_path;

	if (!cfg.active_config_file.empty()) {
		target_path = cfg.active_config_file;
	} else {
		fs::path project_json = root / "project.json";
		std::error_code ec;
		if (fs::exists(project_json, ec)) {
			target_path = project_json;
		} else {
			target_path = root / "turbostar.json";
		}
	}

	nlohmann::json j = nlohmann::json::object();
	std::error_code ec;
	if (fs::exists(target_path, ec)) {
		std::ifstream in(target_path);
		if (!in.is_open()) {
			out_error = std::format("Failed to open existing configuration file '{}'", target_path.string());
			return false;
		}
		try {
			in >> j;
			if (!j.is_object()) {
				out_error = std::format("Existing configuration file '{}' must contain a JSON object (refusing to overwrite)", target_path.string());
				return false;
			}
		} catch (const std::exception &e) {
			out_error = std::format("Refusing to overwrite malformed JSON in '{}': {}", target_path.string(), e.what());
			return false;
		}
	}

	nlohmann::json fpga_obj = (j.contains("fpga") && j["fpga"].is_object())
	                              ? j["fpga"]
	                              : nlohmann::json::object();
	auto set_or_erase = [&](const char *key, const std::string &val) {
		if (!val.empty()) {
			fpga_obj[key] = val;
		} else {
			fpga_obj.erase(key);
		}
	};
	if (!cfg.target.empty()) fpga_obj["target"] = cfg.target;
	if (!cfg.device.empty()) fpga_obj["device"] = cfg.device;
	set_or_erase("package", cfg.package);
	if (!cfg.top_module.empty()) fpga_obj["top_module"] = cfg.top_module;
	if (cfg.freq_mhz > 0.0) fpga_obj["freq_mhz"] = cfg.freq_mhz;
	set_or_erase("pcf_file", cfg.pcf_file);
	set_or_erase("sv_path", cfg.sv_path);
	set_or_erase("yosys_synth_args", cfg.yosys_synth_args);
	set_or_erase("nextpnr_args", cfg.nextpnr_args);
	set_or_erase("sby_path", cfg.sby_path);
	if (!cfg.toggle_info.empty() && cfg.toggle_info != "coverage") {
		fpga_obj["toggle_info"] = cfg.toggle_info;
	} else if (fpga_obj.contains("toggle_info")) {
		fpga_obj["toggle_info"] = "coverage";
	}
	if (cfg.port_depth_goal != 20 || fpga_obj.contains("port_depth_goal")) {
		fpga_obj["port_depth_goal"] = cfg.port_depth_goal;
	}
	if (cfg.no_flatten || fpga_obj.contains("no_flatten")) {
		fpga_obj["no_flatten"] = cfg.no_flatten;
	}
	if (cfg.no_abc9 || fpga_obj.contains("no_abc9")) {
		fpga_obj["no_abc9"] = cfg.no_abc9;
	}
	if (!cfg.liberty_file.empty()) {
		fpga_obj["liberty_file"] = cfg.liberty_file;
	}
	if (!cfg.extra_sources.empty()) {
		fpga_obj["extra_sources"] = cfg.extra_sources;
	} else {
		fpga_obj.erase("extra_sources");
		fpga_obj.erase("synth_sources");
		fpga_obj.erase("board_sources");
	}
	set_or_erase("post_fasm_script", cfg.post_fasm_script);
	set_or_erase("prjxray_db", cfg.prjxray_db);

	j["fpga"] = fpga_obj;

	std::ofstream out(target_path);
	if (!out.is_open()) {
		out_error = std::format("Failed to open '{}' for writing", target_path.string());
		return false;
	}

	out << j.dump(2) << "\n";
	out_path_used = target_path.string();
	return true;
}

bool fpga_project_settings::save_to_project(std::string_view project_root, fpga_target_config &cfg, std::string &out_path_used, std::string &out_error)
{
	bool ok = save_to_project(project_root, static_cast<const fpga_target_config &>(cfg), out_path_used, out_error);
	if (ok) {
		cfg.active_config_file = out_path_used;
	}
	return ok;
}

bool fpga_project_settings::is_complete(const fpga_target_config &cfg, std::vector<std::string> &out_missing_fields)
{
	out_missing_fields.clear();
	if (cfg.target.empty()) out_missing_fields.push_back("target");
	if (cfg.device.empty()) out_missing_fields.push_back("device");
	if (cfg.top_module.empty()) out_missing_fields.push_back("top_module");
	if (cfg.freq_mhz <= 0.0) out_missing_fields.push_back("freq_mhz");
	return out_missing_fields.empty();
}

std::string fpga_project_settings::format_summary(const fpga_target_config &cfg, const fpga_system_tools &tools,
                                                  std::span<const std::string> pcf_files)
{
	std::string md = "## FPGA Project Settings\n\n";
	md += std::format("- **Config File**: {}\n", cfg.active_config_file.empty() ? "*None (not configured)*" : std::format("`{}`", cfg.active_config_file));
	md += std::format("- **Target Architecture**: {}\n", cfg.target.empty() ? "*Unset*" : std::format("`{}`", cfg.target));
	md += std::format("- **Device**: {}\n", cfg.device.empty() ? "*Unset*" : std::format("`{}`", cfg.device));
	md += std::format("- **Package**: {}\n", cfg.package.empty() ? "*None / Unset*" : std::format("`{}`", cfg.package));
	md += std::format("- **Top Module**: {}\n", cfg.top_module.empty() ? "*Unset*" : std::format("`{}`", cfg.top_module));
	md += std::format("- **Clock Frequency**: {}\n", cfg.freq_mhz > 0.0 ? std::format("{:.1f} MHz", cfg.freq_mhz) : "*Unset*");
	md += std::format("- **Pin Constraints (.pcf/.lpf/.xdc)**: {}\n", cfg.pcf_file.empty() ? "*None*" : std::format("`{}`", cfg.pcf_file));
	md += std::format("- **RTL Source Directory**: {}\n", cfg.sv_path.empty() ? "*Auto-detect (*.sv)*" : std::format("`{}`", cfg.sv_path));
	if (!cfg.extra_sources.empty()) {
		std::string extra_str;
		for (size_t i = 0; i < cfg.extra_sources.size(); ++i) {
			if (i > 0) extra_str += ", ";
			extra_str += std::format("`{}`", cfg.extra_sources[i]);
		}
		md += std::format("- **Extra Synthesis Sources (`extra_sources`)**: {}\n", extra_str);
	}
	if (!cfg.yosys_synth_args.empty()) {
		md += std::format("- **Synthesis Args**: `{}`\n", cfg.yosys_synth_args);
	}
	if (!cfg.nextpnr_args.empty()) {
		md += std::format("- **nextpnr Args**: `{}`\n", cfg.nextpnr_args);
	}
	if (!cfg.sby_path.empty()) {
		md += std::format("- **SymbiYosys Path (`sby_path`)**: `{}`\n", cfg.sby_path);
	}
	if (!cfg.post_fasm_script.empty()) {
		md += std::format("- **Post-FASM Hook (`post_fasm_script`)**: `{}`\n", cfg.post_fasm_script);
	}
	if (!cfg.prjxray_db.empty()) {
		md += std::format("- **Project X-Ray DB Override (`prjxray_db`)**: `{}`\n", cfg.prjxray_db);
	}
	md += std::format("- **Toggle Activity Reporting (`toggle_info`)**: `{}`\n",
	                  cfg.toggle_info.empty() ? "coverage" : cfg.toggle_info);
	md += std::format("- **Port Depth Annotation Goal (`port_depth_goal`)**: {}\n",
	                  cfg.port_depth_goal > 0
	                      ? std::format("`{}` (ports 1..{} show `comb`, >{} show exact depth with `!`)",
	                                    cfg.port_depth_goal, cfg.port_depth_goal, cfg.port_depth_goal)
	                      : "`0` (always show exact depth)");
	if (cfg.no_flatten) {
		md += "- **Hierarchical Synthesis (`no_flatten`)**: `true` (passes `-noflatten` during Yosys LUT mapping)\n";
	}
	if (cfg.no_abc9) {
		md += "- **Classic ABC LUT Mapping (`no_abc9`)**: `true` (splits `synth_<target>` around `map_luts` to use `abc -lut` instead of `abc9`)\n";
	}
	if (!cfg.liberty_file.empty()) {
		md += std::format("- **Liberty File (`liberty_file`)**: `{}`\n", cfg.liberty_file);
	}

	auto fmt_tool_entry = [](std::string_view path, std::string_view version) -> std::string {
		if (path.empty()) {
			return "*Not found*";
		}
		if (!version.empty()) {
			return std::format("`{}` ({})", path, version);
		}
		return std::format("`{}`", path);
	};

	md += "\n### System EDA Environment\n";
	md += std::format("- **Verilator**: {}{}\n",
	                  fmt_tool_entry(tools.verilator_path, tools.verilator_version),
	                  tools.verilator_has_covergroups ? " *(supports covergroups)*" : "");
	md += std::format("- **Verilator Coverage (`verilator_coverage`)**: {}\n",
	                  tools.verilator_coverage_path.empty() ? "*Not found* (needed for `coverage=true` / `gate_toggles=true`)"
	                                                        : std::format("`{}`", tools.verilator_coverage_path));
	{
		std::vector<std::string> build_parts;
		if (!tools.cxx_compiler_path.empty()) {
			build_parts.push_back(std::format("`{}`", tools.cxx_compiler_path));
		}
		if (!tools.make_path.empty()) {
			build_parts.push_back(std::format("`{}`", tools.make_path));
		}
		if (!tools.ccache_path.empty()) {
			build_parts.push_back(std::format("`{}`", tools.ccache_path));
		}
		if (!build_parts.empty()) {
			std::string joined;
			for (size_t i = 0; i < build_parts.size(); ++i) {
				if (i > 0) joined += ", ";
				joined += build_parts[i];
			}
			md += std::format("- **C++ Build Tools**: {}\n", joined);
		} else {
			md += "- **C++ Build Tools**: *Not found (`g++`/`clang++`, `make`)*\n";
		}
	}
	{
		std::string yosys_line = fmt_tool_entry(tools.yosys_path, tools.yosys_version);
		if (!tools.yosys_path.empty() && tools.yosys_has_slang.has_value()) {
			if (tools.yosys_slang.has_value() && *tools.yosys_slang == yosys_slang_mode::builtin) {
				yosys_line += " — `read_slang` built-in";
			} else if (*tools.yosys_has_slang) {
				yosys_line += " — `slang` (`read_slang`) plugin available";
			} else {
				yosys_line += " — `read_slang` not found (SV `bind` / formal falls back to `read -sv`)";
			}
		}
		md += std::format("- **Yosys**: {}\n", yosys_line);
	}
	if (!tools.available_targets.empty()) {
		auto target_bin_path = [&](std::string_view tgt) -> std::string_view {
			if (tgt == "ice40") return tools.nextpnr_ice40_path;
			if (tgt == "ecp5") return tools.nextpnr_ecp5_path;
			if (tgt == "generic") return tools.nextpnr_generic_path;
			if (tgt == "himbaechel") return tools.nextpnr_himbaechel_path;
			if (tgt == "xilinx") {
				return !tools.nextpnr_himbaechel_xilinx_path.empty() ? tools.nextpnr_himbaechel_xilinx_path
				                                                     : tools.nextpnr_xilinx_path;
			}
			return "";
		};
		std::string targets_str;
		for (size_t i = 0; i < tools.available_targets.size(); ++i) {
			if (i > 0) targets_str += ", ";
			std::string_view tpath = target_bin_path(tools.available_targets[i]);
			if (!tpath.empty()) {
				targets_str += std::format("`{}` (`{}`)", tools.available_targets[i], tpath);
			} else {
				targets_str += std::format("`{}`", tools.available_targets[i]);
			}
		}
		md += std::format("- **Installed nextpnr Targets**: {}\n", targets_str);
		const auto &active_cdbs = !tools.himbaechel_xilinx_chipdbs.empty() ? tools.himbaechel_xilinx_chipdbs
		                                                                    : tools.xilinx_chipdbs;
		if (!active_cdbs.empty()) {
			std::string cdb_str;
			for (size_t i = 0; i < active_cdbs.size(); ++i) {
				if (i > 0) cdb_str += ", ";
				cdb_str += std::format("`{}`", fs::path(active_cdbs[i]).filename().string());
			}
			md += std::format("- **Installed Xilinx ChipDBs{}**: {}\n",
			                  !tools.himbaechel_xilinx_chipdbs.empty() ? " (himbaechel)" : "", cdb_str);
		}
	} else {
		md += "- **Installed nextpnr Targets**: *None found on PATH*\n";
	}
	md += std::format("- **SymbiYosys (`sby`)**: {}\n", fmt_tool_entry(tools.sby_path, tools.sby_version));
	if (!tools.yosys_smtbmc_path.empty()) {
		md += std::format("- **SMT Engine (`yosys-smtbmc`)**: `{}`\n", tools.yosys_smtbmc_path);
	}
	if (!tools.available_smt_solvers.empty()) {
		std::string solvers_str;
		for (size_t i = 0; i < tools.available_smt_solvers.size(); ++i) {
			if (i > 0) solvers_str += ", ";
			solvers_str += tools.available_smt_solvers[i];
		}
		md += std::format("- **Available SMT Solvers**: `{}`\n", solvers_str);
	} else {
		md += "- **Available SMT Solvers**: *None found (`bitwuzla`, `yices-smt2`, `z3`)*\n";
	}

	// Report any detected optional/ecosystem EDA tools compactly
	std::vector<std::string> optional_tools;
	auto add_opt = [&](std::string_view label, std::string_view path) {
		if (!path.empty()) {
			optional_tools.push_back(std::format("`{}`", label));
		}
	};
	add_opt("eqy", tools.eqy_path);
	add_opt("icepack", tools.icepack_path);
	add_opt("ecppack", tools.ecppack_path);
	add_opt("xc7frames2bit", tools.xc7frames2bit_path);
	add_opt("fasm2frames", tools.fasm2frames_path);
	add_opt("openFPGALoader", tools.openfpgaloader_path);
	add_opt("verible-verilog-lint", tools.verible_lint_path);
	add_opt("svlint", tools.svlint_path);
	add_opt("iverilog", tools.iverilog_path);
	add_opt("cocotb", tools.cocotb_config_path);
	if (!optional_tools.empty()) {
		std::string opt_str;
		for (size_t i = 0; i < optional_tools.size(); ++i) {
			if (i > 0) opt_str += ", ";
			opt_str += optional_tools[i];
		}
		md += std::format("- **Optional / Ecosystem Tools**: {}\n", opt_str);
	}
	if (!tools.xc7frames2bit_path.empty() || !tools.fasm2frames_path.empty() || !tools.prjxray_db_dir.empty()) {
		std::vector<std::string> xray_parts;
		if (!tools.fasm2frames_path.empty()) {
			xray_parts.push_back(std::format("`fasm2frames` (`{}`)", tools.fasm2frames_path));
		}
		if (!tools.xc7frames2bit_path.empty()) {
			xray_parts.push_back(std::format("`xc7frames2bit` (`{}`)", tools.xc7frames2bit_path));
		}
		if (!tools.prjxray_db_dir.empty()) {
			xray_parts.push_back(std::format("db (`{}`)", tools.prjxray_db_dir));
		}
		std::string joined;
		for (size_t i = 0; i < xray_parts.size(); ++i) {
			if (i > 0) joined += ", ";
			joined += xray_parts[i];
		}
		md += std::format("- **Project X-Ray (XC7 Bitstream)**: {}\n", joined);
	}

	// Open-source ASIC timing, physical implementation, and installed PDK summary
	if (!tools.opensta_path.empty()) {
		md += std::format("- **OpenSTA (`sta`)**: {}\n", fmt_tool_entry(tools.opensta_path, tools.opensta_version));
	}
	{
		std::vector<std::string> asic_tools;
		if (!tools.openroad_path.empty()) asic_tools.push_back(std::format("`openroad` (`{}`)", tools.openroad_path));
		if (!tools.librelane_path.empty()) asic_tools.push_back(std::format("`librelane` (`{}`)", tools.librelane_path));
		if (!tools.magic_path.empty()) asic_tools.push_back(std::format("`magic` (`{}`)", tools.magic_path));
		if (!tools.netgen_path.empty()) asic_tools.push_back(std::format("`netgen` (`{}`)", tools.netgen_path));
		if (!asic_tools.empty()) {
			std::string joined;
			for (size_t i = 0; i < asic_tools.size(); ++i) {
				if (i > 0) joined += ", ";
				joined += asic_tools[i];
			}
			md += std::format("- **ASIC Physical / Signoff Tools**: {}\n", joined);
		}
	}
	if (!tools.available_pdks.empty()) {
		// Group discovered PDK variants by parent root directory for compact, exact display
		std::map<std::string, std::vector<const detected_asic_pdk *>> by_root;
		for (const auto &pdk : tools.available_pdks) {
			by_root[fs::path(pdk.path).parent_path().string()].push_back(&pdk);
		}
		std::string pdk_str;
		bool first_root = true;
		for (const auto &[root_dir, items] : by_root) {
			if (!first_root) pdk_str += "; ";
			first_root = false;
			for (size_t i = 0; i < items.size(); ++i) {
				if (i > 0) pdk_str += ", ";
				const auto *p = items[i];
				std::string caps;
				if (p->has_stdcells && p->has_sram) caps = " (stdcells, SRAM)";
				else if (p->has_stdcells) caps = " (stdcells)";
				else if (p->has_sram) caps = " (SRAM)";
				pdk_str += std::format("`{}`{}", p->name, caps);
			}
			if (!root_dir.empty()) {
				pdk_str += std::format(" in `{}`", root_dir);
			}
		}
		md += std::format("- **Installed ASIC PDKs**: {}\n", pdk_str);
	}

	// Emit concise remediation hints when core tools are missing
	std::vector<std::string> missing_core;
	if (tools.verilator_path.empty()) missing_core.push_back("`verilator` (lint & simulation)");
	if (tools.yosys_path.empty()) missing_core.push_back("`yosys` (synthesis, logic depth & gate-level toggles)");
	if (tools.available_targets.empty()) missing_core.push_back("`nextpnr-*` (physical PnR timing)");
	if (tools.sby_path.empty() || tools.available_smt_solvers.empty()) {
		missing_core.push_back("`sby` + SMT solver (formal verification)");
	}
	if (!missing_core.empty()) {
		std::string miss_str;
		for (size_t i = 0; i < missing_core.size(); ++i) {
			if (i > 0) miss_str += ", ";
			miss_str += missing_core[i];
		}
		md += std::format("\n> [!NOTE] Missing EDA tools: {}. "
		                  "Install `verilator` via your distro package manager (e.g. `sudo apt install verilator g++ make`), "
		                  "or install the prebuilt [OSS CAD Suite](https://github.com/YosysHQ/oss-cad-suite-build) "
		                  "(includes `yosys`, `nextpnr-*`, `sby`, `bitwuzla`, `z3`, `verilator`) and add its `bin/` directory to `PATH`.\n",
		                  miss_str);
	}

	if (!pcf_files.empty()) {
		md += "\n### Discovered Pin Constraints (.pcf)\n";
		for (const auto &pcf : pcf_files) {
			md += std::format("- `{}`\n", pcf);
		}
	}

	return md;
}

std::string fpga_project_settings::format_guidance(std::string_view /*project_root*/, const fpga_target_config &cfg,
                                                   const fpga_system_tools &tools, std::span<const std::string> pcf_files)
{
	std::vector<std::string> missing;
	is_complete(cfg, missing);

	std::string md = "## Missing FPGA Project Configuration\n\n";
	if (is_cli_mode()) {
		md += "To run physical timing analysis (`turbostar-verilog timing --pnr`), the design requires hardware target parameters.\n\n";
	} else {
		md += "To run physical timing analysis (`verilog_pnr_timing`), the design requires hardware target parameters.\n\n";
	}

	md += "### System & Project Context\n";
	if (tools.available_targets.size() == 1) {
		md += std::format("- **EDA Binary**: Found installed target `{}` at `{}`\n",
		                  tools.available_targets.front(),
		                  (tools.available_targets.front() == "ice40") ? tools.nextpnr_ice40_path :
		                  (tools.available_targets.front() == "generic") ? tools.nextpnr_generic_path : tools.nextpnr_ecp5_path);
	} else if (!tools.available_targets.empty()) {
		std::string s;
		for (size_t i = 0; i < tools.available_targets.size(); ++i) {
			if (i > 0) s += ", ";
			s += tools.available_targets[i];
		}
		md += std::format("- **EDA Binaries**: Available nextpnr targets on PATH: `{}`\n", s);
	} else {
		md += "- **EDA Binaries**: No `nextpnr` executable was found on PATH.\n";
	}

	if (pcf_files.size() == 1) {
		md += std::format("- **Pin Constraints**: Found single constraint file `{}` (auto-usable)\n", pcf_files.front());
	} else if (pcf_files.size() > 1) {
		std::string pcfs;
		for (size_t i = 0; i < pcf_files.size(); ++i) {
			if (i > 0) pcfs += ", ";
			pcfs += pcf_files[i];
		}
		md += std::format("- **Pin Constraints**: Multiple .pcf files found: `{}`\n", pcfs);
	}

	md += "\n### Required Open Settings\n\n";

	for (const auto &field : missing) {
		if (field == "target") {
			md += "#### 1. Target Architecture (`target`)\n";
			md += "Specifies the FPGA family (e.g. `\"ice40\"`, `\"generic\"`, `\"ecp5\"`).\n";
			md += "- *How to resolve*: Inspect the project `Makefile`, `meson.build`, or board documentation for the synthesis pass (e.g. `synth_ice40`) or nextpnr tool (`nextpnr-ice40`).";
			if (tools.available_targets.size() == 1) {
				md += std::format(" Recommended default: `{}`.", tools.available_targets.front());
			}
			md += "\n\n";
		} else if (field == "device") {
			md += "#### 2. Device & Package (`device`, `package`)\n";
			md += "Specifies the target FPGA chip and package (e.g. `device: \"hx8k\"`, `package: \"cb132\"` or `\"--hx8k --package cb132\"`).\n";
			md += "- *How to resolve*: Look for nextpnr command flags in the `Makefile` or build scripts, or check the board documentation.\n\n";
		} else if (field == "top_module") {
			md += "#### 3. Top-Level Module (`top_module`)\n";
			md += "Specifies the root synthesizable SystemVerilog module name (e.g. `\"main\"` or `\"top\"`).\n";
			md += "- *How to resolve*: Check the top module specified in the synthesis invocation in `Makefile` (e.g. `-top main`) or the `(* top *)` attribute in the RTL files.\n\n";
		} else if (field == "freq_mhz") {
			md += "#### 4. Target Clock Frequency (`freq_mhz`)\n";
			md += "Specifies the design clock frequency in MHz (e.g. `60.0` or `100.0`).\n";
			md += "- *How to resolve*: Look for `--freq <MHz>` in nextpnr commands in `Makefile`, or check the oscillator frequency in the board `.pcf` or clock generation module.\n\n";
		}
	}

	md += "### Remediation Action\n";
	std::string rec_target = (!cfg.target.empty()) ? cfg.target : ((tools.available_targets.size() == 1) ? tools.available_targets.front() : "ice40");
	std::string rec_device = cfg.device.empty() ? "hx8k" : cfg.device;
	std::string rec_top = cfg.top_module.empty() ? "main" : cfg.top_module;
	double rec_freq = cfg.freq_mhz > 0.0 ? cfg.freq_mhz : 60.0;
	if (is_cli_mode()) {
		md += "Run `turbostar-verilog config` to configure and save:\n\n";
		md += "```sh\n";
		std::string cmd = std::format("turbostar-verilog config --target {} --device {}", rec_target, rec_device);
		if (!cfg.package.empty()) {
			cmd += std::format(" --package {}", cfg.package);
		}
		cmd += std::format(" --top {} --freq {}", rec_top, rec_freq);
		if (!cfg.sv_path.empty()) {
			cmd += std::format(" --sv-path {}", cfg.sv_path);
		}
		if (!cfg.pcf_file.empty()) {
			cmd += std::format(" --pcf {}", cfg.pcf_file);
		} else if (pcf_files.size() == 1) {
			cmd += std::format(" --pcf {}", pcf_files.front());
		}
		md += cmd + "\n```\n";
	} else {
		md += "Inspect the project files or query the user, then call `verilog_project_settings` to configure and save:\n\n";
		md += "```json\n";
		md += "{\n";
		md += std::format("  \"target\": \"{}\",\n", rec_target);
		md += std::format("  \"device\": \"{}\",\n", rec_device);
		if (!cfg.package.empty()) {
			md += std::format("  \"package\": \"{}\",\n", cfg.package);
		}
		md += std::format("  \"top_module\": \"{}\",\n", rec_top);
		md += std::format("  \"freq_mhz\": {},\n", rec_freq);
		if (!cfg.sv_path.empty()) {
			md += std::format("  \"sv_path\": \"{}\",\n", cfg.sv_path);
		}
		if (!cfg.pcf_file.empty()) {
			md += std::format("  \"pcf_file\": \"{}\"\n", cfg.pcf_file);
		} else if (pcf_files.size() == 1) {
			md += std::format("  \"pcf_file\": \"{}\"\n", pcf_files.front());
		} else {
			md += "  \"pcf_file\": \"\"\n";
		}
		md += "}\n";
		md += "```\n";
	}

	return md;
}

std::string fpga_project_settings::normalize_test_level(std::string_view level)
{
	std::string lower;
	lower.reserve(level.size());
	for (unsigned char c : level) {
		if (!std::isspace(c)) {
			lower.push_back(static_cast<char>(std::tolower(c)));
		}
	}
	if (lower.empty() || lower == "quick" || lower == "fast" || lower == "smoke" || lower == "unit") {
		return "quick";
	}
	if (lower == "comprehensive" || lower == "normal" || lower == "standard" || lower == "default" || lower == "medium" || lower == "thorough") {
		return "comprehensive";
	}
	if (lower == "extreme" || lower == "exhaustive" || lower == "long" || lower == "full" || lower == "all" || lower == "stress") {
		return "extreme";
	}
	return "";
}

int fpga_project_settings::test_level_rank(std::string_view level) noexcept
{
	std::string norm = normalize_test_level(level);
	if (norm == "quick") {
		return 1;
	}
	if (norm == "comprehensive") {
		return 2;
	}
	if (norm == "extreme") {
		return 3;
	}
	return 2;
}

bool fpga_project_settings::load_testbenches(std::string_view project_root, std::vector<testbench_entry> &out_entries,
                                             std::string &out_config_path, std::string &out_error)
{
	out_entries.clear();
	out_config_path.clear();
	out_error.clear();

	fs::path root(project_root.empty() ? "." : project_root);
	std::vector<std::string> candidates = {"turbostar.json", "project.json"};

	fs::path found_path;
	for (const auto &cand : candidates) {
		fs::path p = root / cand;
		std::error_code ec;
		if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
			found_path = p;
			break;
		}
	}

	if (found_path.empty()) {
		return true;
	}

	out_config_path = found_path.string();
	std::ifstream f(found_path);
	if (!f.is_open()) {
		out_error = std::format("Failed to open config file '{}'", found_path.string());
		return false;
	}

	nlohmann::json untrusted_j;
	try {
		f >> untrusted_j;
	} catch (const std::exception &e) {
		out_error = std::format("JSON parse error in '{}': {}", found_path.string(), e.what());
		return false;
	}

	if (!untrusted_j.contains("testbenches")) {
		return true;
	}

	auto parse_entry_obj = [&](const std::string &untrusted_tb_key, const nlohmann::json &untrusted_item) {
		std::string untrusted_tb = untrusted_tb_key;
		if (untrusted_tb.empty() && untrusted_item.contains("testbench") && untrusted_item["testbench"].is_string()) {
			untrusted_tb = untrusted_item["testbench"].get<std::string>();
		}
		if (untrusted_tb.empty() || !fs_utils::is_safe_for_ui(untrusted_tb)) {
			return;
		}
		testbench_entry entry;
		entry.testbench = untrusted_tb;

		std::string untrusted_lvl = "quick";
		if (untrusted_item.contains("level") && untrusted_item["level"].is_string()) {
			untrusted_lvl = untrusted_item["level"].get<std::string>();
		}
		std::string clean_lvl = normalize_test_level(untrusted_lvl);
		entry.level = clean_lvl.empty() ? "quick" : clean_lvl;

		auto add_mod = [&](const std::string &untrusted_m) {
			if (!untrusted_m.empty() && fs_utils::is_safe_for_ui(untrusted_m)) {
				if (std::find(entry.modules.begin(), entry.modules.end(), untrusted_m) == entry.modules.end()) {
					entry.modules.push_back(untrusted_m);
				}
			}
		};

		if (untrusted_item.contains("modules") && untrusted_item["modules"].is_array()) {
			for (const auto &untrusted_m : untrusted_item["modules"]) {
				if (untrusted_m.is_string()) {
					add_mod(untrusted_m.get<std::string>());
				}
			}
		} else if (untrusted_item.contains("modules") && untrusted_item["modules"].is_string()) {
			add_mod(untrusted_item["modules"].get<std::string>());
		}
		if (untrusted_item.contains("module") && untrusted_item["module"].is_string()) {
			add_mod(untrusted_item["module"].get<std::string>());
		}

		out_entries.push_back(std::move(entry));
	};

	const auto &untrusted_tbs = untrusted_j["testbenches"];
	if (untrusted_tbs.is_array()) {
		for (const auto &untrusted_item : untrusted_tbs) {
			if (untrusted_item.is_object()) {
				parse_entry_obj("", untrusted_item);
			}
		}
	} else if (untrusted_tbs.is_object()) {
		for (auto it = untrusted_tbs.begin(); it != untrusted_tbs.end(); ++it) {
			if (it.value().is_object()) {
				parse_entry_obj(it.key(), it.value());
			}
		}
	}

	return true;
}

bool fpga_project_settings::save_testbenches(std::string_view project_root, std::span<const testbench_entry> entries,
                                             std::string &out_path_used, std::string &out_error)
{
	fs::path root(project_root.empty() ? "." : project_root);
	fs::path target_path = root / "turbostar.json";
	std::error_code ec;
	if (!fs::exists(target_path, ec) && fs::exists(root / "project.json", ec)) {
		target_path = root / "project.json";
	}

	nlohmann::json j = nlohmann::json::object();
	if (fs::exists(target_path, ec)) {
		std::ifstream in(target_path);
		if (in.is_open()) {
			try {
				in >> j;
			} catch (...) {
				j = nlohmann::json::object();
			}
		}
	}
	if (!j.is_object()) {
		j = nlohmann::json::object();
	}

	nlohmann::json tb_arr = nlohmann::json::array();
	for (const auto &e : entries) {
		nlohmann::json item = nlohmann::json::object();
		item["testbench"] = e.testbench;
		item["modules"] = e.modules;
		item["level"] = e.level.empty() ? "quick" : e.level;
		tb_arr.push_back(std::move(item));
	}
	j["testbenches"] = std::move(tb_arr);

	std::ofstream out(target_path);
	if (!out.is_open()) {
		out_error = std::format("Failed to open '{}' for writing", target_path.string());
		return false;
	}

	out << j.dump(2) << "\n";
	out_path_used = target_path.string();
	return true;
}

bool fpga_project_settings::load_hierarchical_modules(std::string_view project_root, std::vector<std::string> &out_modules,
                                                      std::string &out_error)
{
	out_modules.clear();
	out_error.clear();

	fs::path root(project_root.empty() ? "." : project_root);
	std::vector<std::string> candidates = {"turbostar.json", "project.json"};

	fs::path found_path;
	for (const auto &cand : candidates) {
		fs::path p = root / cand;
		std::error_code ec;
		if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
			found_path = p;
			break;
		}
	}

	if (found_path.empty()) {
		return true;
	}

	std::ifstream f(found_path);
	if (!f.is_open()) {
		out_error = std::format("Failed to open config file '{}'", found_path.string());
		return false;
	}

	nlohmann::json untrusted_j;
	try {
		f >> untrusted_j;
	} catch (const std::exception &e) {
		out_error = std::format("JSON parse error in '{}': {}", found_path.string(), e.what());
		return false;
	}

	if (!untrusted_j.contains("hierarchical_modules") || !untrusted_j["hierarchical_modules"].is_array()) {
		return true;
	}

	for (const auto &untrusted_m : untrusted_j["hierarchical_modules"]) {
		if (untrusted_m.is_string()) {
			std::string untrusted_str = untrusted_m.get<std::string>();
			if (!untrusted_str.empty() && fs_utils::is_safe_for_ui(untrusted_str)) {
				if (std::find(out_modules.begin(), out_modules.end(), untrusted_str) == out_modules.end()) {
					out_modules.push_back(untrusted_str);
				}
			}
		}
	}

	return true;
}

bool fpga_project_settings::save_hierarchical_modules(std::string_view project_root, std::span<const std::string> modules,
                                                      std::string &out_path_used, std::string &out_error)
{
	fs::path root(project_root.empty() ? "." : project_root);
	fs::path target_path = root / "turbostar.json";
	std::error_code ec;
	if (!fs::exists(target_path, ec) && fs::exists(root / "project.json", ec)) {
		target_path = root / "project.json";
	}

	nlohmann::json j = nlohmann::json::object();
	if (fs::exists(target_path, ec)) {
		std::ifstream in(target_path);
		if (in.is_open()) {
			try {
				in >> j;
			} catch (...) {
				j = nlohmann::json::object();
			}
		}
	}
	if (!j.is_object()) {
		j = nlohmann::json::object();
	}

	nlohmann::json mod_arr = nlohmann::json::array();
	for (const auto &m : modules) {
		mod_arr.push_back(m);
	}
	j["hierarchical_modules"] = std::move(mod_arr);

	std::ofstream out(target_path);
	if (!out.is_open()) {
		out_error = std::format("Failed to open '{}' for writing", target_path.string());
		return false;
	}

	out << j.dump(2) << "\n";
	out_path_used = target_path.string();
	return true;
}

fpga_project_settings::synth_file_pragmas fpga_project_settings::parse_synth_pragmas_from_source(std::string_view source)
{
	synth_file_pragmas out;
	auto to_lower_str = [](std::string_view sv) -> std::string {
		std::string s(sv);
		for (char &c : s) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return s;
	};

	size_t pos = 0;
	while (pos < source.size()) {
		size_t nl = source.find('\n', pos);
		std::string_view line = (nl == std::string_view::npos) ? source.substr(pos) : source.substr(pos, nl - pos);
		pos = (nl == std::string_view::npos) ? source.size() : (nl + 1);

		while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
			line.remove_prefix(1);
		}
		if (!line.starts_with("//")) {
			continue;
		}
		line.remove_prefix(2);
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
			line.remove_prefix(1);
		}
		if (line.size() < 6 || to_lower_str(line.substr(0, 6)) != "synth:") {
			continue;
		}
		line.remove_prefix(6);

		// Stop at a trailing `//` inline comment if present (e.g. `// synth: no_flatten // large core`)
		const size_t trailing_comment = line.find("//");
		if (trailing_comment != std::string_view::npos) {
			line = line.substr(0, trailing_comment);
		}

		// Tokenize on whitespace, commas, and semicolons.
		size_t i = 0;
		while (i < line.size()) {
			while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' ||
			                           line[i] == ',' || line[i] == ';')) {
				++i;
			}
			const size_t start = i;
			while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' &&
			       line[i] != ',' && line[i] != ';') {
				++i;
			}
			if (i <= start) {
				break;
			}
			const std::string tok = to_lower_str(line.substr(start, i - start));
			if (tok == "no_flatten" || tok == "noflatten" || tok == "no-flatten" ||
			    tok == "no_flatten=true" || tok == "no_flatten=1" ||
			    tok == "noflatten=true" || tok == "noflatten=1" ||
			    tok == "flatten=false" || tok == "flatten=0") {
				out.no_flatten = true;
			} else if (tok == "flatten" || tok == "flatten=true" || tok == "flatten=1" ||
			           tok == "no_flatten=false" || tok == "no_flatten=0" ||
			           tok == "noflatten=false" || tok == "noflatten=0") {
				out.no_flatten = false;
			} else if (tok == "no_abc9" || tok == "noabc9" || tok == "no-abc9" ||
			           tok == "no_abc9=true" || tok == "no_abc9=1" ||
			           tok == "noabc9=true" || tok == "noabc9=1" ||
			           tok == "abc9=false" || tok == "abc9=0") {
				out.no_abc9 = true;
			} else if (tok == "abc9" || tok == "abc9=true" || tok == "abc9=1" ||
			           tok == "no_abc9=false" || tok == "no_abc9=0" ||
			           tok == "noabc9=false" || tok == "noabc9=0") {
				out.no_abc9 = false;
			}
		}
	}
	return out;
}

fpga_project_settings::synth_file_pragmas fpga_project_settings::parse_synth_pragmas_from_file(
    std::string_view safe_sv_path)
{
	if (safe_sv_path.empty()) {
		return {};
	}
	std::ifstream ifs{std::string(safe_sv_path)};
	if (!ifs.is_open()) {
		return {};
	}
	std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
	return parse_synth_pragmas_from_source(content);
}

fpga_project_settings::synth_file_pragmas fpga_project_settings::parse_synth_pragmas_for_module(
    std::string_view module_name, std::span<const std::string> source_files)
{
	if (module_name.empty() || source_files.empty()) {
		return {};
	}

	// Fast path: check files whose stem matches module_name first (avoids scanning every file in large projects).
	for (const auto &path : source_files) {
		fs::path p(path);
		if (p.stem().string() == module_name) {
			std::vector<std::string> single = {path};
			auto decls = verilog_module_scanner::discover_modules_in_files(single);
			for (const auto &d : decls) {
				if (d.module_name == module_name) {
					return parse_synth_pragmas_from_file(d.source_file);
				}
			}
		}
	}

	// Fallback: scan all source_files for a module declared in a differently named file.
	std::vector<std::string> all_files(source_files.begin(), source_files.end());
	auto decls = verilog_module_scanner::discover_modules_in_files(all_files);
	for (const auto &d : decls) {
		if (d.module_name == module_name) {
			return parse_synth_pragmas_from_file(d.source_file);
		}
	}
	return {};
}

} // namespace verilog
