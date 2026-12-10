#include "plugins/verilog/turbovcd.h"
#include "plugins/verilog/vcd_parser.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace
{

void write_err(char *err_buf, size_t err_cap, std::string_view msg) noexcept
{
	if (err_buf == nullptr || err_cap == 0) {
		return;
	}
	size_t n = std::min(msg.size(), err_cap - 1);
	if (n > 0) {
		std::memcpy(err_buf, msg.data(), n);
	}
	err_buf[n] = '\0';
}

// Find the byte offset of the VCD simulation body immediately following `$enddefinitions ... $end`.
size_t find_vcd_body_offset(std::string_view content) noexcept
{
	size_t enddef = content.find("$enddefinitions");
	if (enddef == std::string_view::npos) {
		return 0;
	}
	size_t end_tok = content.find("$end", enddef + 15);
	if (end_tok == std::string_view::npos) {
		size_t nl = content.find('\n', enddef);
		return (nl == std::string_view::npos) ? content.size() : (nl + 1);
	}
	return end_tok + 4;
}

// Decode a raw VCD scalar character ('0', '1', 'x', 'X', 'z', 'Z') into uint64_t + flags.
void decode_scalar(char c, uint64_t &out_val, uint8_t &out_flags) noexcept
{
	switch (c) {
	case '0':
		out_val = 0;
		out_flags = TURBOVCD_VAL_OK;
		break;
	case '1':
		out_val = 1;
		out_flags = TURBOVCD_VAL_OK;
		break;
	case 'x':
	case 'X':
		out_val = 0;
		out_flags = TURBOVCD_VAL_HAS_X;
		break;
	case 'z':
	case 'Z':
		out_val = 0;
		out_flags = TURBOVCD_VAL_HAS_Z;
		break;
	default:
		out_val = 0;
		out_flags = TURBOVCD_VAL_HAS_X;
		break;
	}
}

// Decode a raw VCD vector bitstring (without leading 'b'/'B') into uint64_t (low 64 bits) + flags.
void decode_vector(std::string_view bits, uint64_t &out_val, uint8_t &out_flags) noexcept
{
	uint64_t val = 0;
	uint8_t flags = TURBOVCD_VAL_OK;
	if (bits.size() > 64) {
		flags |= TURBOVCD_VAL_WIDE;
	}
	for (char c : bits) {
		if (c == '0') {
			val <<= 1;
		} else if (c == '1') {
			val = (val << 1) | 1ULL;
		} else if (c == 'x' || c == 'X') {
			val <<= 1;
			flags |= TURBOVCD_VAL_HAS_X;
		} else if (c == 'z' || c == 'Z') {
			val <<= 1;
			flags |= TURBOVCD_VAL_HAS_Z;
		}
	}
	out_val = val;
	out_flags = flags;
}

void fill_signal_struct(const verilog::vcd_signal &sig, size_t idx, turbovcd_signal_t &out) noexcept
{
	out.index = idx;
	out.full_name = sig.full_name.c_str();
	out.short_name = sig.short_name.c_str();
	out.scope = sig.scope.c_str();
	out.id_code = sig.id_code.c_str();
	out.var_type = sig.var_type.c_str();
	out.bit_width = sig.bit_width;
	out.slice = sig.slice.c_str();
}

} // namespace

struct turbovcd {
	verilog::vcd_parser parser;
	const char *mmap_data{nullptr};
	size_t mmap_size{0};
	std::string owned_buf; // Used when opened via turbovcd_parse_buffer
	size_t body_offset{0};
	bool body_loaded{false};

	~turbovcd()
	{
		if (mmap_data != nullptr && mmap_size > 0) {
			::munmap(const_cast<char *>(mmap_data), mmap_size);
		}
	}

	std::string_view view() const noexcept
	{
		if (mmap_data != nullptr) {
			return {mmap_data, mmap_size};
		}
		return owned_buf;
	}

	bool ensure_loaded(char *err_buf = nullptr, size_t err_cap = 0)
	{
		if (body_loaded) {
			return true;
		}
		std::string err;
		if (!parser.parse_all_buffer(view(), err, parser.get_file_path())) {
			write_err(err_buf, err_cap, err);
			return false;
		}
		body_loaded = true;
		return true;
	}
};

struct turbovcd_iter {
	const turbovcd *vcd{nullptr};
	std::string_view body;
	size_t cursor{0};

	bool want_posedge{true};
	bool want_negedge{false};
	uint64_t start_time{0};
	uint64_t end_time{0};

	// Subscription mapping: each unique subscribed VCD id_code maps to one sub_target.
	// Single-char printable ASCII IDs ('!'..'~', 94 slots) use O(1) array indexing;
	// multi-char IDs fall back to an allocation-free string_view hash map.
	struct sub_target {
		bool is_clock{false};
		std::vector<size_t> cols;
	};
	std::vector<sub_target> targets;
	std::array<int, 94> fast_id_map{};
	std::unordered_map<std::string_view, size_t> slow_id_map;

	// Current signal state across columns
	std::vector<uint64_t> values;
	std::vector<uint8_t> flags;
	std::vector<std::string> raw_strs;

	// Clock edge state across timestamps
	bool has_time{false};
	uint64_t cur_time{0};
	uint8_t prev_clk_state{2}; // 0='0', 1='1', 2=unknown
	uint8_t cur_clk_state{2};
	size_t yielded_ticks{0};
	bool done{false};

	// When paused at a timestamp boundary #next_time, remember next_time for the following call.
	bool has_pending_next_time{false};
	uint64_t pending_next_time{0};

	int lookup_target(std::string_view id) const noexcept
	{
		if (id.size() == 1) {
			unsigned char c = static_cast<unsigned char>(id[0]);
			if (c >= 33 && c <= 126) {
				return fast_id_map[c - 33];
			}
		}
		auto it = slow_id_map.find(id);
		return (it != slow_id_map.end()) ? static_cast<int>(it->second) : -1;
	}

	void apply_scalar(int tidx, char c)
	{
		const auto &tgt = targets[static_cast<size_t>(tidx)];
		if (tgt.is_clock) {
			cur_clk_state = (c == '0') ? 0 : (c == '1' ? 1 : 2);
		}
		if (!tgt.cols.empty()) {
			uint64_t v = 0;
			uint8_t fl = TURBOVCD_VAL_OK;
			decode_scalar(c, v, fl);
			for (size_t col : tgt.cols) {
				values[col] = v;
				flags[col] = fl;
				raw_strs[col].assign(1, c);
			}
		}
	}

	void apply_vector(int tidx, std::string_view bits)
	{
		const auto &tgt = targets[static_cast<size_t>(tidx)];
		if (tgt.is_clock && !bits.empty()) {
			char lsb = bits.back();
			cur_clk_state = (lsb == '0') ? 0 : (lsb == '1' ? 1 : 2);
		}
		if (!tgt.cols.empty()) {
			uint64_t v = 0;
			uint8_t fl = TURBOVCD_VAL_OK;
			decode_vector(bits, v, fl);
			for (size_t col : tgt.cols) {
				values[col] = v;
				flags[col] = fl;
				raw_strs[col].assign(bits.data(), bits.size());
			}
		}
	}

	uint8_t check_edge() const noexcept
	{
		if (prev_clk_state == 0 && cur_clk_state == 1 && want_posedge) {
			return TURBOVCD_EDGE_POSEDGE;
		}
		if (prev_clk_state == 1 && cur_clk_state == 0 && want_negedge) {
			return TURBOVCD_EDGE_NEGEDGE;
		}
		return TURBOVCD_EDGE_NONE;
	}
};

extern "C" {

TURBOVCD_API turbovcd_t *turbovcd_open(const char *untrusted_path, char *err_buf, size_t err_cap)
{
	if (untrusted_path == nullptr || untrusted_path[0] == '\0') {
		write_err(err_buf, err_cap, "VCD path is null or empty");
		return nullptr;
	}

	int fd = ::open(untrusted_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		write_err(err_buf, err_cap, std::format("Failed to open VCD file: {}", untrusted_path));
		return nullptr;
	}
	struct stat st {};
	if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		::close(fd);
		write_err(err_buf, err_cap, std::format("VCD path is not a regular file: {}", untrusted_path));
		return nullptr;
	}

	auto handle = std::make_unique<turbovcd>();
	size_t fsize = static_cast<size_t>(st.st_size);
	if (fsize > 0) {
		void *ptr = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
		::close(fd);
		if (ptr == MAP_FAILED) {
			write_err(err_buf, err_cap, std::format("Failed to mmap VCD file: {}", untrusted_path));
			return nullptr;
		}
		handle->mmap_data = static_cast<const char *>(ptr);
		handle->mmap_size = fsize;
	} else {
		::close(fd);
	}

	std::string err;
	if (!handle->parser.parse_header_buffer(handle->view(), err, untrusted_path)) {
		write_err(err_buf, err_cap, err);
		return nullptr;
	}
	handle->body_offset = find_vcd_body_offset(handle->view());
	return handle.release();
}

TURBOVCD_API turbovcd_t *turbovcd_parse_buffer(const char *untrusted_data, size_t len, char *err_buf, size_t err_cap)
{
	if (untrusted_data == nullptr && len > 0) {
		write_err(err_buf, err_cap, "VCD buffer is null with non-zero length");
		return nullptr;
	}

	auto handle = std::make_unique<turbovcd>();
	if (len > 0) {
		handle->owned_buf.assign(untrusted_data, len);
	}

	std::string err;
	if (!handle->parser.parse_header_buffer(handle->view(), err, "<buffer>")) {
		write_err(err_buf, err_cap, err);
		return nullptr;
	}
	handle->body_offset = find_vcd_body_offset(handle->view());
	return handle.release();
}

TURBOVCD_API bool turbovcd_load_all(turbovcd_t *vcd, char *err_buf, size_t err_cap)
{
	if (vcd == nullptr) {
		write_err(err_buf, err_cap, "Null turbovcd handle");
		return false;
	}
	return vcd->ensure_loaded(err_buf, err_cap);
}

TURBOVCD_API void turbovcd_close(turbovcd_t *vcd)
{
	delete vcd;
}

TURBOVCD_API const char *turbovcd_timescale(const turbovcd_t *vcd)
{
	return (vcd != nullptr) ? vcd->parser.get_timescale().c_str() : "";
}

TURBOVCD_API const char *turbovcd_date(const turbovcd_t *vcd)
{
	return (vcd != nullptr) ? vcd->parser.get_date().c_str() : "";
}

TURBOVCD_API const char *turbovcd_version(const turbovcd_t *vcd)
{
	return (vcd != nullptr) ? vcd->parser.get_version().c_str() : "";
}

TURBOVCD_API uint64_t turbovcd_start_time(turbovcd_t *vcd)
{
	if (vcd == nullptr || !vcd->ensure_loaded()) {
		return 0;
	}
	return vcd->parser.get_start_time();
}

TURBOVCD_API uint64_t turbovcd_end_time(turbovcd_t *vcd)
{
	if (vcd == nullptr || !vcd->ensure_loaded()) {
		return 0;
	}
	return vcd->parser.get_end_time();
}

TURBOVCD_API size_t turbovcd_signal_count(const turbovcd_t *vcd)
{
	return (vcd != nullptr) ? vcd->parser.get_signals().size() : 0;
}

TURBOVCD_API bool turbovcd_signal_get(const turbovcd_t *vcd, size_t idx, turbovcd_signal_t *out)
{
	if (vcd == nullptr || out == nullptr) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (idx >= sigs.size()) {
		return false;
	}
	fill_signal_struct(sigs[idx], idx, *out);
	return true;
}

TURBOVCD_API bool turbovcd_find_signal(const turbovcd_t *vcd,
                                       const char *untrusted_name,
                                       const char *untrusted_scope,
                                       turbovcd_signal_t *out)
{
	if (vcd == nullptr || untrusted_name == nullptr || out == nullptr) {
		return false;
	}
	std::string_view scope_sv = (untrusted_scope != nullptr) ? std::string_view(untrusted_scope) : std::string_view{};
	const auto *sig = vcd->parser.find_signal(untrusted_name, scope_sv);
	if (sig == nullptr) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	size_t idx = static_cast<size_t>(sig - sigs.data());
	if (idx >= sigs.size()) {
		return false;
	}
	fill_signal_struct(*sig, idx, *out);
	return true;
}

TURBOVCD_API size_t turbovcd_filter_signals(const turbovcd_t *vcd,
                                            const char *untrusted_scope,
                                            const char *untrusted_glob,
                                            size_t *out_indices,
                                            size_t cap)
{
	if (vcd == nullptr) {
		return 0;
	}
	std::string_view scope_sv = (untrusted_scope != nullptr) ? std::string_view(untrusted_scope) : std::string_view{};
	std::string_view glob_sv = (untrusted_glob != nullptr) ? std::string_view(untrusted_glob) : std::string_view{};
	auto matches = vcd->parser.filter_signals(scope_sv, glob_sv);
	const auto &sigs = vcd->parser.get_signals();
	if (out_indices != nullptr && cap > 0) {
		size_t n = std::min(matches.size(), cap);
		for (size_t i = 0; i < n; ++i) {
			out_indices[i] = static_cast<size_t>(matches[i] - sigs.data());
		}
	}
	return matches.size();
}

TURBOVCD_API turbovcd_iter_t *turbovcd_iter_create(turbovcd_t *vcd,
                                                   size_t clk_sig_idx,
                                                   const char *untrusted_edge_mode,
                                                   const size_t *sig_indices,
                                                   size_t num_signals,
                                                   uint64_t start_time,
                                                   uint64_t end_time)
{
	if (vcd == nullptr) {
		return nullptr;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (clk_sig_idx >= sigs.size()) {
		return nullptr;
	}
	if (num_signals > 0 && sig_indices == nullptr) {
		return nullptr;
	}
	for (size_t i = 0; i < num_signals; ++i) {
		if (sig_indices[i] >= sigs.size()) {
			return nullptr;
		}
	}

	std::string_view em = (untrusted_edge_mode != nullptr && untrusted_edge_mode[0] != '\0')
	                          ? std::string_view(untrusted_edge_mode)
	                          : std::string_view("posedge");
	bool want_pos = (em == "posedge" || em == "both");
	bool want_neg = (em == "negedge" || em == "both");
	if (!want_pos && !want_neg) {
		return nullptr;
	}

	auto it = std::make_unique<turbovcd_iter>();
	it->vcd = vcd;
	std::string_view full = vcd->view();
	it->body = (vcd->body_offset <= full.size()) ? full.substr(vcd->body_offset) : std::string_view{};
	it->want_posedge = want_pos;
	it->want_negedge = want_neg;
	it->start_time = start_time;
	it->end_time = end_time;
	it->fast_id_map.fill(-1);
	it->values.assign(num_signals, 0);
	it->flags.assign(num_signals, TURBOVCD_VAL_UNSET);
	it->raw_strs.resize(num_signals);

	auto register_id = [&](std::string_view id_sv) -> size_t {
		int existing = it->lookup_target(id_sv);
		if (existing >= 0) {
			return static_cast<size_t>(existing);
		}
		size_t tidx = it->targets.size();
		it->targets.push_back({});
		if (id_sv.size() == 1) {
			unsigned char c = static_cast<unsigned char>(id_sv[0]);
			if (c >= 33 && c <= 126) {
				it->fast_id_map[c - 33] = static_cast<int>(tidx);
				return tidx;
			}
		}
		it->slow_id_map.emplace(id_sv, tidx);
		return tidx;
	};

	size_t clk_tidx = register_id(sigs[clk_sig_idx].id_code);
	it->targets[clk_tidx].is_clock = true;

	for (size_t col = 0; col < num_signals; ++col) {
		size_t tidx = register_id(sigs[sig_indices[col]].id_code);
		it->targets[tidx].cols.push_back(col);
	}

	return it.release();
}

TURBOVCD_API bool turbovcd_iter_next(turbovcd_iter_t *it, turbovcd_row_t *out)
{
	if (it == nullptr || out == nullptr || it->done) {
		return false;
	}

	// If the previous call paused at a timestamp boundary #next_time, advance into next_time now.
	if (it->has_pending_next_time) {
		it->has_pending_next_time = false;
		if (it->end_time > 0 && it->pending_next_time > it->end_time) {
			it->done = true;
			return false;
		}
		it->cur_time = it->pending_next_time;
		it->has_time = true;
	}

	const char *base = it->body.data();
	const size_t len = it->body.size();

	while (it->cursor < len) {
		// Skip leading whitespace
		while (it->cursor < len) {
			char c = base[it->cursor];
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
				++it->cursor;
			} else {
				break;
			}
		}
		if (it->cursor >= len) {
			break;
		}

		// Find end of current line via memchr (fast SIMD skip for unsubscribed signals)
		const char *line_start = base + it->cursor;
		const size_t rem = len - it->cursor;
		const void *nl_ptr = std::memchr(line_start, '\n', rem);
		size_t line_len = (nl_ptr != nullptr) ? static_cast<size_t>(static_cast<const char *>(nl_ptr) - line_start) : rem;
		it->cursor += (nl_ptr != nullptr) ? (line_len + 1) : line_len;

		// Trim trailing whitespace/CR
		while (line_len > 0 && (line_start[line_len - 1] == '\r' || line_start[line_len - 1] == ' ' ||
		                        line_start[line_len - 1] == '\t')) {
			--line_len;
		}
		if (line_len == 0) {
			continue;
		}

		char lead = line_start[0];

		// 1. Timestamp line: #<uint64>
		if (lead == '#') {
			uint64_t next_time = 0;
			auto [ptr, ec] = std::from_chars(line_start + 1, line_start + line_len, next_time);
			if (ec != std::errc{}) {
				continue;
			}
			if (it->has_time) {
				uint8_t edge = it->check_edge();
				it->prev_clk_state = it->cur_clk_state;
				if (edge != TURBOVCD_EDGE_NONE && it->cur_time >= it->start_time &&
				    (it->end_time == 0 || it->cur_time <= it->end_time)) {
					it->has_pending_next_time = true;
					it->pending_next_time = next_time;
					out->tick = it->yielded_ticks++;
					out->timestamp = it->cur_time;
					out->edge = edge;
					out->values = it->values.empty() ? nullptr : it->values.data();
					out->flags = it->flags.empty() ? nullptr : it->flags.data();
					return true;
				}
			} else {
				// Snapshot initial $dumpvars clock state before the first explicit #timestamp
				it->prev_clk_state = it->cur_clk_state;
			}
			if (it->end_time > 0 && next_time > it->end_time) {
				it->done = true;
				return false;
			}
			it->cur_time = next_time;
			it->has_time = true;
			continue;
		}

		// 2. Scalar value change: <0|1|x|X|z|Z><id_code>
		if (lead == '0' || lead == '1' || lead == 'x' || lead == 'X' || lead == 'z' || lead == 'Z') {
			if (line_len >= 2) {
				std::string_view id(line_start + 1, line_len - 1);
				int tidx = it->lookup_target(id);
				if (tidx >= 0) {
					it->apply_scalar(tidx, lead);
				}
			}
			continue;
		}

		// 3. Vector value change: <b|B><bits> <id_code>
		if (lead == 'b' || lead == 'B') {
			const void *sp_ptr = std::memchr(line_start + 1, ' ', line_len - 1);
			if (sp_ptr != nullptr) {
				const char *sp = static_cast<const char *>(sp_ptr);
				std::string_view bits(line_start + 1, static_cast<size_t>(sp - (line_start + 1)));
				const char *id_start = sp + 1;
				const char *line_end = line_start + line_len;
				while (id_start < line_end && (*id_start == ' ' || *id_start == '\t')) {
					++id_start;
				}
				if (id_start < line_end) {
					std::string_view id(id_start, static_cast<size_t>(line_end - id_start));
					int tidx = it->lookup_target(id);
					if (tidx >= 0) {
						it->apply_vector(tidx, bits);
					}
				}
			}
			continue;
		}

		// 4. VCD directives ($dumpvars, $end, $comment ... $end, $dumpoff, $dumpon) & reals ('r'/'R')
		if (lead == '$') {
			std::string_view line_sv(line_start, line_len);
			if (line_sv.starts_with("$comment") && line_sv.find("$end") == std::string_view::npos) {
				size_t end_pos = it->body.find("$end", it->cursor);
				it->cursor = (end_pos == std::string_view::npos) ? len : (end_pos + 4);
			}
			continue;
		}
	}

	// End of body: flush final timestamp if it had a matching clock edge
	it->done = true;
	if (it->has_time) {
		uint8_t edge = it->check_edge();
		it->prev_clk_state = it->cur_clk_state;
		if (edge != TURBOVCD_EDGE_NONE && it->cur_time >= it->start_time &&
		    (it->end_time == 0 || it->cur_time <= it->end_time)) {
			out->tick = it->yielded_ticks++;
			out->timestamp = it->cur_time;
			out->edge = edge;
			out->values = it->values.empty() ? nullptr : it->values.data();
			out->flags = it->flags.empty() ? nullptr : it->flags.data();
			return true;
		}
	}
	return false;
}

TURBOVCD_API const char *turbovcd_iter_raw_str(const turbovcd_iter_t *it, size_t col)
{
	if (it == nullptr || col >= it->raw_strs.size()) {
		return "";
	}
	return it->raw_strs[col].c_str();
}

TURBOVCD_API void turbovcd_iter_destroy(turbovcd_iter_t *it)
{
	delete it;
}

TURBOVCD_API size_t turbovcd_transition_count(turbovcd_t *vcd, size_t sig_idx)
{
	if (vcd == nullptr || !vcd->ensure_loaded()) {
		return 0;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (sig_idx >= sigs.size()) {
		return 0;
	}
	const auto *trans = vcd->parser.get_transitions(sigs[sig_idx].id_code);
	return (trans != nullptr) ? trans->size() : 0;
}

TURBOVCD_API bool turbovcd_transition_get(turbovcd_t *vcd, size_t sig_idx, size_t t_idx, turbovcd_transition_t *out)
{
	if (vcd == nullptr || out == nullptr || !vcd->ensure_loaded()) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (sig_idx >= sigs.size()) {
		return false;
	}
	const auto *trans = vcd->parser.get_transitions(sigs[sig_idx].id_code);
	if (trans == nullptr || t_idx >= trans->size()) {
		return false;
	}
	out->timestamp = (*trans)[t_idx].timestamp;
	out->value = (*trans)[t_idx].value.c_str();
	return true;
}

TURBOVCD_API const char *turbovcd_value_at(turbovcd_t *vcd, size_t sig_idx, uint64_t target_time,
                                           uint64_t *out_since_time)
{
	if (vcd == nullptr || !vcd->ensure_loaded()) {
		return nullptr;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (sig_idx >= sigs.size()) {
		return nullptr;
	}
	auto val = vcd->parser.value_at(sigs[sig_idx], target_time, out_since_time);
	if (!val.has_value()) {
		return nullptr;
	}
	// Underlying storage is a null-terminated std::string inside id_transitions_.
	return val->data();
}

TURBOVCD_API bool turbovcd_detect_clock(turbovcd_t *vcd, turbovcd_clock_info_t *out)
{
	if (vcd == nullptr || out == nullptr || !vcd->ensure_loaded()) {
		return false;
	}
	auto info = vcd->parser.detect_clock();
	if (!info.has_value()) {
		return false;
	}
	const auto *sig = vcd->parser.find_signal(info->signal_name);
	if (sig == nullptr) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	out->signal_index = static_cast<size_t>(sig - sigs.data());
	out->period = info->period;
	out->first_edge_time = info->first_edge_time;
	out->posedge_count = info->posedge_count;
	out->negedge_count = info->negedge_count;
	return true;
}

TURBOVCD_API bool turbovcd_analyze_clock(turbovcd_t *vcd, size_t clk_sig_idx, turbovcd_clock_info_t *out)
{
	if (vcd == nullptr || out == nullptr || !vcd->ensure_loaded()) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (clk_sig_idx >= sigs.size()) {
		return false;
	}
	auto info = vcd->parser.analyze_clock(sigs[clk_sig_idx].full_name);
	if (!info.has_value()) {
		return false;
	}
	out->signal_index = clk_sig_idx;
	out->period = info->period;
	out->first_edge_time = info->first_edge_time;
	out->posedge_count = info->posedge_count;
	out->negedge_count = info->negedge_count;
	return true;
}

TURBOVCD_API size_t turbovcd_clock_edges(turbovcd_t *vcd, size_t clk_sig_idx, const char *untrusted_edge_mode,
                                         uint64_t *out_times, size_t cap)
{
	if (vcd == nullptr || !vcd->ensure_loaded()) {
		return 0;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (clk_sig_idx >= sigs.size()) {
		return 0;
	}
	std::string_view em = (untrusted_edge_mode != nullptr && untrusted_edge_mode[0] != '\0')
	                          ? std::string_view(untrusted_edge_mode)
	                          : std::string_view("posedge");
	auto edges = vcd->parser.get_clock_edge_times(sigs[clk_sig_idx].full_name, em);
	if (out_times != nullptr && cap > 0) {
		size_t n = std::min(edges.size(), cap);
		std::memcpy(out_times, edges.data(), n * sizeof(uint64_t));
	}
	return edges.size();
}

TURBOVCD_API bool turbovcd_compute_stats(turbovcd_t *vcd, size_t sig_idx, size_t clk_sig_idx,
                                         turbovcd_stats_t *out)
{
	if (vcd == nullptr || out == nullptr || !vcd->ensure_loaded()) {
		return false;
	}
	const auto &sigs = vcd->parser.get_signals();
	if (sig_idx >= sigs.size()) {
		return false;
	}
	std::string_view clk_name;
	if (clk_sig_idx != static_cast<size_t>(-1)) {
		if (clk_sig_idx >= sigs.size()) {
			return false;
		}
		clk_name = sigs[clk_sig_idx].full_name;
	}
	auto st = vcd->parser.compute_signal_stats(sigs[sig_idx], clk_name);
	out->has_transitions = st.has_transitions;
	out->has_first_toggle = st.first_toggle_time.has_value();
	out->first_toggle_tick = st.first_toggle_tick.value_or(0);
	out->first_toggle_time = st.first_toggle_time.value_or(0);
	out->toggle_rate_percent = st.toggle_rate_percent;
	out->toggle_count = st.toggle_count;
	return true;
}

TURBOVCD_API bool turbovcd_format_hex(const char *untrusted_raw_bin, char *buf, size_t cap)
{
	if (untrusted_raw_bin == nullptr || buf == nullptr || cap == 0) {
		return false;
	}
	std::string hex = verilog::vcd_parser::format_binary_as_hex(untrusted_raw_bin);
	if (hex.size() + 1 > cap) {
		return false;
	}
	std::memcpy(buf, hex.data(), hex.size() + 1);
	return true;
}

TURBOVCD_API bool turbovcd_to_u64(const char *untrusted_raw_bin, uint64_t *out_val)
{
	if (untrusted_raw_bin == nullptr || out_val == nullptr) {
		return false;
	}
	std::string_view sv(untrusted_raw_bin);
	if (sv.empty()) {
		return false;
	}
	if (sv.front() == 'b' || sv.front() == 'B') {
		sv.remove_prefix(1);
	}
	if (sv.empty() || sv.size() > 64) {
		return false;
	}
	uint64_t val = 0;
	for (char c : sv) {
		if (c == '0') {
			val <<= 1;
		} else if (c == '1') {
			val = (val << 1) | 1ULL;
		} else {
			return false;
		}
	}
	*out_val = val;
	return true;
}

} // extern "C"
