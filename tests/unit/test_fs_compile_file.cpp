// Tested source file: src/tools/fs_compile_file/fs_compile_file_entry.cpp
#include "test_watchdog.h"
#include <cassert>
#include <iostream>
#include <thread>
#include <chrono>
#include "agentlib/ai_agent.h"
#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "project_manager.h"

using namespace agentlib;

int main()
{
	test_watchdog::setup_watchdog(30);
	project_manager::get_instance().initialize();

	tool_registry &registry = tool_registry::get_instance();
	tool_context ctx;

	std::string project_root = project_manager::get_instance().get_project_root();
	ctx.fs_security.set_working_directory(project_root);
	ctx.fs_security.add_allowed_root(project_root, access_type::read);
	ctx.fs_security.add_allowed_root(project_root, access_type::write);

	auto model = std::make_shared<ai_model>("test-model", "Test Model", "http://localhost", "Test", 0.0, 0.0);
	auto agent = ai_agent::create(1, "TestAgent", model, nullptr, nullptr);
	ctx.active_agent = agent.get();

	std::cout << "Testing fs_compile_file..." << std::endl;
	{
		// 0. Verify -fsyntax-only is present when requested and cached lookups match
		{
			std::string syntax_cmd = fs_utils::get_compile_command_for_file("src/main.cpp", "build", true);
			std::cout << "Syntax-only compile command: " << syntax_cmd << std::endl;
			assert(syntax_cmd.find("-fsyntax-only") != std::string::npos);

			std::string syntax_cmd_cached = fs_utils::get_compile_command_for_file("src/main.cpp", "build", true);
			assert(syntax_cmd_cached == syntax_cmd);

			std::string raw_cmd = fs_utils::get_compile_command_for_file("src/main.cpp", "build", false);
			assert(!raw_cmd.empty());
			assert(raw_cmd.find("CCACHE_DISABLE=1") == std::string::npos);

			std::string non_cpp_cmd = fs_utils::get_compile_command_for_file("docs/design.md", "build", true);
			assert(non_cpp_cmd.empty());
		}

		// 1. Success case: compile src/main.cpp (sync)
		{
			std::string args = R"({"path": "src/main.cpp"})";
			std::string res = registry.execute_tool("fs_compile_file", args, ctx);
			std::cout << "Compile file sync result: " << res << std::endl;
			assert(!res.empty());
			assert(res.find("Single-file compilation only checks syntax") != std::string::npos);
		}

		// 2. Stage 1 validation failure: reject unexpected properties (based on review recommendations)
		{
			std::string args = R"({"path": "src/main.cpp", "unexpected_arg": 123})";
			auto prep = registry.prepare_tool("fs_compile_file", args, ctx);
			assert(prep.tool == nullptr);
			assert(!prep.error_message.empty());
		}

		// 3. Stage 2 validation failure: reject path outside workspace
		{
			auto prep = registry.prepare_tool("fs_compile_file", R"({"path": "/etc/passwd"})", ctx);
			assert(prep.tool == nullptr);
			assert(!prep.error_message.empty());
		}

		// 4. Success case: compile file (background via wait_sec=0)
		{
			std::string args = R"({"path": "src/main.cpp", "wait_sec": 0})";
			std::string res = registry.execute_tool("fs_compile_file", args, ctx);
			std::cout << "Compile file async result: " << res << std::endl;
			assert(res.find("background") != std::string::npos);
			assert(res.find("manage_task") != std::string::npos);
			assert(res.find("notified automatically") != std::string::npos);

			// Wait for the background worker to complete and notify the agent
			bool found_msg = false;
			for (int i = 0; i < 100; ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
				auto conv = agent->get_conversation();
				for (const auto &msg : conv) {
					if (msg.role == "system" &&
					    (msg.content.find("completed") != std::string::npos || msg.content.find("failed") != std::string::npos)) {
						found_msg = true;
						std::cout << "Found expected async message: " << msg.content << std::endl;
						break;
					}
				}
				if (found_msg) break;
			}
			assert(found_msg);
		}

		std::cout << "fs_compile_file tool verified successfully!" << std::endl;
	}

	return 0;
}
