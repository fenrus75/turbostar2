#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include "editor.h"
#include "mcp/mcp_stdio_server.h"

namespace agentlib
{

class turbomcp_server : public mcp_stdio_server
{
      public:
	turbomcp_server();
	~turbomcp_server() override;

      private:
	void start_event_loop();
	void stop_event_loop();
	void event_loop_worker();

	std::shared_ptr<editor> editor_instance_;
	std::shared_ptr<ai_agent> mcp_root_agent_;
	std::atomic<bool> event_loop_running_{false};
	std::thread event_loop_thread_;
};

} // namespace agentlib
