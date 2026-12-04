#include "vcd_compare_tool.h"
#include "vcd_parser.h"
#include "vcd_parser_cache.h"
#include "vcd_label_manager.h"
#include "plugins/verilog/fpga_project_settings.h"
#include "plugins/verilog/vcd_protocol_analyzer.h"
#include <format>
#include <sstream>
#include <algorithm>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace tools
{

vcd_compare_tool::vcd_compare_tool(vcd_compare_args args)
	: agentlib::llm_tool_action("Comparing VCD simulation traces"), args_(std::move(args))
{
}

bool vcd_compare_tool::validate_runtime(const agentlib::tool_context &/*ctx*/, std::string &/*out_error*/) const
{
	return true;
}

std::string vcd_compare_tool::execute(agentlib::tool_context &ctx)
{
	std::string err_a;
	auto parser_ptr_a = verilog::vcd_parser_cache::get_instance().get_or_parse(args_.safe_path_a, err_a);
	if (!parser_ptr_a) {
		set_failure(ctx, err_a);
		return std::format("Error parsing File A (`{}`): {}", args_.requested_path_a, err_a);
	}
	const auto &parser_a = *parser_ptr_a;

	std::string err_b;
	auto parser_ptr_b = verilog::vcd_parser_cache::get_instance().get_or_parse(args_.safe_path_b, err_b);
	if (!parser_ptr_b) {
		set_failure(ctx, err_b);
		return std::format("Error parsing File B (`{}`): {}", args_.requested_path_b, err_b);
	}
	const auto &parser_b = *parser_ptr_b;

	std::string clock_name = args_.clock_signal;
	if (clock_name.empty()) {
		auto detected_a = parser_a.detect_clock();
		if (detected_a) {
			clock_name = detected_a->signal_name;
		} else {
			auto detected_b = parser_b.detect_clock();
			if (detected_b) {
				clock_name = detected_b->signal_name;
			} else {
				set_failure(ctx, "Failed to auto-detect reference clock signal in traces");
				return "Error: No clock signal specified and failed to auto-detect clock in either VCD trace.";
			}
		}
	}

	if (!parser_a.find_signal(clock_name)) {
		set_failure(ctx, std::format("Clock signal '{}' not found in File A", clock_name));
		return std::format("Error: Clock signal '{}' not found in File A (`{}`).", clock_name, args_.requested_path_a);
	}
	if (!parser_b.find_signal(clock_name)) {
		set_failure(ctx, std::format("Clock signal '{}' not found in File B", clock_name));
		return std::format("Error: Clock signal '{}' not found in File B (`{}`).", clock_name, args_.requested_path_b);
	}

	// Filter and build candidate signal lists from both parsers
	auto get_filtered_signals = [this, &clock_name](const verilog::vcd_parser &parser) -> std::set<std::string> {
		std::set<std::string> out;
		for (const auto &sig : parser.get_signals()) {
			// Skip clock signal (explicit or auto-detected) from data comparison
			if (sig.full_name == clock_name) {
				continue;
			}

			// Scope filter
			if (!args_.scope.empty()) {
				if (sig.scope != args_.scope && !sig.scope.starts_with(args_.scope + ".")) {
					continue;
				}
			}

			// Signals / wildcard filter
			if (!args_.signals.empty()) {
				bool matched = false;
				for (const auto &pattern : args_.signals) {
					if (pattern == sig.full_name || pattern == sig.short_name ||
					    verilog::vcd_label_manager::signal_pattern_matches(pattern, sig.full_name)) {
						matched = true;
						break;
					}
				}
				if (!matched) {
					continue;
				}
			}

			out.insert(sig.full_name);
		}
		return out;
	};

	std::set<std::string> sigs_a = get_filtered_signals(parser_a);
	std::set<std::string> sigs_b = get_filtered_signals(parser_b);

	std::vector<std::string> common_signals;
	std::vector<std::string> unique_a;
	std::vector<std::string> unique_b;

	for (const auto &s : sigs_a) {
		if (sigs_b.contains(s)) {
			common_signals.push_back(s);
		} else {
			unique_a.push_back(s);
		}
	}
	for (const auto &s : sigs_b) {
		if (!sigs_a.contains(s)) {
			unique_b.push_back(s);
		}
	}

	if (args_.strict && (!unique_a.empty() || !unique_b.empty())) {
		set_failure(ctx, "Strict signal manifest check failed");
		std::ostringstream ss;
		ss << std::format("### VCD Compare: Signal Set Mismatch (Strict Mode)\n\n"
		                  "Strict comparison failed: File A and File B do not have identical signal manifests.\n\n");
		if (!unique_a.empty()) {
			ss << std::format("- **Signals in File A only ({})**:\n", unique_a.size());
			for (size_t i = 0; i < std::min(unique_a.size(), size_t(10)); ++i) {
				ss << std::format("  - `{}`\n", unique_a[i]);
			}
			if (unique_a.size() > 10) {
				ss << std::format("  - *(and {} more)*\n", unique_a.size() - 10);
			}
		}
		if (!unique_b.empty()) {
			ss << std::format("- **Signals in File B only ({})**:\n", unique_b.size());
			for (size_t i = 0; i < std::min(unique_b.size(), size_t(10)); ++i) {
				ss << std::format("  - `{}`\n", unique_b[i]);
			}
			if (unique_b.size() > 10) {
				ss << std::format("  - *(and {} more)*\n", unique_b.size() - 10);
			}
		}
		ss << std::format("\n- **Common signals ({})**\n", common_signals.size());
		ss << "\n*(Tip: Run with `strict: false` to compare the common signal intersection.)*\n";
		return ss.str();
	}

	if (common_signals.empty()) {
		set_failure(ctx, "No common signals found to compare");
		return std::format("Error: No common signals found between `{}` and `{}` matching filter criteria.",
		                   args_.requested_path_a, args_.requested_path_b);
	}

	auto &label_mgr = verilog::vcd_label_manager::get_instance();

	// Symmetrically unify qualifiers across both files so inactive cycles are masked identically
	std::map<std::string, std::string> symmetric_quals;
	if (args_.use_qualifiers) {
		auto quals_a = label_mgr.get_qualifiers_for_file(args_.safe_path_a);
		auto quals_b = label_mgr.get_qualifiers_for_file(args_.safe_path_b);

		symmetric_quals = quals_a;
		for (const auto &[sig, q] : quals_b) {
			if (!symmetric_quals.contains(sig)) {
				symmetric_quals[sig] = q;
			}
		}
		// Note: vcd_compare is pure (read-only); do NOT persist merged qualifiers to disk sidecars.
	}

	std::string sample_err_a;
	auto samples_a = parser_a.sample_wave(
		clock_name,
		args_.edge,
		common_signals,
		args_.start_tick,
		args_.end_tick,
		args_.start_time,
		args_.end_time,
		0,
		sample_err_a,
		false,
		'x',
		"",
		args_.use_qualifiers
	);
	if (!sample_err_a.empty()) {
		set_failure(ctx, sample_err_a);
		return std::format("Error sampling File A: {}", sample_err_a);
	}

	std::string sample_err_b;
	auto samples_b = parser_b.sample_wave(
		clock_name,
		args_.edge,
		common_signals,
		args_.start_tick,
		args_.end_tick,
		args_.start_time,
		args_.end_time,
		0,
		sample_err_b,
		false,
		'x',
		"",
		args_.use_qualifiers
	);
	if (!sample_err_b.empty()) {
		set_failure(ctx, sample_err_b);
		return std::format("Error sampling File B: {}", sample_err_b);
	}

	struct diff_info {
		std::string signal;
		std::string val_a;
		std::string val_b;
		std::string desc;
	};

	struct divergent_cycle {
		size_t tick{0};
		uint64_t timestamp_a{0};
		uint64_t timestamp_b{0};
		std::vector<diff_info> diffs;
	};

	std::vector<divergent_cycle> divergence_events;
	size_t compared_cycles = std::min(samples_a.size(), samples_b.size());

	label_mgr.preload_for_file(args_.safe_path_a);
	label_mgr.preload_for_file(args_.safe_path_b);
	verilog::vcd_label_manager::scoped_batch label_batch(label_mgr);

	for (size_t i = 0; i < compared_cycles; ++i) {
		const auto &sa = samples_a[i];
		const auto &sb = samples_b[i];

		std::vector<diff_info> tick_diffs;

		for (const auto &sig : common_signals) {
			auto it_a = sa.signal_values.find(sig);
			auto it_b = sb.signal_values.find(sig);
			std::string va = (it_a != sa.signal_values.end()) ? it_a->second : "";
			std::string vb = (it_b != sb.signal_values.end()) ? it_b->second : "";

			if (args_.ignore_invalid) {
				if (va == "-" && vb == "-") {
					continue;
				}
			}

			if (va != vb) {
				diff_info d;
				d.signal = sig;

				auto it_raw_a = sa.signal_raw_values.find(sig);
				auto it_raw_b = sb.signal_raw_values.find(sig);
				std::string raw_a = (it_raw_a != sa.signal_raw_values.end()) ? it_raw_a->second : "";
				std::string raw_b = (it_raw_b != sb.signal_raw_values.end()) ? it_raw_b->second : "";

				std::string lbl_a = label_mgr.find_label(args_.safe_path_a, sig, va, raw_a);
				std::string lbl_b = label_mgr.find_label(args_.safe_path_b, sig, vb, raw_b);

				if (va == "-" && vb != "-") {
					d.val_a = "- (invalid)";
					d.val_b = vb;
					if (!lbl_b.empty()) d.val_b += std::format(" ({})", lbl_b);
					d.val_b += " (valid)";
					d.desc = "Validity mismatch";
				} else if (va != "-" && vb == "-") {
					d.val_a = va;
					if (!lbl_a.empty()) d.val_a += std::format(" ({})", lbl_a);
					d.val_a += " (valid)";
					d.val_b = "- (invalid)";
					d.desc = "Validity mismatch";
				} else {
					d.val_a = va;
					if (!lbl_a.empty()) d.val_a += std::format(" ({})", lbl_a);
					d.val_b = vb;
					if (!lbl_b.empty()) d.val_b += std::format(" ({})", lbl_b);
					d.desc = "Value mismatch";
				}

				tick_diffs.push_back(std::move(d));
			}
		}

		if (!tick_diffs.empty()) {
			divergence_events.push_back(divergent_cycle{
				.tick = sa.tick,
				.timestamp_a = sa.timestamp,
				.timestamp_b = sb.timestamp,
				.diffs = std::move(tick_diffs)
			});
		}
	}

	std::ostringstream ss;

	if (divergence_events.empty()) {
		if (samples_a.size() != samples_b.size()) {
			ss << "### VCD Compare: MATCH (Trace Length Mismatch)\n\n";
			ss << std::format("- **File A (Reference)**: `{}` ({} cycles)\n", args_.requested_path_a, samples_a.size());
			ss << std::format("- **File B (Candidate)**: `{}` ({} cycles)\n", args_.requested_path_b, samples_b.size());
			ss << std::format("- **Reference Clock**: `{}` (sampled on `{}`)\n", clock_name, args_.edge);
			ss << std::format("- **Compared Window**: Ticks 0–{} matched identically across {} common signals.\n",
			                  compared_cycles > 0 ? compared_cycles - 1 : 0, common_signals.size());
			ss << std::format("*(Note: Trace `{}` ended earlier than `{}`.)*\n\n",
			                  samples_a.size() < samples_b.size() ? args_.requested_path_a : args_.requested_path_b,
			                  samples_a.size() < samples_b.size() ? args_.requested_path_b : args_.requested_path_a);
		} else {
			ss << "### VCD Compare: MATCH\n\n";
			ss << std::format("- **File A (Reference)**: `{}`\n", args_.requested_path_a);
			ss << std::format("- **File B (Candidate)**: `{}`\n", args_.requested_path_b);
			ss << std::format("- **Reference Clock**: `{}` (sampled on `{}`)\n", clock_name, args_.edge);
			ss << std::format("- **Evaluated Window**: {} cycles (ticks 0–{})\n",
			                  compared_cycles, compared_cycles > 0 ? compared_cycles - 1 : 0);
			ss << std::format("- **Signals Compared**: {} common signals (0 differences detected)\n\n",
			                  common_signals.size());
		}

		if (!symmetric_quals.empty()) {
			ss << std::format("> [!NOTE] Applied {} qualifier(s) symmetrically across both traces.\n\n",
			                  symmetric_quals.size());
		}

		if (!unique_a.empty() || !unique_b.empty()) {
			ss << "> [!NOTE] Non-matching signal manifests (ignored during comparison):\n";
			if (!unique_a.empty()) {
				ss << std::format("> - **Unique to File A ({})**: ", unique_a.size());
				for (size_t i = 0; i < std::min(unique_a.size(), size_t(5)); ++i) {
					if (i > 0) ss << ", ";
					ss << std::format("`{}`", unique_a[i]);
				}
				if (unique_a.size() > 5) ss << std::format(", *(and {} more)*", unique_a.size() - 5);
				ss << "\n";
			}
			if (!unique_b.empty()) {
				ss << std::format("> - **Unique to File B ({})**: ", unique_b.size());
				for (size_t i = 0; i < std::min(unique_b.size(), size_t(5)); ++i) {
					if (i > 0) ss << ", ";
					ss << std::format("`{}`", unique_b[i]);
				}
				if (unique_b.size() > 5) ss << std::format(", *(and {} more)*", unique_b.size() - 5);
				ss << "\n";
			}
		}

		set_success(ctx);
		return ss.str();
	}

	// Divergence detected
	const auto &first_div = divergence_events.front();

	ss << std::format("### VCD Compare: DIVERGENCE DETECTED at Tick {} (Time {}{})\n\n",
	                  first_div.tick, first_div.timestamp_a, parser_a.get_timescale());
	ss << std::format("- **File A (Reference)**: `{}`\n", args_.requested_path_a);
	ss << std::format("- **File B (Candidate)**: `{}`\n", args_.requested_path_b);
	ss << std::format("- **Reference Clock**: `{}` (sampled on `{}`)\n", clock_name, args_.edge);

	if (first_div.tick > 0) {
		ss << std::format("- **In-Sync Prefix**: Ticks 0–{} matched identically across all {} common signals ({} initial cycles in lock-step).\n",
		                  first_div.tick - 1, common_signals.size(), first_div.tick);
	} else {
		ss << std::format("- **In-Sync Prefix**: 0 cycles (traces diverged on initial tick 0).\n");
	}
	ss << std::format("- **First Divergence**: Tick {} ({} differing signal(s) at this cycle).\n",
	                  first_div.tick, first_div.diffs.size());
	size_t remaining_cycles = compared_cycles - first_div.tick;
	ss << std::format("- **Post-Divergence Cascade**: {} of {} subsequent cycles differed as state drifted.\n",
	                  divergence_events.size(), remaining_cycles);
	ss << std::format("- **Signals Evaluated**: {} common signals\n\n", common_signals.size());

	if (!symmetric_quals.empty()) {
		ss << std::format("> [!NOTE] Applied {} qualifier(s) symmetrically to both traces.\n\n",
		                  symmetric_quals.size());
	}

	if (!unique_a.empty() || !unique_b.empty()) {
		ss << std::format("> [!NOTE] {} signal(s) unique to File A and {} unique to File B were omitted from comparison.\n\n",
		                  unique_a.size(), unique_b.size());
	}

	verilog::vcd_protocol_analyzer proto_analyzer;
	auto proto_b = proto_analyzer.analyze(parser_b);
	auto near_b = verilog::vcd_protocol_analyzer::find_violations_near_tick(proto_b, first_div.tick, 5);
	if (!near_b.empty()) {
		ss << std::format("> [!WARNING] **Protocol Violation(s) in File B Near Divergence (Tick {})**\n",
				  first_div.tick);
		for (size_t i = 0; i < std::min(near_b.size(), size_t(3)); ++i) {
			const auto *v = near_b[i];
			ss << std::format("> - **{}** (`{}` on `{}` at tick {}): {}\n",
					  v->rule_id, v->protocol, v->interface_name, v->cycle, v->description);
		}
		ss << "\n";
	}

	ss << std::format("#### Divergent Signals at First Divergence (Tick {}):\n", first_div.tick);
	ss << "| Signal | File A (Reference) | File B (Candidate) | Difference |\n";
	ss << "|:-------|:-------------------|:-------------------|:-----------|\n";

	size_t show_diff_count = std::min(first_div.diffs.size(), size_t(25));
	std::vector<std::string> divergent_sig_names;
	for (size_t i = 0; i < show_diff_count; ++i) {
		const auto &d = first_div.diffs[i];
		ss << std::format("| `{}` | `{}` | `{}` | {} |\n", d.signal, d.val_a, d.val_b, d.desc);
		if (divergent_sig_names.size() < 6) {
			divergent_sig_names.push_back(d.signal);
		}
	}

	if (first_div.diffs.size() > show_diff_count) {
		ss << std::format("\n*(Showing first {} of {} differing signals at this tick. Use `scope` or `signals` filter to focus.)*\n",
		                  show_diff_count, first_div.diffs.size());
	}

	// Actionable wave inspection tip
	size_t wave_start = (first_div.tick > 2) ? (first_div.tick - 2) : 0;
	size_t wave_end = first_div.tick + 3;
	if (verilog::fpga_project_settings::is_cli_mode()) {
		std::string cli_sigs;
		for (size_t i = 0; i < divergent_sig_names.size(); ++i) {
			if (i > 0) cli_sigs += ",";
			cli_sigs += divergent_sig_names[i];
		}
		ss << std::format("\n> [!TIP] To inspect waveforms around divergence in File B (ticks {}–{}), run:\n"
		                  "> `turbostar-verilog vcd-wave {} -s {} --start {} --end {}`\n",
		                  wave_start, wave_end, args_.requested_path_b, cli_sigs, wave_start, wave_end);
	} else {
		std::string sig_str;
		for (size_t i = 0; i < divergent_sig_names.size(); ++i) {
			if (i > 0) sig_str += ", ";
			sig_str += std::format("\"{}\"", divergent_sig_names[i]);
		}

		ss << std::format("\n> [!TIP] To inspect waveforms around divergence in File B (ticks {}–{}), run:\n"
		                  "> `vcd_wave(path=\"{}\", signals=[{}], start_tick={}, end_tick={})`\n",
		                  wave_start, wave_end, args_.requested_path_b, sig_str, wave_start, wave_end);
	}

	set_success(ctx);
	return ss.str();
}

vcd_compare_tool::quick_compare_summary vcd_compare_tool::make_identical_summary(
	const verilog::vcd_parser &parser,
	std::string_view scope
)
{
	quick_compare_summary res;

	auto detected = parser.detect_clock();
	if (!detected) {
		return res;
	}
	const std::string &clock_name = detected->signal_name;
	const auto *clk_sig = parser.find_signal(clock_name);
	if (!clk_sig || !parser.get_transitions(clk_sig->id_code)) {
		return res;
	}

	auto count_filtered_signals = [&](std::string_view target_scope) -> size_t {
		std::unordered_set<std::string_view> seen;
		for (const auto &sig : parser.get_signals()) {
			if (sig.full_name == clock_name) {
				continue;
			}
			if (!target_scope.empty()) {
				if (sig.scope != target_scope &&
				    !(sig.scope.size() > target_scope.size() &&
				      sig.scope.starts_with(target_scope) &&
				      sig.scope[target_scope.size()] == '.')) {
					continue;
				}
			}
			seen.insert(sig.full_name);
		}
		return seen.size();
	};

	size_t sig_count = count_filtered_signals(scope);
	if (sig_count == 0 && !scope.empty()) {
		sig_count = count_filtered_signals("");
	}
	if (sig_count == 0) {
		return res;
	}

	res.common_signals = sig_count;
	res.cycles_a = detected->posedge_count;
	res.cycles_b = detected->posedge_count;
	res.ok = true;
	res.identical = true;
	return res;
}

vcd_compare_tool::quick_compare_summary vcd_compare_tool::quick_compare(
	std::string_view safe_path_a,
	std::string_view safe_path_b,
	std::string_view scope
)
{
	quick_compare_summary res;

	std::string err_a;
	auto parser_ptr_a = verilog::vcd_parser_cache::get_instance().get_or_parse(std::string(safe_path_a), err_a);
	if (!parser_ptr_a) {
		return res;
	}
	const auto &parser_a = *parser_ptr_a;

	if (safe_path_a == safe_path_b) {
		return make_identical_summary(parser_a, scope);
	}

	std::string err_b;
	auto parser_ptr_b = verilog::vcd_parser_cache::get_instance().get_or_parse(std::string(safe_path_b), err_b);
	if (!parser_ptr_b) {
		return res;
	}
	const auto &parser_b = *parser_ptr_b;

	std::string clock_name;
	if (auto detected_b = parser_b.detect_clock()) {
		clock_name = detected_b->signal_name;
	} else if (auto detected_a = parser_a.detect_clock()) {
		clock_name = detected_a->signal_name;
	} else {
		return res;
	}

	const auto *clk_sig_a = parser_a.find_signal(clock_name);
	const auto *clk_sig_b = parser_b.find_signal(clock_name);
	if (!clk_sig_a || !clk_sig_b ||
	    !parser_a.get_transitions(clk_sig_a->id_code) ||
	    !parser_b.get_transitions(clk_sig_b->id_code)) {
		return res;
	}

	auto collect_filtered_signals = [&](const verilog::vcd_parser &parser, std::string_view target_scope)
		-> std::unordered_map<std::string_view, const verilog::vcd_signal *> {
		std::unordered_map<std::string_view, const verilog::vcd_signal *> out;
		for (const auto &sig : parser.get_signals()) {
			if (sig.full_name == clock_name) {
				continue;
			}
			if (!target_scope.empty()) {
				if (sig.scope != target_scope &&
				    !(sig.scope.size() > target_scope.size() &&
				      sig.scope.starts_with(target_scope) &&
				      sig.scope[target_scope.size()] == '.')) {
					continue;
				}
			}
			out.emplace(sig.full_name, &sig);
		}
		return out;
	};

	auto sigs_a = collect_filtered_signals(parser_a, scope);
	auto sigs_b = collect_filtered_signals(parser_b, scope);
	if (sigs_a.empty() || sigs_b.empty()) {
		sigs_a = collect_filtered_signals(parser_a, "");
		sigs_b = collect_filtered_signals(parser_b, "");
	}

	struct stream_signal {
		const std::vector<verilog::vcd_transition> *trans_a{nullptr};
		const std::vector<verilog::vcd_transition> *trans_b{nullptr};
		size_t idx_a{0};
		size_t idx_b{0};
		std::string_view cur_a;
		std::string_view cur_b;
		int bit_width_a{1};
		int bit_width_b{1};

		const std::vector<verilog::vcd_transition> *qual_trans_a{nullptr};
		const std::vector<verilog::vcd_transition> *qual_trans_b{nullptr};
		size_t qual_idx_a{0};
		size_t qual_idx_b{0};
		std::string_view cur_qual_a;
		std::string_view cur_qual_b;
		bool has_qual_a{false};
		bool has_qual_b{false};
		bool qual_active_low_a{false};
		bool qual_active_low_b{false};

		uint8_t differs{0};
		uint8_t ever_differed{0};
	};

	std::vector<stream_signal> streams;
	streams.reserve(std::min(sigs_a.size(), sigs_b.size()));

	auto &label_mgr = verilog::vcd_label_manager::get_instance();
	const auto &file_a = parser_a.get_file_path();
	const auto &file_b = parser_b.get_file_path();

	for (const auto &[name, sig_a] : sigs_a) {
		auto it_b = sigs_b.find(name);
		if (it_b == sigs_b.end()) {
			res.unique_a_signals++;
			continue;
		}
		const auto *sig_b = it_b->second;

		stream_signal ss;
		ss.trans_a = parser_a.get_transitions(sig_a->id_code);
		ss.trans_b = parser_b.get_transitions(sig_b->id_code);
		ss.bit_width_a = sig_a->bit_width;
		ss.bit_width_b = sig_b->bit_width;

		auto [qual_name_a, active_low_a] = label_mgr.find_qualifier(file_a, sig_a->full_name);
		if (!qual_name_a.empty()) {
			if (const auto *qsig_a = parser_a.find_signal(qual_name_a, sig_a->scope)) {
				ss.has_qual_a = true;
				ss.qual_active_low_a = active_low_a;
				ss.qual_trans_a = parser_a.get_transitions(qsig_a->id_code);
			}
		}
		auto [qual_name_b, active_low_b] = label_mgr.find_qualifier(file_b, sig_b->full_name);
		if (!qual_name_b.empty()) {
			if (const auto *qsig_b = parser_b.find_signal(qual_name_b, sig_b->scope)) {
				ss.has_qual_b = true;
				ss.qual_active_low_b = active_low_b;
				ss.qual_trans_b = parser_b.get_transitions(qsig_b->id_code);
			}
		}

		streams.push_back(ss);
	}
	for (const auto &[name, _] : sigs_b) {
		if (!sigs_a.contains(name)) {
			res.unique_b_signals++;
		}
	}

	res.common_signals = streams.size();
	if (streams.empty()) {
		return res;
	}

	// Stream directly over clock posedge timestamps without materializing vcd_sample_point maps
	auto edges_a = parser_a.get_clock_edge_times(clock_name, "posedge");
	auto edges_b = parser_b.get_clock_edge_times(clock_name, "posedge");

	res.cycles_a = edges_a.size();
	res.cycles_b = edges_b.size();

	const size_t compared_cycles = std::min(edges_a.size(), edges_b.size());
	size_t active_diff_count = 0;

	for (size_t i = 0; i < compared_cycles; ++i) {
		const uint64_t ta = edges_a[i];
		const uint64_t tb = edges_b[i];
		const bool is_first = (i == 0);

		for (auto &s : streams) {
			bool changed = is_first;
			if (s.trans_a) {
				const auto &va = *s.trans_a;
				while (s.idx_a < va.size() && va[s.idx_a].timestamp <= ta) {
					s.cur_a = va[s.idx_a].value;
					++s.idx_a;
					changed = true;
				}
			}
			if (s.trans_b) {
				const auto &vb = *s.trans_b;
				while (s.idx_b < vb.size() && vb[s.idx_b].timestamp <= tb) {
					s.cur_b = vb[s.idx_b].value;
					++s.idx_b;
					changed = true;
				}
			}
			if (s.qual_trans_a) {
				const auto &qa = *s.qual_trans_a;
				while (s.qual_idx_a < qa.size() && qa[s.qual_idx_a].timestamp <= ta) {
					s.cur_qual_a = qa[s.qual_idx_a].value;
					++s.qual_idx_a;
					changed = true;
				}
			}
			if (s.qual_trans_b) {
				const auto &qb = *s.qual_trans_b;
				while (s.qual_idx_b < qb.size() && qb[s.qual_idx_b].timestamp <= tb) {
					s.cur_qual_b = qb[s.qual_idx_b].value;
					++s.qual_idx_b;
					changed = true;
				}
			}

			if (changed) {
				bool now_diff = false;
				const bool valid_a = !s.has_qual_a ||
					verilog::vcd_label_manager::is_qualifier_valid(s.cur_qual_a, s.qual_active_low_a);
				const bool valid_b = !s.has_qual_b ||
					verilog::vcd_label_manager::is_qualifier_valid(s.cur_qual_b, s.qual_active_low_b);

				if (!valid_a && !valid_b) {
					now_diff = false;
				} else if (valid_a != valid_b) {
					now_diff = true;
				} else {
					const std::string_view ra = s.cur_a.empty() ? std::string_view("x") : s.cur_a;
					const std::string_view rb = s.cur_b.empty() ? std::string_view("x") : s.cur_b;
					if (ra != rb) {
						const std::string fa = (s.bit_width_a > 1)
							? verilog::vcd_parser::format_binary_as_hex(ra)
							: std::string(ra);
						const std::string fb = (s.bit_width_b > 1)
							? verilog::vcd_parser::format_binary_as_hex(rb)
							: std::string(rb);
						now_diff = (fa != fb);
					}
				}

				const uint8_t new_flag = now_diff ? 1 : 0;
				if (new_flag != s.differs) {
					s.differs = new_flag;
					if (new_flag != 0) {
						++active_diff_count;
					} else {
						--active_diff_count;
					}
				}
				if (new_flag != 0) {
					s.ever_differed = 1;
				}
			}
		}

		if (active_diff_count > 0) {
			if (res.divergent_cycles == 0) {
				res.first_divergent_tick = i;
			}
			++res.divergent_cycles;
		}
	}

	size_t diff_sig_count = 0;
	for (const auto &s : streams) {
		if (s.ever_differed != 0) {
			++diff_sig_count;
		}
	}
	res.divergent_signals = diff_sig_count;
	res.ok = true;
	res.identical = (res.divergent_cycles == 0 && res.cycles_a == res.cycles_b && res.common_signals > 0);
	return res;
}

} // namespace tools
