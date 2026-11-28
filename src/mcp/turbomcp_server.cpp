// Tested source file: src/mcp/turbomcp_server.cpp
#include "mcp/turbomcp_server.h"
#include <chrono>
#include "agentlib/ai_agent.h"
#include "agentlib/skill_manager.h"
#include "event_logger.h"
#include "fs_utils.h"

namespace agentlib
{

static editor_options make_headless_editor_options()
{
	editor_options opts;
	opts.no_welcome = true;
	opts.no_lsp = false;
	return opts;
}

turbomcp_server::turbomcp_server()
	: editor_instance_(std::make_shared<editor>(make_headless_editor_options()))
	, mcp_root_agent_(ai_agent::create(9999, "mcp_root", ai_model_registry::get_instance().get_default_model(),
					   &editor_instance_->get_global_queue(), editor_instance_.get()))
{
	mcp_context_.active_agent = mcp_root_agent_.get();
	mcp_context_.queue = &editor_instance_->get_global_queue();
	mcp_context_.doc_provider = editor_instance_.get();
	mcp_context_.fs_security.set_vfs(skill_manager::get_instance().get_vfs());
	refresh_workspace_context();
	start_event_loop();
}

turbomcp_server::~turbomcp_server()
{
	stop_event_loop();
}

void turbomcp_server::start_event_loop()
{
	if (event_loop_running_.exchange(true)) {
		return;
	}
	event_loop_thread_ = std::thread(&turbomcp_server::event_loop_worker, this);
}

void turbomcp_server::stop_event_loop()
{
	if (!event_loop_running_.exchange(false)) {
		return;
	}
	if (event_loop_thread_.joinable()) {
		event_loop_thread_.join();
	}
}

void turbomcp_server::event_loop_worker()
{
	fs_utils::set_current_thread_name("mcp_evloop");
	event_logger::get_instance().log("turbomcp_server: editor event loop thread started");

	while (event_loop_running_) {
		auto opt_ev = editor_instance_->get_global_queue().pop();
		if (opt_ev) {
			editor_instance_->dispatch(*opt_ev);
		} else {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		editor_instance_->update_terminal_windows();
	}

	event_logger::get_instance().log("turbomcp_server: editor event loop thread stopped");
}

} // namespace agentlib
