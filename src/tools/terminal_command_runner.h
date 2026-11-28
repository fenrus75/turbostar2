#pragma once

#include "../agentlib/interactions/terminal.h"
#include "../command_runner.h"
#include "../utf8.h"
#include <cctype>
#include <charconv>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace tools {

// Parses Ninja progress lines of the form "[123/456] Compiling ..." into (current, total, stage).
inline bool parse_ninja_progress_line(std::string_view line, int &out_current, int &out_total, std::string &out_stage)
{
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
    if (line.size() < 5 || line.front() != '[') {
        return false;
    }
    size_t slash = line.find('/', 1);
    size_t close = (slash != std::string_view::npos) ? line.find(']', slash + 1) : std::string_view::npos;
    if (slash == std::string_view::npos || close == std::string_view::npos) {
        return false;
    }
    int cur = 0;
    int tot = 0;
    auto r1 = std::from_chars(line.data() + 1, line.data() + slash, cur);
    auto r2 = std::from_chars(line.data() + slash + 1, line.data() + close, tot);
    if (r1.ec != std::errc{} || r1.ptr != line.data() + slash ||
        r2.ec != std::errc{} || r2.ptr != line.data() + close || tot <= 0 || cur < 0) {
        return false;
    }
    out_current = cur;
    out_total = tot;
    std::string_view rest = line.substr(close + 1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1);
    }
    if (rest.size() > 64) {
        rest = rest.substr(0, 64);
    }
    out_stage = std::string(rest);
    return true;
}

// Parses Meson/CTest progress lines of the form " 1/12 unit_foo OK 0.12s" into (current, total, stage).
inline bool parse_test_progress_line(std::string_view line, int &out_current, int &out_total, std::string &out_stage)
{
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
    if (line.empty() || !std::isdigit(static_cast<unsigned char>(line.front()))) {
        return false;
    }
    size_t slash = line.find('/');
    if (slash == std::string_view::npos || slash == 0) {
        return false;
    }
    size_t space = line.find(' ', slash + 1);
    if (space == std::string_view::npos) {
        return false;
    }
    int cur = 0;
    int tot = 0;
    auto r1 = std::from_chars(line.data(), line.data() + slash, cur);
    auto r2 = std::from_chars(line.data() + slash + 1, line.data() + space, tot);
    if (r1.ec != std::errc{} || r1.ptr != line.data() + slash ||
        r2.ec != std::errc{} || r2.ptr != line.data() + space || tot <= 0 || cur < 0 || cur > tot) {
        return false;
    }
    out_current = cur;
    out_total = tot;
    std::string_view rest = line.substr(space + 1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1);
    }
    if (rest.size() > 64) {
        rest = rest.substr(0, 64);
    }
    out_stage = std::string(rest);
    return true;
}

class terminal_parser {
public:
    void process_chunk(const std::string& chunk) {
        full_output_ += chunk;
        
        // Handle ANSI Clear Screen: \033[2J (Clear entire screen) or \033c (Reset device)
        size_t clear_pos = full_output_.rfind("\033[2J");
        size_t reset_pos = full_output_.rfind("\033c");
        size_t wipe_pos = std::string::npos;
        
        if (clear_pos != std::string::npos) wipe_pos = clear_pos + 4;
        if (reset_pos != std::string::npos && (wipe_pos == std::string::npos || reset_pos + 2 > wipe_pos)) {
            wipe_pos = reset_pos + 2;
        }

        if (wipe_pos != std::string::npos) {
            // A clear screen signal was detected. Wipe everything before it.
            full_output_ = full_output_.substr(wipe_pos);
            display_lines_.clear();
            current_line_.clear();
            
            // Re-process the remaining output to rebuild the UI display lines
            for (char c : full_output_) {
                if (c == '\n') {
                    display_lines_.push_back(current_line_);
                    if (display_lines_.size() > 15) display_lines_.pop_front();
                    current_line_.clear();
                } else if (c == '\r') {
                    current_line_.clear();
                } else {
                    current_line_ += c;
                }
            }
            return;
        }

        // If no clear screen was found, just process the new chunk normally
        for (char c : chunk) {
            if (c == '\n') {
                display_lines_.push_back(current_line_);
                if (display_lines_.size() > 15) {
                    display_lines_.pop_front();
                }
                current_line_.clear();
            } else if (c == '\r') {
                current_line_.clear(); // Overwrite current line (handle progress bars)
            } else {
                current_line_ += c;
            }
        }
    }

    std::string get_display_text() const {
        std::string res;
        for (const auto& line : display_lines_) {
            res += line + "\n";
        }
        res += current_line_;
        return res;
    }

    std::string get_full_output() const {
        return full_output_;
    }

private:
    std::deque<std::string> display_lines_;
    std::string current_line_;
    std::string full_output_;
};

class terminal_command_runner : public command_runner {
public:
    terminal_command_runner(std::shared_ptr<agentlib::interaction_terminal> interaction, 
                            std::function<void()> trigger_update)
        : interaction_(interaction), trigger_update_(std::move(trigger_update)) {
        last_ui_update_time_ = std::chrono::steady_clock::now();
    }

    std::string get_final_output() const { return utf8::sanitize(parser_.get_full_output()); }

    void set_line_callback(std::function<void(std::string_view)> cb) { line_callback_ = std::move(cb); }
    void set_cancel_check(std::function<bool()> is_cancelled) { cancel_check_ = std::move(is_cancelled); }

protected:
    bool should_continue() const override {
        if (cancel_check_ && cancel_check_()) {
            return false;
        }
        // Periodically trigger UI updates to keep animations active during execution
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ui_update_time_).count() > 250) {
            last_ui_update_time_ = now;
            if (trigger_update_) {
                trigger_update_();
            }
        }
        return command_runner::should_continue();
    }

    void on_output_chunk(const std::string& chunk) override {
        parser_.process_chunk(chunk);
        if (line_callback_) {
            for (char c : chunk) {
                if (c == '\n' || c == '\r') {
                    if (!progress_line_buf_.empty()) {
                        line_callback_(progress_line_buf_);
                        progress_line_buf_.clear();
                    }
                } else {
                    if (progress_line_buf_.size() < 256) {
                        progress_line_buf_ += c;
                    }
                }
            }
        }
        if (interaction_) {
            interaction_->set_text(parser_.get_display_text());
            if (trigger_update_) trigger_update_();
        }
    }
    void on_output_line(const std::string& /*line*/) override {}

private:
    terminal_parser parser_;
    std::shared_ptr<agentlib::interaction_terminal> interaction_;
    std::function<void()> trigger_update_;
    std::function<void(std::string_view)> line_callback_;
    std::function<bool()> cancel_check_;
    std::string progress_line_buf_;
    mutable std::chrono::time_point<std::chrono::steady_clock> last_ui_update_time_;
};

} // namespace tools