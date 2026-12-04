#pragma once
#include "llm_tool.h"
#include "interactions/action.h"

namespace agentlib {

/*

# subclasses of llm_tool_action

| subclass     | filename                                             |
| ------------ | ---------------------------------------------------- | 
| fs_glob_tool | src/tools/fs_glob/fs_glob.h                          |
| git_blame_tool | src/tools/git_blame/git_blame.h                      |
| fs_man_tool   | src/tools/fs_man/fs_man.h                            |
| security_review_with_agent_tool | src/plugins/securityagent/security_review_with_agent/security_review_with_agent.h |
| security_verify_html_tool | src/plugins/securityagent/security_verify_html/security_verify_html.h |
| hexdump_tool | src/plugins/hexedit/hexdump_tool.h |
| hexwrite_tool | src/plugins/hexedit/hexwrite_tool.h |
| image_resize_tool | src/plugins/image_basic/image_resize_tool.h |
| image_crop_tool | src/plugins/image_basic/image_crop_tool.h |
| image_rotate_tool | src/plugins/image_basic/image_rotate_tool.h |
| image_mirror_tool | src/plugins/image_basic/image_mirror_tool.h |
| image_grayscale_tool | src/plugins/image_basic/image_grayscale_tool.h |
| image_threshold_tool | src/plugins/image_basic/image_threshold_tool.h |
| image_import_tool | src/tools/image_import/image_import.h |
| image_export_tool | src/tools/image_export/image_export.h |
| fs_purge_tmp_tool | src/tools/fs_purge_tmp/fs_purge_tmp.h |
| agent_wait_for_app_tool | src/tools/agent_wait_for_app/agent_wait_for_app.h |
| perform_code_review_tool | src/tools/perform_code_review/perform_code_review.h |
| create_code_review_item_tool | src/tools/create_code_review_item/create_code_review_item.h |
| update_code_review_item_tool | src/tools/update_code_review_item/update_code_review_item.h |
| confirm_code_review_item_tool | src/tools/confirm_code_review_item/confirm_code_review_item.h |
| resolve_code_review_item_tool | src/tools/resolve_code_review_item/resolve_code_review_item.h |
| get_code_review_item_tool | src/tools/get_code_review_item/get_code_review_item.h |
| list_code_review_items_tool | src/tools/list_code_review_items/list_code_review_items.h |
| git_log_tool                | src/tools/git_log/git_log.h                          |
| vcd_file_info_tool          | src/plugins/verilog/vcd_file_info_tool.h             |
| vcd_wave_tool               | src/plugins/verilog/vcd_wave_tool.h                  |
| vcd_signal_labels_tool      | src/plugins/verilog/vcd_signal_labels_tool.h          |
| vcd_search_tool             | src/plugins/verilog/vcd_search_tool.h                 |
| vcd_signal_qualifier_tool   | src/plugins/verilog/vcd_signal_qualifier_tool.h       |
| vcd_signal_to_code_tool      | src/plugins/verilog/vcd_signal_to_code_tool.h         |
| verilog_logic_depth_tool     | src/plugins/verilog/verilog_logic_depth_tool.h        |
| verilog_update_timing_tool   | src/plugins/verilog/verilog_update_timing_tool.h      |
| verilog_simulate_tool        | src/plugins/verilog/verilog_simulate_tool.h           |
| verilog_configure_testbench_tool | src/plugins/verilog/verilog_configure_testbench_tool.h |
| verilog_compile_tool         | src/plugins/verilog/verilog_compile_tool.h            |
| vcd_compare_tool             | src/plugins/verilog/vcd_compare_tool.h                |
| verilog_project_settings_tool | src/plugins/verilog/verilog_project_settings_tool.h  |
| verilog_project_map_tool     | src/plugins/verilog/verilog_project_map_tool.h        |
| verilog_pnr_timing_tool      | src/plugins/verilog/verilog_pnr_timing_tool.h         |
| verilog_formal_tool          | src/plugins/verilog/verilog_formal_tool.h             |
| manage_task_tool             | src/tools/manage_task/manage_task.h                   |
*/
class llm_tool_action : public llm_tool {
public:
    explicit llm_tool_action(std::string action_text) {
        interaction_ = std::make_shared<interaction_action>(std::move(action_text));
    }

    std::shared_ptr<agent_interaction> get_interaction() const override {
        return interaction_;
    }

protected:
    std::shared_ptr<interaction_action> interaction_;

    void set_success(tool_context& ctx, const std::string& summary = "") {
        if (interaction_) {
            interaction_->set_status(interaction_action::status::success, summary);
            if (ctx.trigger_ui_update) ctx.trigger_ui_update();
        }
    }

    void set_failure(tool_context& ctx, const std::string& error_msg = "") {
        if (interaction_) {
            interaction_->set_status(interaction_action::status::failure, error_msg);
            if (ctx.trigger_ui_update) ctx.trigger_ui_update();
        }
    }
};

} // namespace agentlib
