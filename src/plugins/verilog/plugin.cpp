#include "agentlib/tool_registry.h"
#include "fs_utils.h"
#include "plugins/verilog/verilog_sim_build_cache.h"
#include "plugins/verilog/verilog_tool_registration.h"
#include "project_manager.h"

namespace
{
uint64_t g_verilog_file_listener_id = 0;
} // namespace

extern "C" {

const char *plugin_name(void)
{
	return "Verilog/SystemVerilog Tools";
}

const char *plugin_description(void)
{
	return "Provides tools for chip and FPGA design, including RTL lint/synthesis, simulation, SymbiYosys formal verification, timing closure, and waveform inspection (VCD).";
}

/*
 * Plugin dynamic entry point invoked when loaded by plugin_loader.
 */
void plugin_run(void)
{
	verilog::register_all_verilog_tools();

	g_verilog_file_listener_id = project_manager::get_instance().register_file_change_listener(
		[](const std::string &filepath) {
			verilog::verilog_sim_build_cache::get_instance().on_file_changed(filepath);
		}
	);
}

/*
 * Plugin dynamic unload callback invoked on shutdown or library unload.
 */
void plugin_unload(void)
{
	if (g_verilog_file_listener_id != 0) {
		project_manager::get_instance().unregister_file_change_listener(g_verilog_file_listener_id);
		g_verilog_file_listener_id = 0;
	}
	verilog::verilog_sim_build_cache::get_instance().shutdown();

	unregister_vcd_file_info();
	unregister_vcd_wave();
	unregister_vcd_signal_labels();
	unregister_vcd_search();
	unregister_vcd_signal_qualifier();
	unregister_vcd_signal_to_code();
	unregister_vcd_compare();
	unregister_verilog_logic_depth();
	unregister_verilog_update_timing();
	unregister_verilog_project_settings();
	unregister_verilog_project_map();
	unregister_verilog_pnr_timing();
	unregister_verilog_simulate();
	unregister_verilog_configure_testbench();
	unregister_verilog_compile();
	unregister_verilog_formal();
	unregister_verilog_area_info();

	agentlib::tool_registry::get_instance().unregister_tool_family("verilog");
}

}
