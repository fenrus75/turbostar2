#include "vcd_parser.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace verilog
{

namespace
{

std::atomic<vcd_parser::qualifier_lookup_fn> g_qualifier_lookup{nullptr};
std::atomic<vcd_parser::qualifier_valid_fn> g_qualifier_valid{nullptr};

// Lightweight RAII read-only POSIX mmap for standalone zero-dependency file loading.
class scoped_mmap_ro
{
      public:
	~scoped_mmap_ro() { close(); }

	bool open(std::string_view untrusted_path, bool populate, std::string &out_error)
	{
		close();
		std::string path_str(untrusted_path);
		int fd = ::open(path_str.c_str(), O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			out_error = std::format("Failed to open VCD file: {}", untrusted_path);
			return false;
		}
		struct stat st {};
		if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
			::close(fd);
			out_error = std::format("VCD path is not a regular file: {}", untrusted_path);
			return false;
		}
		size_ = static_cast<size_t>(st.st_size);
		if (size_ == 0) {
			::close(fd);
			return true;
		}
		int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
		if (populate) {
			flags |= MAP_POPULATE;
		}
#else
		(void)populate;
#endif
		void *ptr = ::mmap(nullptr, size_, PROT_READ, flags, fd, 0);
		::close(fd);
		if (ptr == MAP_FAILED) {
			size_ = 0;
			out_error = std::format("Failed to mmap VCD file: {}", untrusted_path);
			return false;
		}
		data_ = static_cast<const char *>(ptr);
		return true;
	}

	std::string_view view() const noexcept { return {data_, size_}; }

      private:
	void close() noexcept
	{
		if (data_ != nullptr && size_ > 0) {
			::munmap(const_cast<char *>(data_), size_);
		}
		data_ = nullptr;
		size_ = 0;
	}

	const char *data_{nullptr};
	size_t size_{0};
};

std::string binary_to_hex(std::string_view bin)
{
	if (bin.empty()) return "0x0";
	// Strip leading 'b' or 'B' if present
	if (bin.front() == 'b' || bin.front() == 'B') {
		bin.remove_prefix(1);
	}
	// Pad binary string to multiple of 4 bits following IEEE-1364 left-extension rules:
	// leading 'x'/'X' extends with 'x', leading 'z'/'Z' extends with 'z', otherwise '0'.
	size_t rem = bin.size() % 4;
	std::string padded;
	if (rem != 0) {
		char pad_ch = '0';
		if (!bin.empty()) {
			if (bin.front() == 'x' || bin.front() == 'X') {
				pad_ch = 'x';
			} else if (bin.front() == 'z' || bin.front() == 'Z') {
				pad_ch = 'z';
			}
		}
		padded.append(4 - rem, pad_ch);
	}
	padded.append(bin);

	std::string hex = "0x";
	for (size_t i = 0; i < padded.size(); i += 4) {
		std::string_view nibble = std::string_view(padded).substr(i, 4);
		if (nibble.find('x') != std::string_view::npos || nibble.find('X') != std::string_view::npos) {
			hex.push_back('x');
		} else if (nibble.find('z') != std::string_view::npos || nibble.find('Z') != std::string_view::npos) {
			hex.push_back('z');
		} else {
			int val = 0;
			for (char c : nibble) {
				val = (val << 1) | (c == '1' ? 1 : 0);
			}
			if (val < 10) hex.push_back(static_cast<char>('0' + val));
			else hex.push_back(static_cast<char>('A' + (val - 10)));
		}
	}
	return hex;
}

std::string binary_to_dec(std::string_view bin)
{
	if (bin.empty()) return "0";
	if (bin.front() == 'b' || bin.front() == 'B') {
		bin.remove_prefix(1);
	}
	if (bin.find('x') != std::string_view::npos || bin.find('X') != std::string_view::npos) {
		return "x";
	}
	if (bin.find('z') != std::string_view::npos || bin.find('Z') != std::string_view::npos) {
		return "z";
	}
	if (bin.size() > 64) {
		return binary_to_hex(bin);
	}
	uint64_t val = 0;
	for (char c : bin) {
		val = (val << 1) | (c == '1' ? 1ULL : 0ULL);
	}
	return std::to_string(val);
}

// Simple wildcard match for glob (* and ?)
bool wildcard_match(std::string_view pattern, std::string_view text)
{
	size_t p = 0, t = 0;
	size_t star_p = std::string_view::npos, match_t = 0;
	while (t < text.size()) {
		if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
			++p;
			++t;
		} else if (p < pattern.size() && pattern[p] == '*') {
			star_p = p++;
			match_t = t;
		} else if (star_p != std::string_view::npos) {
			p = star_p + 1;
			t = ++match_t;
		} else {
			return false;
		}
	}
	while (p < pattern.size() && pattern[p] == '*') {
		++p;
	}
	return p == pattern.size();
}

} // namespace

void vcd_parser::set_qualifier_hooks(qualifier_lookup_fn lookup, qualifier_valid_fn is_valid) noexcept
{
	g_qualifier_lookup.store(lookup, std::memory_order_release);
	g_qualifier_valid.store(is_valid, std::memory_order_release);
}

bool vcd_parser::parse_header(std::string_view untrusted_path, std::string &out_error)
{
	scoped_mmap_ro mf;
	if (!mf.open(untrusted_path, /*populate=*/false, out_error)) {
		return false;
	}
	return parse_header_buffer(mf.view(), out_error, untrusted_path);
}

bool vcd_parser::parse_header_buffer(std::string_view content, std::string &out_error, std::string_view display_path)
{
	size_t enddef_pos = content.find("$enddefinitions");
	std::string_view header_sv = content;
	if (enddef_pos != std::string_view::npos) {
		size_t nl = content.find('\n', enddef_pos);
		header_sv = (nl != std::string_view::npos) ? content.substr(0, nl + 1) : content;
	}

	parse_header_tokens(header_sv, out_error);
	if (!out_error.empty()) {
		return false;
	}

	header_parsed_ = true;
	file_path_ = std::string(display_path);
	return true;
}

bool vcd_parser::parse_all(std::string_view untrusted_path, std::string &out_error)
{
	scoped_mmap_ro mf;
	if (!mf.open(untrusted_path, /*populate=*/true, out_error)) {
		return false;
	}
	return parse_all_buffer(mf.view(), out_error, untrusted_path);
}

bool vcd_parser::parse_all_buffer(std::string_view content, std::string &out_error, std::string_view display_path)
{
	parse_header_tokens(content, out_error);
	if (!out_error.empty()) {
		return false;
	}

	header_parsed_ = true;
	file_path_ = std::string(display_path);

	parse_body_tokens(content);
	data_parsed_ = true;
	return true;
}

void vcd_parser::parse_header_tokens(std::string_view content, std::string &/*out_error*/)
{
	signals_.clear();
	id_to_signals_.clear();
	name_to_signal_idx_.clear();

	std::vector<std::string> scope_stack;
	size_t enddef_pos = content.find("$enddefinitions");
	std::string_view header_slice = (enddef_pos != std::string_view::npos) ? content.substr(0, enddef_pos + 15) : content;
	std::istringstream stream{std::string(header_slice)};
	std::string token;

	while (stream >> token) {
		if (token == "$enddefinitions") {
			while (stream >> token && token != "$end") {}
			break;
		} else if (token == "$timescale") {
			std::string ts;
			while (stream >> token && token != "$end") {
				if (!ts.empty()) ts.push_back(' ');
				ts.append(token);
			}
			if (!ts.empty()) timescale_ = ts;
		} else if (token == "$date") {
			std::string d;
			while (stream >> token && token != "$end") {
				if (!d.empty()) d.push_back(' ');
				d.append(token);
			}
			date_ = d;
		} else if (token == "$version") {
			std::string v;
			while (stream >> token && token != "$end") {
				if (!v.empty()) v.push_back(' ');
				v.append(token);
			}
			version_ = v;
		} else if (token == "$scope") {
			std::string type, name;
			stream >> type >> name;
			while (stream >> token && token != "$end") {}
			scope_stack.push_back(name);
		} else if (token == "$upscope") {
			while (stream >> token && token != "$end") {}
			if (!scope_stack.empty()) {
				scope_stack.pop_back();
			}
		} else if (token == "$var") {
			std::string var_type, size_str, id_code, ref;
			stream >> var_type >> size_str >> id_code >> ref;
			std::string slice;
			while (stream >> token && token != "$end") {
				if (token.front() == '[') {
					slice = token;
				}
			}

			int bit_width = 1;
			try {
				bit_width = std::stoi(size_str);
			} catch (...) {}

			std::string full_scope;
			for (const auto &sc : scope_stack) {
				if (!full_scope.empty()) full_scope.push_back('.');
				full_scope.append(sc);
			}

			std::string full_name = full_scope.empty() ? ref : std::format("{}.{}", full_scope, ref);

			vcd_signal sig;
			sig.full_name = full_name;
			sig.short_name = ref;
			sig.scope = full_scope;
			sig.id_code = id_code;
			sig.var_type = var_type;
			sig.bit_width = bit_width;
			sig.slice = slice;

			size_t idx = signals_.size();
			signals_.push_back(sig);
			id_to_signals_[id_code].push_back(idx);
			name_to_signal_idx_[full_name] = idx;
		} else {
			// Skip unknown token until $end if needed
			if (token.front() == '$') {
				while (stream >> token && token != "$end") {}
			}
		}
	}
}

const std::vector<vcd_transition> *vcd_parser::get_transitions(std::string_view id_code) const noexcept
{
	auto it = id_transitions_.find(id_code);
	if (it == id_transitions_.end()) {
		return nullptr;
	}
	return &it->second;
}

std::string vcd_parser::format_binary_as_hex(std::string_view bin)
{
	return binary_to_hex(bin);
}

void vcd_parser::parse_body_tokens(std::string_view content)
{
	id_transitions_.clear();
	timestamps_.clear();

	// Find the end of definitions
	size_t pos = content.find("$enddefinitions");
	if (pos != std::string_view::npos) {
		pos = content.find("$end", pos + 15);
		if (pos != std::string_view::npos) {
			pos += 4;
		} else {
			pos = content.size();
		}
	} else {
		pos = 0;
	}

	// Pre-size hash table to avoid rehashing during body scan
	if (!id_to_signals_.empty()) {
		id_transitions_.reserve(id_to_signals_.size());
	}

	auto is_ws = [](char c) noexcept -> bool {
		return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
	};

	// Zero-copy tokenizer directly over the memory-mapped VCD buffer
	const size_t n = content.size();
	auto next_token = [&]() noexcept -> std::string_view {
		while (pos < n && is_ws(content[pos])) {
			++pos;
		}
		if (pos >= n) {
			return {};
		}
		size_t start = pos;
		while (pos < n && !is_ws(content[pos])) {
			++pos;
		}
		return content.substr(start, pos - start);
	};

	uint64_t current_time = 0;
	bool has_time = false;
	bool out_of_order = false;

	auto record_transition = [&](std::string_view id, std::string_view val) {
		auto it = id_transitions_.find(id);
		if (it == id_transitions_.end()) {
			auto [inserted, _] = id_transitions_.emplace(std::string(id), std::vector<vcd_transition>{});
			it = inserted;
		}
		auto &vec = it->second;
		if (!vec.empty() && vec.back().timestamp == current_time) {
			vec.back().value.assign(val);
		} else {
			if (!vec.empty() && current_time < vec.back().timestamp) {
				out_of_order = true;
			}
			vec.push_back(vcd_transition{current_time, std::string(val)});
		}
	};

	while (true) {
		std::string_view token = next_token();
		if (token.empty()) {
			break;
		}

		char first = token.front();
		if (first == '#') {
			uint64_t parsed_time = 0;
			const char *begin = token.data() + 1;
			const char *end = token.data() + token.size();
			auto [ptr, ec] = std::from_chars(begin, end, parsed_time);
			if (ec == std::errc{} && ptr != begin) {
				current_time = parsed_time;
				if (!has_time) {
					start_time_ = current_time;
					has_time = true;
				}
				end_time_ = current_time;
				if (timestamps_.empty() || timestamps_.back() != current_time) {
					timestamps_.push_back(current_time);
				}
			}
		} else if (first == 'b' || first == 'B' || first == 'r' || first == 'R' || first == 's' || first == 'S') {
			// Vector, real, or string format: b0011 <id>, r1.5 <id>, sIDLE <id>
			std::string_view val = token.substr(1);
			std::string_view id = next_token();
			if (!id.empty()) {
				record_transition(id, val);
			}
		} else if (first == '0' || first == '1' || first == 'x' || first == 'X' || first == 'z' || first == 'Z') {
			if (token.size() > 1) {
				// Scalar format: 0<id> or 1<id>
				std::string_view val = token.substr(0, 1);
				std::string_view id = token.substr(1);
				record_transition(id, val);
			}
		} else if (first == '$') {
			// Only $comment ... $end contains free-form text to discard.
			// IEEE-1364 dump commands ($dumpvars, $dumpall, $dumpon, $dumpoff) wrap
			// real value changes at the current timestamp, so consume only the directive
			// token (and its closing $end) while parsing the enclosed transitions normally.
			if (token == "$comment") {
				while (true) {
					std::string_view skip = next_token();
					if (skip.empty() || skip == "$end") {
						break;
					}
				}
			}
		}
	}

	// Preserve sorted invariant if a non-standard VCD had out-of-order timestamps
	if (out_of_order) {
		for (auto &[id, vec] : id_transitions_) {
			std::ranges::stable_sort(vec, [](const vcd_transition &a, const vcd_transition &b) {
				return a.timestamp < b.timestamp;
			});
			// Deduplicate identical timestamps, keeping the last recorded value
			auto write = vec.begin();
			for (auto read = vec.begin(); read != vec.end(); ++read) {
				if (write != vec.begin() && std::prev(write)->timestamp == read->timestamp) {
					std::prev(write)->value = std::move(read->value);
				} else {
					if (write != read) {
						*write = std::move(*read);
					}
					++write;
				}
			}
			vec.erase(write, vec.end());
		}
	}
}

const vcd_signal *vcd_parser::find_signal(std::string_view name_or_path, std::string_view preferred_scope) const
{
	while (!name_or_path.empty() && (name_or_path.front() == '*' || name_or_path.front() == '.')) {
		name_or_path.remove_prefix(1);
	}
	if (name_or_path.empty()) {
		return nullptr;
	}

	// 1. Exact full-name match
	auto it = name_to_signal_idx_.find(std::string(name_or_path));
	if (it != name_to_signal_idx_.end()) {
		return &signals_[it->second];
	}

	// Helper to check case-insensitive match
	auto iequals = [](std::string_view a, std::string_view b) {
		return std::ranges::equal(a, b, [](char c1, char c2) {
			return std::tolower(static_cast<unsigned char>(c1)) == std::tolower(static_cast<unsigned char>(c2));
		});
	};

	// 2. Hierarchical suffix match (e.g. query "uut.cpu8008.opcode" or "cpu8008.opcode")
	std::string dot_query = std::format(".{}", name_or_path);
	std::vector<const vcd_signal *> suffix_matches;
	std::vector<const vcd_signal *> leaf_matches;

	for (const auto &sig : signals_) {
		if (sig.full_name.ends_with(dot_query) || iequals(sig.full_name, name_or_path)) {
			suffix_matches.push_back(&sig);
		} else if (sig.short_name == name_or_path || iequals(sig.short_name, name_or_path)) {
			leaf_matches.push_back(&sig);
		}
	}

	// Helper to pick candidate matching preferred_scope
	auto pick_preferred = [&](const std::vector<const vcd_signal *> &candidates) -> const vcd_signal * {
		if (candidates.empty()) return nullptr;
		if (candidates.size() == 1) return candidates.front();

		if (!preferred_scope.empty()) {
			// Count matching dot-delimited hierarchy segments (e.g. "tb.alu1" vs "tb.alu16"
			// only shares 1 segment "tb", not 7 raw characters), breaking ties by shallowest scope.
			auto shared_segments = [](std::string_view a, std::string_view b) noexcept -> size_t {
				size_t segs = 0;
				size_t pa = 0;
				size_t pb = 0;
				while (pa < a.size() && pb < b.size()) {
					size_t da = a.find('.', pa);
					size_t db = b.find('.', pb);
					std::string_view sa = (da == std::string_view::npos) ? a.substr(pa) : a.substr(pa, da - pa);
					std::string_view sb = (db == std::string_view::npos) ? b.substr(pb) : b.substr(pb, db - pb);
					if (sa != sb) {
						break;
					}
					++segs;
					if (da == std::string_view::npos || db == std::string_view::npos) {
						break;
					}
					pa = da + 1;
					pb = db + 1;
				}
				return segs;
			};

			const vcd_signal *best = nullptr;
			size_t best_segs = 0;
			size_t best_dots = std::numeric_limits<size_t>::max();
			for (const auto *cand : candidates) {
				if (cand->scope == preferred_scope) {
					return cand;
				}
				size_t segs = shared_segments(cand->scope, preferred_scope);
				size_t dots = static_cast<size_t>(std::ranges::count(cand->full_name, '.'));
				if (segs > best_segs || (segs == best_segs && segs > 0 && dots < best_dots)) {
					best_segs = segs;
					best_dots = dots;
					best = cand;
				}
			}
			if (best && best_segs > 0) {
				return best;
			}
		}

		// If no preferred scope match, pick the shallowest scope depth
		const vcd_signal *shallowest = candidates.front();
		size_t min_dots = std::ranges::count(shallowest->full_name, '.');
		for (size_t i = 1; i < candidates.size(); ++i) {
			size_t dots = std::ranges::count(candidates[i]->full_name, '.');
			if (dots < min_dots) {
				min_dots = dots;
				shallowest = candidates[i];
			}
		}
		return shallowest;
	};

	if (!suffix_matches.empty()) {
		return pick_preferred(suffix_matches);
	}

	if (!leaf_matches.empty()) {
		return pick_preferred(leaf_matches);
	}

	// 3. Wildcard fallback if name_or_path contains '*' or '?'
	if (name_or_path.find('*') != std::string_view::npos || name_or_path.find('?') != std::string_view::npos) {
		std::vector<const vcd_signal *> wild_matches;
		for (const auto &sig : signals_) {
			if (wildcard_match(name_or_path, sig.full_name) || wildcard_match(name_or_path, sig.short_name)) {
				wild_matches.push_back(&sig);
			}
		}
		if (!wild_matches.empty()) {
			return pick_preferred(wild_matches);
		}
	}

	return nullptr;
}

std::vector<std::string> vcd_parser::suggest_similar_signals(std::string_view name_or_path,
                                                             std::string_view preferred_scope,
                                                             size_t max_results) const
{
	if (name_or_path.empty() || signals_.empty() || max_results == 0) {
		return {};
	}
	if (name_or_path.starts_with("x:") || name_or_path.starts_with("b:") || name_or_path.starts_with("d:")) {
		name_or_path.remove_prefix(2);
	}

	auto to_lower = [](std::string_view sv) -> std::string {
		std::string s(sv);
		for (char &c : s) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return s;
	};
	auto split_tokens = [](std::string_view sv) -> std::vector<std::string> {
		std::vector<std::string> toks;
		size_t i = 0;
		while (i < sv.size()) {
			while (i < sv.size() && (sv[i] == '_' || sv[i] == '.' || sv[i] == '[' || sv[i] == ']')) {
				++i;
			}
			size_t s = i;
			while (i < sv.size() && sv[i] != '_' && sv[i] != '.' && sv[i] != '[' && sv[i] != ']') {
				++i;
			}
			if (i > s) {
				toks.emplace_back(sv.substr(s, i - s));
			}
		}
		return toks;
	};
	auto levenshtein = [](std::string_view a, std::string_view b) -> size_t {
		const size_t n = a.size();
		const size_t m = b.size();
		if (n == 0) return m;
		if (m == 0) return n;
		if (n > 64 || m > 64) return 999;
		std::vector<size_t> prev(m + 1), cur(m + 1);
		for (size_t j = 0; j <= m; ++j) prev[j] = j;
		for (size_t i = 1; i <= n; ++i) {
			cur[0] = i;
			for (size_t j = 1; j <= m; ++j) {
				const size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
				cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
			}
			std::swap(prev, cur);
		}
		return prev[m];
	};

	std::string req_scope_low;
	std::string req_scope_last;
	std::string req_leaf_low;
	if (size_t dot = name_or_path.rfind('.'); dot != std::string_view::npos) {
		req_scope_low = to_lower(name_or_path.substr(0, dot));
		req_leaf_low = to_lower(name_or_path.substr(dot + 1));
		if (size_t sdot = req_scope_low.rfind('.'); sdot != std::string::npos) {
			req_scope_last = req_scope_low.substr(sdot + 1);
		} else {
			req_scope_last = req_scope_low;
		}
	} else {
		req_leaf_low = to_lower(name_or_path);
	}
	const std::string pref_scope_low = to_lower(preferred_scope);
	const auto req_toks = split_tokens(req_leaf_low);

	struct scored_sig {
		int score{0};
		std::string full_name;
	};
	std::vector<scored_sig> scored;
	std::set<std::string> seen;

	for (const auto &sig : signals_) {
		if (!seen.insert(sig.full_name).second) {
			continue;
		}
		const std::string sig_scope_low = to_lower(sig.scope);
		const std::string sig_leaf_low = to_lower(sig.short_name);

		int scope_score = 0;
		if (!req_scope_low.empty()) {
			if (sig_scope_low == req_scope_low ||
			    (sig_scope_low.size() > req_scope_low.size() &&
			     sig_scope_low.ends_with(req_scope_low) &&
			     sig_scope_low[sig_scope_low.size() - req_scope_low.size() - 1] == '.')) {
				scope_score = 100;
			} else if (!req_scope_last.empty() && sig_scope_low.find(req_scope_last) != std::string::npos) {
				scope_score = 60;
			}
		} else if (!pref_scope_low.empty()) {
			if (sig_scope_low == pref_scope_low || sig_scope_low.find(pref_scope_low) != std::string::npos) {
				scope_score = 40;
			}
		}

		int leaf_score = 0;
		if (sig_leaf_low == req_leaf_low) {
			leaf_score = 90;
		} else {
			if (req_leaf_low.size() >= 3 && sig_leaf_low.find(req_leaf_low) != std::string::npos) {
				leaf_score = std::max(leaf_score, 50);
			} else if (sig_leaf_low.size() >= 3 && req_leaf_low.find(sig_leaf_low) != std::string::npos) {
				leaf_score = std::max(leaf_score, 40);
			}
			// Token overlap (e.g. `iss_valid` vs `issue_valid` or `iss_vld`)
			const auto sig_toks = split_tokens(sig_leaf_low);
			int tok_score = 0;
			for (const auto &rt : req_toks) {
				for (const auto &st : sig_toks) {
					if (rt == st) {
						tok_score += 22;
						break;
					}
					if (rt.size() >= 3 && st.size() >= 3 && (st.starts_with(rt) || rt.starts_with(st))) {
						tok_score += 14;
						break;
					}
				}
			}
			leaf_score = std::max(leaf_score, std::min(tok_score, 66));

			const size_t dist = levenshtein(req_leaf_low, sig_leaf_low);
			const size_t max_len = std::max(req_leaf_low.size(), sig_leaf_low.size());
			if (dist <= 3 && dist * 2 <= max_len) {
				leaf_score = std::max(leaf_score, static_cast<int>(45 - dist * 10));
			}
		}

		if (leaf_score >= 14) {
			scored.push_back({scope_score + leaf_score, sig.full_name});
		}
	}

	std::stable_sort(scored.begin(), scored.end(), [](const scored_sig &a, const scored_sig &b) {
		if (a.score != b.score) return a.score > b.score;
		return a.full_name.size() < b.full_name.size();
	});

	std::vector<std::string> out;
	out.reserve(std::min(max_results, scored.size()));
	for (size_t i = 0; i < scored.size() && out.size() < max_results; ++i) {
		out.push_back(scored[i].full_name);
	}
	return out;
}

std::string vcd_parser::format_signal_not_found_error(std::string_view requested_name,
                                                      std::string_view display_vcd_path,
                                                      std::string_view preferred_scope,
                                                      bool cli_mode) const
{
	std::string msg = display_vcd_path.empty()
	                      ? std::format("Signal '{}' not found in VCD file.", requested_name)
	                      : std::format("Signal '{}' not found in `{}`.", requested_name, display_vcd_path);

	const auto suggestions = suggest_similar_signals(requested_name, preferred_scope, 5);
	if (!suggestions.empty()) {
		msg += " Did you mean: ";
		for (size_t i = 0; i < suggestions.size(); ++i) {
			if (i > 0) msg += ", ";
			msg += std::format("`{}`", suggestions[i]);
		}
		msg += "?";
	}

	// Pick the most helpful scope to pass to `vcd_file_info`
	std::string scope_hint;
	if (!suggestions.empty()) {
		if (size_t dot = suggestions.front().rfind('.'); dot != std::string::npos) {
			scope_hint = suggestions.front().substr(0, dot);
		}
	} else if (!preferred_scope.empty()) {
		scope_hint = std::string(preferred_scope);
	}

	const std::string_view path_for_hint = display_vcd_path.empty() ? std::string_view(file_path_) : display_vcd_path;
	if (cli_mode) {
		if (!scope_hint.empty()) {
			msg += std::format(" Run `turbostar-verilog vcd-info {} --scope {}` to list available signals.",
			                   path_for_hint, scope_hint);
		} else {
			msg += std::format(" Run `turbostar-verilog vcd-info {}` to list available signals.", path_for_hint);
		}
	} else {
		if (!scope_hint.empty()) {
			msg += std::format(" Use `vcd_file_info(path=\"{}\", scope=\"{}\")` to list available signals.",
			                   path_for_hint, scope_hint);
		} else {
			msg += std::format(" Use `vcd_file_info(path=\"{}\")` to list available signals.", path_for_hint);
		}
	}
	return msg;
}

std::vector<const vcd_signal *> vcd_parser::filter_signals(std::string_view scope_filter, std::string_view glob_pattern) const
{
	std::vector<const vcd_signal *> result;
	for (const auto &sig : signals_) {
		if (!scope_filter.empty()) {
			if (sig.scope != scope_filter && !sig.scope.starts_with(std::string(scope_filter) + ".")) {
				continue;
			}
		}
		if (!glob_pattern.empty()) {
			if (!wildcard_match(glob_pattern, sig.full_name) && !wildcard_match(glob_pattern, sig.short_name)) {
				continue;
			}
		}
		result.push_back(&sig);
	}
	return result;
}

std::optional<vcd_clock_info> vcd_parser::analyze_clock(std::string_view clock_signal_name) const
{
	const vcd_signal *sig = find_signal(clock_signal_name);
	if (!sig) return std::nullopt;

	auto it = id_transitions_.find(sig->id_code);
	if (it == id_transitions_.end()) return std::nullopt;

	const auto &transitions = it->second;
	vcd_clock_info info;
	info.signal_name = sig->full_name;

	std::string last_val;
	std::vector<uint64_t> posedges;
	std::vector<uint64_t> negedges;

	for (const auto &[time, val] : transitions) {
		if (val == "1" && last_val == "0") {
			posedges.push_back(time);
		} else if (val == "0" && last_val == "1") {
			negedges.push_back(time);
		}
		last_val = val;
	}

	info.posedge_count = posedges.size();
	info.negedge_count = negedges.size();

	if (posedges.size() >= 2) {
		info.first_edge_time = posedges[0];
		// Calculate average period over available posedges
		uint64_t total_delta = posedges.back() - posedges.front();
		info.period = total_delta / (posedges.size() - 1);
	} else if (!posedges.empty()) {
		info.first_edge_time = posedges[0];
		info.period = 0;
	}

	return info;
}

std::optional<vcd_clock_info> vcd_parser::detect_clock() const
{
	// Candidate signals: 1-bit wire/reg with name containing "clk" or "clock", or highest toggle rate
	std::string best_clock;
	size_t max_toggles = 0;

	for (const auto &sig : signals_) {
		if (sig.bit_width != 1) continue;
		std::string lower_name = sig.short_name;
		std::ranges::transform(lower_name, lower_name.begin(), [](unsigned char c) { return std::tolower(c); });

		auto it = id_transitions_.find(sig.id_code);
		if (it == id_transitions_.end()) continue;

		size_t toggles = it->second.size();
		if (lower_name.find("clk") != std::string::npos || lower_name.find("clock") != std::string::npos) {
			if (toggles > max_toggles) {
				max_toggles = toggles;
				best_clock = sig.full_name;
			}
		}
	}

	if (!best_clock.empty()) {
		return analyze_clock(best_clock);
	}

	// Fallback to 1-bit signal with highest transition count ONLY if it is genuinely periodic
	// (prevents combinational/clockless testbenches from picking a random toggling data bit as "clock").
	auto is_periodic_clock = [](const std::vector<vcd_transition> &transitions) -> bool {
		std::string last_val;
		std::vector<uint64_t> posedges;
		for (const auto &[time, val] : transitions) {
			if (val == "1" && last_val == "0") {
				posedges.push_back(time);
			}
			last_val = val;
		}
		if (posedges.size() < 4) {
			return false;
		}
		std::vector<uint64_t> deltas;
		deltas.reserve(posedges.size() - 1);
		for (size_t i = 1; i < posedges.size(); ++i) {
			deltas.push_back(posedges[i] - posedges[i - 1]);
		}
		std::vector<uint64_t> sorted_deltas = deltas;
		std::nth_element(sorted_deltas.begin(), sorted_deltas.begin() + sorted_deltas.size() / 2, sorted_deltas.end());
		const uint64_t median = sorted_deltas[sorted_deltas.size() / 2];
		if (median == 0) {
			return false;
		}
		size_t matching = 0;
		for (uint64_t d : deltas) {
			if (d == median) {
				++matching;
			}
		}
		return matching * 10 >= deltas.size() * 9; // >= 90% uniform period
	};

	for (const auto &sig : signals_) {
		if (sig.bit_width != 1) continue;
		auto it = id_transitions_.find(sig.id_code);
		if (it != id_transitions_.end() && it->second.size() > max_toggles && is_periodic_clock(it->second)) {
			max_toggles = it->second.size();
			best_clock = sig.full_name;
		}
	}

	if (!best_clock.empty() && max_toggles >= 8) {
		return analyze_clock(best_clock);
	}

	return std::nullopt;
}

std::vector<vcd_sample_point> vcd_parser::sample_wave(
	std::string_view clock_signal,
	std::string_view edge_mode,
	const std::vector<std::string> &requested_signals,
	std::optional<size_t> start_tick,
	std::optional<size_t> end_tick,
	std::optional<uint64_t> start_time,
	std::optional<uint64_t> end_time,
	size_t max_rows,
	std::string &out_error,
	bool collapse_idle,
	char default_radix,
	std::string_view initial_preferred_scope,
	bool use_qualifiers
) const
{
	const vcd_signal *clk_sig = find_signal(clock_signal);
	if (!clk_sig) {
		out_error = std::format("Clock signal not found: {}", clock_signal);
		return {};
	}

	auto clk_it = id_transitions_.find(clk_sig->id_code);
	if (clk_it == id_transitions_.end()) {
		out_error = std::format("No transitions recorded for clock: {}", clock_signal);
		return {};
	}

	// Prepare signal mappings and formats
	struct requested_desc {
		std::string key;
		char format_override{' '}; // 'x' for hex, 'b' for binary, 'd' for decimal
		const vcd_signal *signal{nullptr};
		const vcd_signal *qualifier_signal{nullptr};
		bool qualifier_active_low{false};
		const std::vector<vcd_transition> *sig_trans{nullptr};
		size_t sig_idx{0};
		std::string_view cur_val;
		const std::vector<vcd_transition> *qual_trans{nullptr};
		size_t qual_idx{0};
		std::string_view cur_qual_val;
	};

	std::vector<requested_desc> reqs;
	reqs.reserve(requested_signals.size());
	std::string last_resolved_scope(initial_preferred_scope);

	for (const auto &req_str : requested_signals) {
		requested_desc desc;
		desc.key = req_str;
		std::string_view lookup_name = req_str;
		if (lookup_name.starts_with("x:") || lookup_name.starts_with("b:") || lookup_name.starts_with("d:")) {
			desc.format_override = lookup_name[0];
			lookup_name.remove_prefix(2);
		}
		desc.signal = find_signal(lookup_name, last_resolved_scope);
		if (!desc.signal) {
			out_error = format_signal_not_found_error(req_str, file_path_, last_resolved_scope, /*cli_mode=*/false);
			return {};
		}
		last_resolved_scope = desc.signal->scope;
		desc.sig_trans = get_transitions(desc.signal->id_code);

		// Check if signal has a qualifier bound via registered qualifier hooks
		auto qual_lookup = g_qualifier_lookup.load(std::memory_order_acquire);
		auto [qual_name, active_low] = (use_qualifiers && qual_lookup != nullptr)
			? qual_lookup(file_path_, desc.signal->full_name)
			: std::pair<std::string, bool>{"", false};
		if (!qual_name.empty()) {
			desc.qualifier_signal = find_signal(qual_name, desc.signal->scope);
			desc.qualifier_active_low = active_low;
			if (desc.qualifier_signal) {
				desc.qual_trans = get_transitions(desc.qualifier_signal->id_code);
			}
		}

		reqs.push_back(std::move(desc));
	}

	// Collect sample events (timestamps and edges)
	struct edge_event {
		uint64_t timestamp;
		std::string edge;
	};
	std::vector<edge_event> sample_events;

	std::string last_clk_val;
	for (const auto &[time, val] : clk_it->second) {
		bool is_posedge = (val == "1" && last_clk_val == "0");
		bool is_negedge = (val == "0" && last_clk_val == "1");

		if (is_posedge && (edge_mode == "posedge" || edge_mode == "both")) {
			sample_events.push_back({time, "posedge"});
		} else if (is_negedge && (edge_mode == "negedge" || edge_mode == "both")) {
			sample_events.push_back({time, "negedge"});
		}
		last_clk_val = val;
	}

	// Apply filtering (tick range, time range, max_rows)
	size_t first_tick = start_tick.value_or(0);
	size_t last_tick = end_tick.value_or(sample_events.size() > 0 ? sample_events.size() - 1 : 0);

	std::vector<vcd_sample_point> results;

	// State tracking for collapsing consecutive identical idle cycles
	bool has_current_run = false;
	std::map<std::string, std::string> current_run_values;
	std::vector<vcd_sample_point> pending_repeats;
	size_t collapsed_extra_count = 0;
	size_t collapsed_last_tick = 0;
	uint64_t collapsed_last_timestamp = 0;

	auto flush_repeats = [&]() {
		if (collapsed_extra_count > 0) {
			if ((max_rows == 0 || results.size() < max_rows) && !pending_repeats.empty()) {
				vcd_sample_point collapsed;
				collapsed.tick = pending_repeats.front().tick;
				collapsed.end_tick = collapsed_last_tick;
				collapsed.timestamp = pending_repeats.front().timestamp;
				collapsed.end_timestamp = collapsed_last_timestamp;
				collapsed.edge = pending_repeats.front().edge;
				collapsed.collapsed_count = pending_repeats.size() + collapsed_extra_count;
				collapsed.signal_values = pending_repeats.front().signal_values;
				collapsed.signal_raw_values = pending_repeats.front().signal_raw_values;
				collapsed.signal_full_names = pending_repeats.front().signal_full_names;
				results.push_back(std::move(collapsed));
			}
		} else {
			for (auto &p : pending_repeats) {
				if (max_rows > 0 && results.size() >= max_rows) break;
				results.push_back(std::move(p));
			}
		}
		pending_repeats.clear();
		collapsed_extra_count = 0;
	};

	for (size_t i = 0; i < sample_events.size(); ++i) {
		const auto &event = sample_events[i];

		// Filter by tick index before advancing per-signal transition cursors
		if (i < first_tick) continue;
		if (i > last_tick) break;

		// Filter by time window if specified
		if (start_time.has_value() && event.timestamp < *start_time) continue;
		if (end_time.has_value() && event.timestamp > *end_time) break;

		vcd_sample_point pt;
		pt.tick = i;
		pt.timestamp = event.timestamp;
		pt.edge = event.edge;

		// Advance monotonic per-signal cursors up to event.timestamp in O(transitions) amortized time
		for (auto &r : reqs) {
			if (r.sig_trans) {
				const auto &vec = *r.sig_trans;
				while (r.sig_idx < vec.size() && vec[r.sig_idx].timestamp <= event.timestamp) {
					r.cur_val = vec[r.sig_idx].value;
					++r.sig_idx;
				}
			}
			if (r.qual_trans) {
				const auto &qvec = *r.qual_trans;
				while (r.qual_idx < qvec.size() && qvec[r.qual_idx].timestamp <= event.timestamp) {
					r.cur_qual_val = qvec[r.qual_idx].value;
					++r.qual_idx;
				}
			}

			// Check qualifier validity if present
			bool is_valid = true;
			if (r.qualifier_signal) {
				auto qual_valid = g_qualifier_valid.load(std::memory_order_acquire);
				if (qual_valid != nullptr) {
					is_valid = qual_valid(r.cur_qual_val, r.qualifier_active_low);
				}
			}

			if (!is_valid) {
				pt.signal_values[r.key] = "-";
				pt.signal_raw_values[r.key] = "-";
				pt.signal_full_names[r.key] = r.signal->full_name;
				continue;
			}

			std::string_view raw_sv = r.cur_val.empty() ? std::string_view("x") : r.cur_val;

			std::string formatted;
			char eff_fmt = (r.format_override != ' ')
				? r.format_override
				: (r.signal->bit_width > 1 ? default_radix : 'b');
			if (eff_fmt == 'b') {
				formatted = std::string(raw_sv);
			} else if (eff_fmt == 'd') {
				formatted = binary_to_dec(raw_sv);
			} else {
				formatted = binary_to_hex(raw_sv);
			}
			pt.signal_values[r.key] = std::move(formatted);
			pt.signal_raw_values[r.key] = std::string(raw_sv);
			pt.signal_full_names[r.key] = r.signal->full_name;
		}

		if (!collapse_idle) {
			if (max_rows > 0 && results.size() >= max_rows) break;
			results.push_back(std::move(pt));
		} else {
			if (!has_current_run) {
				current_run_values = pt.signal_values;
				results.push_back(std::move(pt));
				has_current_run = true;
			} else {
				bool identical = (pt.signal_values == current_run_values);
				if (identical) {
					if (pending_repeats.size() < 2) {
						pending_repeats.push_back(std::move(pt));
					} else {
						collapsed_extra_count++;
						collapsed_last_tick = pt.tick;
						collapsed_last_timestamp = pt.timestamp;
					}
				} else {
					flush_repeats();
					if (max_rows > 0 && results.size() >= max_rows) {
						break;
					}

					current_run_values = pt.signal_values;
					results.push_back(std::move(pt));
				}
			}

			if (max_rows > 0 && results.size() >= max_rows) {
				break;
			}
		}
	}

	if (collapse_idle && has_current_run) {
		flush_repeats();
	}

	return results;
}

bool vcd_parser::has_signal_transitions(const vcd_signal &sig) const noexcept
{
	auto it = id_transitions_.find(sig.id_code);
	if (it == id_transitions_.end() || it->second.size() < 2) {
		return false;
	}
	const auto &transitions = it->second;
	std::string_view initial_val = transitions.front().value;
	for (size_t i = 1; i < transitions.size(); ++i) {
		if (transitions[i].value != initial_val) {
			return true;
		}
	}
	return false;
}

vcd_signal_stats vcd_parser::compute_signal_stats(
	const vcd_signal &sig,
	std::string_view clock_signal,
	std::optional<size_t> start_tick,
	std::optional<size_t> end_tick,
	std::span<const uint64_t> cached_posedge_times
) const
{
	vcd_signal_stats stats;

	auto it = id_transitions_.find(sig.id_code);
	if (it == id_transitions_.end() || it->second.empty()) {
		return stats;
	}

	const auto &transitions = it->second;

	// Check if signal has any transition after simulation start (t > 0) or multiple entries
	// If only 1 entry at t == 0, it was only initialized and never toggled.
	bool has_real_toggle = false;
	uint64_t raw_first_toggle_time = 0;
	auto trans_it = transitions.begin();
	std::string_view initial_val = trans_it->value;
	++trans_it;

	while (trans_it != transitions.end()) {
		if (trans_it->value != initial_val) {
			has_real_toggle = true;
			raw_first_toggle_time = trans_it->timestamp;
			break;
		}
		++trans_it;
	}

	stats.has_transitions = has_real_toggle;
	if (!has_real_toggle) {
		return stats;
	}

	// Reuse caller-provided posedge timestamps when available; otherwise compute them once
	std::vector<uint64_t> owned_posedge_times;
	std::span<const uint64_t> posedge_times = cached_posedge_times;
	if (posedge_times.empty()) {
		std::string clk_name(clock_signal);
		if (clk_name.empty()) {
			auto detected = detect_clock();
			if (detected) {
				clk_name = detected->signal_name;
			}
		}

		const vcd_signal *clk_sig = !clk_name.empty() ? find_signal(clk_name) : nullptr;
		auto clk_it = clk_sig ? id_transitions_.find(clk_sig->id_code) : id_transitions_.end();

		if (clk_sig && clk_it != id_transitions_.end() && !clk_it->second.empty()) {
			const auto &clk_trans = clk_it->second;
			std::string clk_last;
			for (const auto &[t, val] : clk_trans) {
				if (val == "1" && clk_last == "0") {
					owned_posedge_times.push_back(t);
				}
				clk_last = val;
			}
			posedge_times = owned_posedge_times;
		}
	}

	if (!posedge_times.empty()) {
		if (posedge_times.size() > 1) {
			size_t total_cycles = posedge_times.size();
			size_t from_tick = start_tick.value_or(0);
			size_t to_tick = end_tick.value_or(total_cycles > 0 ? total_cycles - 1 : 0);

			if (from_tick > to_tick || from_tick >= total_cycles) {
				stats.has_transitions = false;
				stats.toggle_count = 0;
				stats.toggle_rate_percent = 0.0;
				return stats;
			}
			to_tick = std::min(to_tick, total_cycles - 1);

			// Check if signal has a registered qualifier
			auto qual_lookup = g_qualifier_lookup.load(std::memory_order_acquire);
			auto [qual_name, active_low] = (qual_lookup != nullptr)
				? qual_lookup(file_path_, sig.full_name)
				: std::pair<std::string, bool>{"", false};
			const vcd_signal *qual_sig = !qual_name.empty() ? find_signal(qual_name, sig.scope) : nullptr;
			const auto *qual_transitions = qual_sig ? get_transitions(qual_sig->id_code) : nullptr;

			// Monotonically advancing cursors over sorted transition vectors (O(cycles + transitions))
			size_t sig_idx = 0;
			std::string_view cur_sig_val;
			size_t qual_idx = 0;
			std::string_view cur_qual_val;

			std::string_view prev_val;
			size_t valid_cycles = 0;
			size_t toggled_cycles = 0;
			bool found_first_tick = false;

			for (size_t tick = from_tick; tick <= to_tick; ++tick) {
				uint64_t t = posedge_times[tick];
				bool is_valid = true;
				if (qual_transitions) {
					const auto &qvec = *qual_transitions;
					while (qual_idx < qvec.size() && qvec[qual_idx].timestamp <= t) {
						cur_qual_val = qvec[qual_idx].value;
						++qual_idx;
					}
					auto qual_valid = g_qualifier_valid.load(std::memory_order_acquire);
					if (qual_valid != nullptr) {
						is_valid = qual_valid(cur_qual_val, active_low);
					}
				}

				if (!is_valid) {
					// While masked/invalid, treat as inactive and do not count transitions
					prev_val = "-";
					continue;
				}

				while (sig_idx < transitions.size() && transitions[sig_idx].timestamp <= t) {
					cur_sig_val = transitions[sig_idx].value;
					++sig_idx;
				}

				valid_cycles++;
				std::string_view curr_val = cur_sig_val;

				if (valid_cycles > 1) {
					if (!prev_val.empty() && prev_val != "-" && curr_val != prev_val) {
						toggled_cycles++;
						if (!found_first_tick) {
							stats.first_toggle_tick = tick;
							stats.first_toggle_time = t;
							found_first_tick = true;
						}
					}
				}
				prev_val = curr_val;
			}

			// If signal has a qualifier or windowing is applied, has_transitions reflects whether it toggled in this active window
			if (qual_transitions || start_tick.has_value() || end_tick.has_value()) {
				stats.has_transitions = (toggled_cycles > 0);
			}

			stats.toggle_count = toggled_cycles;
			stats.toggle_rate_percent = (valid_cycles > 1)
				? (static_cast<double>(toggled_cycles) / static_cast<double>(valid_cycles - 1)) * 100.0
				: 0.0;

			if (!found_first_tick && stats.has_transitions) {
				stats.first_toggle_time = raw_first_toggle_time;
			}
			return stats;
		}
	}

	// Fallback to asynchronous transition counting if no clock
	stats.first_toggle_time = raw_first_toggle_time;
	size_t raw_changes = 0;
	std::string cur_val;
	for (const auto &[t, val] : transitions) {
		if (!cur_val.empty() && val != cur_val) {
			raw_changes++;
		}
		cur_val = val;
	}
	stats.toggle_count = raw_changes;
	// Without clock, percentage relative to total timestamps
	stats.toggle_rate_percent = timestamps_.size() > 1
		? (static_cast<double>(raw_changes) / static_cast<double>(timestamps_.size() - 1)) * 100.0
		: 0.0;

	return stats;
}

uint64_t vcd_parser::get_signal_since_time(const vcd_signal &sig, uint64_t target_time) const
{
	auto it = id_transitions_.find(sig.id_code);
	if (it == id_transitions_.end() || it->second.empty()) {
		return 0;
	}

	const auto &transitions = it->second;
	auto up = std::upper_bound(
		transitions.begin(), transitions.end(), target_time,
		[](uint64_t t, const vcd_transition &entry) noexcept { return t < entry.timestamp; }
	);
	if (up == transitions.begin()) {
		return 0;
	}
	--up;

	std::string_view val_at_target = up->value;
	uint64_t change_time = up->timestamp;
	auto scan = up;
	while (scan != transitions.begin()) {
		auto prev = std::prev(scan);
		if (prev->value == val_at_target) {
			change_time = prev->timestamp;
			scan = prev;
		} else {
			break;
		}
	}
	return change_time;
}

std::optional<std::string_view> vcd_parser::value_at(const vcd_signal &sig, uint64_t target_time,
                                                     uint64_t *out_since_time) const noexcept
{
	auto it = id_transitions_.find(sig.id_code);
	if (it == id_transitions_.end() || it->second.empty()) {
		return std::nullopt;
	}

	const auto &transitions = it->second;
	auto up = std::upper_bound(
		transitions.begin(), transitions.end(), target_time,
		[](uint64_t t, const vcd_transition &entry) noexcept { return t < entry.timestamp; }
	);
	if (up == transitions.begin()) {
		return std::nullopt;
	}
	--up;

	std::string_view val_at_target = up->value;
	if (out_since_time != nullptr) {
		uint64_t change_time = up->timestamp;
		auto scan = up;
		while (scan != transitions.begin()) {
			auto prev = std::prev(scan);
			if (prev->value == val_at_target) {
				change_time = prev->timestamp;
				scan = prev;
			} else {
				break;
			}
		}
		*out_since_time = change_time;
	}
	return val_at_target;
}

std::vector<uint64_t> vcd_parser::get_clock_edge_times(
	std::string_view clock_signal,
	std::string_view edge_mode
) const
{
	std::string clk_name(clock_signal);
	if (clk_name.empty()) {
		auto detected = detect_clock();
		if (detected) {
			clk_name = detected->signal_name;
		}
	}

	const vcd_signal *clk_sig = !clk_name.empty() ? find_signal(clk_name) : nullptr;
	auto clk_it = clk_sig ? id_transitions_.find(clk_sig->id_code) : id_transitions_.end();

	if (!clk_sig || clk_it == id_transitions_.end() || clk_it->second.empty()) {
		return {};
	}

	std::vector<uint64_t> edge_times;
	std::string last_clk_val;
	for (const auto &[time, val] : clk_it->second) {
		bool is_posedge = (val == "1" && last_clk_val == "0");
		bool is_negedge = (val == "0" && last_clk_val == "1");

		if (is_posedge && (edge_mode == "posedge" || edge_mode == "both")) {
			edge_times.push_back(time);
		} else if (is_negedge && (edge_mode == "negedge" || edge_mode == "both")) {
			edge_times.push_back(time);
		}
		last_clk_val = val;
	}

	return edge_times;
}

std::optional<size_t> vcd_parser::get_signal_since_tick(
	const vcd_signal &sig,
	uint64_t target_time,
	std::string_view clock_signal,
	std::string_view edge_mode,
	std::span<const uint64_t> cached_edge_times
) const
{
	uint64_t change_time = get_signal_since_time(sig, target_time);

	std::vector<uint64_t> local_edges;
	std::span<const uint64_t> edge_times = cached_edge_times;
	if (edge_times.empty()) {
		local_edges = get_clock_edge_times(clock_signal, edge_mode);
		edge_times = local_edges;
	}

	if (edge_times.empty()) {
		return std::nullopt;
	}

	if (change_time < edge_times.front()) {
		return std::nullopt; // Established prior to the first clock edge (initialization)
	}

	auto it = std::lower_bound(edge_times.begin(), edge_times.end(), change_time);
	if (it == edge_times.end()) {
		return edge_times.size() - 1;
	}
	return static_cast<size_t>(std::distance(edge_times.begin(), it));
}

} // namespace verilog
