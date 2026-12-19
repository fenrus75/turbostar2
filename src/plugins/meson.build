dummy_plugin = shared_module('dummy',
  'dummy/plugin.cpp',
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

asm86_plugin = shared_module('asm86',
  ['asm86/plugin.cpp',
   'asm86/x86_assemble/x86_assemble_entry.cpp',
   'asm86/x86_assemble/x86_assemble_security.cpp',
   'asm86/x86_disassemble/disasm_line.cpp',
   'asm86/x86_disassemble/x86_disassemble_entry.cpp',
   'asm86/x86_disassemble/x86_disassemble_security.cpp',
   'asm86/elf_list_sections/elf_list_sections_entry.cpp',
   'asm86/elf_list_sections/elf_list_sections_security.cpp',
   'asm86/elf_list_symbols/elf_list_symbols_entry.cpp',
   'asm86/elf_list_symbols/elf_list_symbols_security.cpp',
   '../pcre2_regex.cpp',
   '../hex/elf.cpp'],
  dependencies: [zydis_dep, nlohmann_json_dep, pcre2_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

security_movie_h = custom_target('security_movie.h',
  input : 'securityagent/security.json',
  output : 'security_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'security_movie_json']
)

securityagent_agent_h = custom_target('securityagent_agent.h',
  input : 'securityagent/securityagent.md',
  output : 'securityagent_agent.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'securityagent_agent_md']
)

securityagent_plugin = shared_module('securityagent',
  ['securityagent/plugin.cpp',
   'securityagent/security_scan_python/security_scan_python_entry.cpp',
   'securityagent/security_scan_python/security_scan_python_security.cpp',
   'securityagent/security_scan_c/security_scan_c_entry.cpp',
   'securityagent/security_scan_c/security_scan_c_security.cpp',
   'securityagent/security_scan_semgrep/security_scan_semgrep_entry.cpp',
   'securityagent/security_scan_semgrep/security_scan_semgrep_security.cpp',
   'securityagent/security_verify_html/security_verify_html_entry.cpp',
   'securityagent/security_verify_html/security_verify_html_security.cpp',
   'securityagent/security_review_with_agent/security_review_with_agent_entry.cpp',
   'securityagent/security_review_with_agent/security_review_with_agent_security.cpp',
   security_movie_h,
   securityagent_agent_h],
  dependencies: [nlohmann_json_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

hexedit_plugin = shared_module('hexedit',
  ['hexedit/plugin.cpp',
   'hexedit/hexdump_tool.cpp',
   'hexedit/hexdump_validator.cpp',
   'hexedit/hexwrite_tool.cpp',
   'hexedit/hexwrite_validator.cpp',
   'hexedit/hexinspect_tool.cpp',
   'hexedit/hexinspect_validator.cpp'],
  dependencies: [nlohmann_json_dep, magic_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

if lexbor_dep.found()
  html_plugin = shared_module('html',
    ['html/plugin.cpp',
     'html/html_extract_tables_tool.cpp',
     'html/html_extract_tables_validator.cpp',
     'html/html_list_links_tool.cpp',
     'html/html_list_links_validator.cpp',
     'html/html_list_images_tool.cpp',
     'html/html_list_images_validator.cpp',
     'html/html_extract_text_tool.cpp',
     'html/html_extract_text_validator.cpp'],
    dependencies: [nlohmann_json_dep, lexbor_dep],
    include_directories: inc,
    install: true,
    name_prefix: '',
    install_dir: plugin_dir
  )
endif

mattpocock_plugin = shared_module('mattpocock',
  'mattpocock/plugin.cpp',
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

if graphicsmagick_dep.found()
  image_basic_plugin = shared_module('image_basic',
    ['image_basic/plugin.cpp',
     'image_basic/image_resize_tool.cpp',
     'image_basic/image_resize_validator.cpp',
     'image_basic/image_crop_tool.cpp',
     'image_basic/image_crop_validator.cpp',
     'image_basic/image_rotate_tool.cpp',
     'image_basic/image_rotate_validator.cpp',
     'image_basic/image_mirror_tool.cpp',
     'image_basic/image_mirror_validator.cpp',
     'image_basic/image_grayscale_tool.cpp',
     'image_basic/image_grayscale_validator.cpp',
     'image_basic/image_threshold_tool.cpp',
     'image_basic/image_threshold_validator.cpp',
     'image_basic/image_import_entry.cpp',
     'image_basic/image_import_security.cpp',
     'image_basic/image_export_entry.cpp',
     'image_basic/image_export_security.cpp',
     'image_basic/image_compose_tool.cpp',
     'image_basic/image_compose_validator.cpp',
     'image_basic/image_getdata_tool.cpp',
     'image_basic/image_getdata_validator.cpp'],
    dependencies: [nlohmann_json_dep, graphicsmagick_dep, curl_dep],
    include_directories: inc,
    install: true,
    name_prefix: '',
    install_dir: plugin_dir
  )
endif

binary_plugin = shared_module('binary',
  ['binary/plugin.cpp',
   'binary/data_compress_tool.cpp',
   'binary/data_compress_validator.cpp',
   'binary/data_decompress_tool.cpp',
   'binary/data_decompress_validator.cpp',
   'binary/binary_utils.cpp'],
  dependencies: [nlohmann_json_dep, curl_dep, zlib_dep, liblzma_dep, libzstd_dep, bzip2_dep, liblz4_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

a2acardgenerator_agent_h = custom_target('a2acardgenerator_agent.h',
  input : 'a2a/a2acardgenerator.md',
  output : 'a2acardgenerator_agent.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'a2acardgenerator_agent_md']
)

a2a_plugin = shared_module('a2a',
  ['a2a/plugin.cpp',
   'a2a/a2a_validate_card/a2a_validate_card_entry.cpp',
   'a2a/a2a_validate_card/a2a_validate_card_security.cpp',
   'a2a/a2a_generate_card_with_agent/a2a_generate_card_with_agent_entry.cpp',
   'a2a/a2a_generate_card_with_agent/a2a_generate_card_with_agent_security.cpp',
   a2acardgenerator_agent_h],
  dependencies: [nlohmann_json_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

if sqlite3_dep.found()
  sqlite_plugin = shared_module('sqlite',
    ['sqlite/plugin.cpp',
     'sqlite/sqlite_create_db_entry.cpp',
     'sqlite/sqlite_create_db_security.cpp',
     'sqlite/sqlite_delete_db_entry.cpp',
     'sqlite/sqlite_delete_db_security.cpp',
     'sqlite/sqlite_list_db_entry.cpp',
     'sqlite/sqlite_list_db_security.cpp',
     'sqlite/sqlite_perform_entry.cpp',
     'sqlite/sqlite_perform_security.cpp'],
    dependencies: [nlohmann_json_dep, sqlite3_dep],
    include_directories: inc,
    install: true,
    name_prefix: '',
    install_dir: plugin_dir
  )
endif

markdown_extract_agent_h = custom_target('markdown_extract_agent.h',
  input : 'markdown_extract/markdown_extract_agent.md',
  output : 'markdown_extract_agent.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'markdown_extract_agent_md']
)

markdown_extract_plugin = shared_module('markdown_extract',
  ['markdown_extract/plugin.cpp',
   'markdown_extract/markdown_extract_tool.cpp',
   'markdown_extract/markdown_extract_validator.cpp',
   markdown_extract_agent_h],
  dependencies: [nlohmann_json_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

libverilog_core = static_library('verilog_core',
  ['verilog/vcd_parser.cpp',
   'verilog/vcd_parser_cache.cpp',
   'verilog/vcd_label_manager.cpp',
   'verilog/vcd_axi_protocol_checker.cpp',
   'verilog/vcd_protocol_analyzer.cpp',
   'verilog/vcd_file_info_tool.cpp',
   'verilog/vcd_file_info_validator.cpp',
   'verilog/vcd_wave_tool.cpp',
   'verilog/vcd_wave_validator.cpp',
   'verilog/vcd_signal_labels_tool.cpp',
   'verilog/vcd_signal_labels_validator.cpp',
   'verilog/vcd_search_tool.cpp',
   'verilog/vcd_search_validator.cpp',
   'verilog/vcd_signal_qualifier_tool.cpp',
   'verilog/vcd_signal_qualifier_validator.cpp',
   'verilog/vcd_compare_tool.cpp',
   'verilog/vcd_compare_validator.cpp',
   'verilog/yosys_netlist_reader.cpp',
   'verilog/netlist_graph_analyzer.cpp',
   'verilog/verilog_module_scanner.cpp',
   'verilog/vcd_signal_to_code_tool.cpp',
   'verilog/vcd_signal_to_code_validator.cpp',
   'verilog/verilog_logic_depth_tool.cpp',
   'verilog/verilog_logic_depth_validator.cpp',
   'verilog/verilog_update_timing_tool.cpp',
   'verilog/verilog_update_timing_validator.cpp',
   'verilog/fpga_project_settings.cpp',
   'verilog/yosys_ooc_synthesizer.cpp',
   'verilog/nextpnr_timing_analyzer.cpp',
   'verilog/verilog_project_settings_tool.cpp',
   'verilog/verilog_project_settings_validator.cpp',
   'verilog/verilog_project_map_tool.cpp',
   'verilog/verilog_project_map_validator.cpp',
   'verilog/gridcad_scene_exporter.cpp',
   'verilog/verilog_pnr_timing_tool.cpp',
   'verilog/verilog_pnr_timing_validator.cpp',
   'verilog/verilog_simulate_tool.cpp',
   'verilog/verilog_simulate_validator.cpp',
   'verilog/verilog_sim_build_cache.cpp',
   'verilog/verilog_formal_tool.cpp',
   'verilog/verilog_formal_validator.cpp',
   'verilog/verilog_formal_mutator.cpp',
   'verilog/verilog_design_vfs.cpp',
   'verilog/verilog_coverage_report.cpp',
   'verilog/verilog_configure_testbench_tool.cpp',
   'verilog/verilog_configure_testbench_validator.cpp',
   'verilog/verilog_compile_tool.cpp',
   'verilog/verilog_compile_validator.cpp',
   'verilog/verilog_area_analyzer.cpp',
   'verilog/opensta_timing_analyzer.cpp',
   'verilog/verilog_area_info_tool.cpp',
   'verilog/verilog_area_info_validator.cpp'],
  dependencies: [nlohmann_json_dep, ctre_dep],
  include_directories: inc
)

verilog_core_dep = declare_dependency(
  link_with: libverilog_core,
  dependencies: [agent_static_dep, core_dep, nlohmann_json_dep, ctre_dep, lsp_dep]
)

verilog_plugin = shared_module('verilog',
  'verilog/plugin.cpp',
  link_whole: libverilog_core,
  dependencies: [nlohmann_json_dep, ctre_dep],
  include_directories: inc,
  install: true,
  name_prefix: '',
  install_dir: plugin_dir
)

# Standalone zero-dependency shared library for external C/C++/Python VCD analysis tools.
# TurboStar binaries continue to link vcd_parser.cpp directly via libverilog_core.a.
libturbovcd = shared_library('turbovcd',
  ['verilog/vcd_parser.cpp',
   'verilog/turbovcd_c.cpp'],
  include_directories: inc,
  gnu_symbol_visibility: 'hidden',
  version: '0.1.0',
  soversion: '0',
  install: true
)

turbovcd_dep = declare_dependency(
  link_with: libturbovcd,
  include_directories: inc
)

install_headers('verilog/turbovcd.h')

install_data(['verilog/turbovcd.py', 'verilog/turbovcd.md'],
  install_dir: get_option('datadir') / 'turbostar' / 'python'
)

pkg = import('pkgconfig')
pkg.generate(libturbovcd,
  name: 'turbovcd',
  description: 'Fast mmap-backed VCD waveform parser and selective clock-edge streaming library',
  version: meson.project_version()
)
