subdir('tools')

base_sources = files(
  'utf8.cpp',
  'mime.cpp',
  'fs_basics.cpp',
  'fs_utils.cpp',
  'ansi.cpp',
  'pcre2_regex.cpp',
  'mapped_file.cpp',
  'event_logger.cpp',
  'event_queue.cpp',
  'markdown_utils.cpp',
  'tools/troff2md.cpp'
)

highlighter_sources = files(
  'line.cpp',
  'syntax_color_manager.cpp',
  'rendering_thread_guard.cpp',
  'highlighter/highlighter_registry.cpp',
  'languages/cpp/highlighter.cpp',
  'highlighter/python_highlighter.cpp',
  'highlighter/markdown_highlighter.cpp',
  'highlighter/verilog_highlighter.cpp',
  'highlighter/html_highlighter.cpp',
  'highlighter/json_highlighter.cpp'
)

document_sources = files(
  'document.cpp',
  'binary_document.cpp',
  'document_nav.cpp',
  'document_undo.cpp',
  'document_selection.cpp',
  'document_edit.cpp',
  'document_search.cpp',
  'document_format.cpp',
  'document_highlight.cpp',
  'document_multicursor.cpp'
)

hex_sources = files(
  'hex/elf.cpp',
  'hex/png.cpp',
  'hex/jpeg.cpp',
  'hex/zip.cpp',
  'hex/pdf.cpp',
  'hex/tar.cpp',
  'hex/hex_highlighter_registry.cpp'
)

codeintel_sources = files(
  'languages/balance_checker.cpp',
  'languages/verilog/balance_checker.cpp',
  'languages/cpp/language.cpp',
  'languages/cpp/keywords.cpp',
  'languages/cpp/type_token_extractor.cpp',
  'languages/cpp/call_token_extractor.cpp',
  'languages/cpp/symbol_extractor.cpp',
  'languages/cpp/include_extractor.cpp',
  'languages/cpp/builtin_signatures.cpp',
  'languages/cpp/lexer.cpp',
  'type_definition_cache.cpp',
  'type_token_extractor.cpp',
  'call_token_extractor.cpp'
)

inspector_sources = files(
  'inspector/inspector_coordinator.cpp',
  'inspector/inspector_helpers.cpp',
  'inspector/fallback_provider.cpp',
  'inspector/lsp_provider.cpp',
  'inspector/man_page_provider.cpp',
  'inspector/class_summary_provider.cpp',
  'inspector/enclosing_class_provider.cpp'
)

core_sources = files(
  'config_manager.cpp',
  'languages/language_settings.cpp',
  'session_manager.cpp',
  'statistics_manager.cpp',
  'codereview_manager.cpp',
  'git_manager.cpp',
  'lsp_backend.cpp',
  'standard_lsp_backend.cpp',
  'lsp_manager.cpp',
  'project_manager.cpp',
  'project_template_manager.cpp',
  'gcc_log_parser.cpp',
  'build_error_manager.cpp',
  'crashdump_manager.cpp',
  'codemap_utils.cpp',
  'codemap_fallbacks.cpp',
  'codemap_cache.cpp',
  'address_lookup.cpp',
  'perf_manager.cpp',
  'process_runner.cpp',
  'command_runner.cpp',
  'call_resolver.cpp',
  'history_manager.cpp',
  'input_history_manager.cpp',
  'pluginloader.cpp',
  'images/image_manager.cpp'
)



agentlib_sources = files(
  'call_synthesizer.cpp',
  'filter_registry.cpp',
  'agentlib/command_registry.cpp',
  'agentlib/ai_agent.cpp',
  'agentlib/agent_subsystems.cpp',
  'agentlib/agent_animation.cpp',
  'agentlib/agent_run_registry.cpp',
  'agentlib/background_task_manager.cpp',
  'agentlib/llm_client.cpp',
  'agentlib/llm_types.cpp',
  'agentlib/tool_registry.cpp',
  'agentlib/tool_tracer.cpp',
  'agentlib/tool_validator.cpp',
  'agentlib/json_utils.cpp',
  'agentlib/httplib_transport.cpp',
  'agentlib/recording_transport.cpp',
  'agentlib/replay_transport.cpp',
  'agentlib/file_security_manager.cpp',
  'agentlib/virtual_file_system.cpp',
  'vfs/system_vfs_provider.cpp',
  'vfs/system_vfs_agent_extensions.cpp',
  'vfs/github_vfs_provider.cpp',
  'vfs/images_vfs_provider.cpp',
  'agentlib/interactions/action.cpp',
  'agentlib/interactions/image_tool.cpp',
  'agentlib/interactions/base.cpp',
  'agentlib/interactions/user_message.cpp',
  'agentlib/interactions/llm_response.cpp',
  'agentlib/interactions/reasoning.cpp',
  'agentlib/interactions/terminal.cpp',
  'agentlib/interactions/tool_interaction.cpp',
  'agentlib/interactions/system_message.cpp',
  'agentlib/ai_model.cpp',
  'agentlib/model_server.cpp',
  'agentlib/protocols/connection_factory.cpp',
  'agentlib/protocols/openai_completion_connection.cpp',
  'agentlib/protocols/openai_response_connection.cpp',
  'agentlib/protocols/gemini_connection.cpp',
  'agentlib/protocols/claude_connection.cpp',
  'agentlib/skill_manager.cpp',
  'agentlib/subagent_manager.cpp',
  'agentlib/compaction_engine.cpp',
  'agentlib/context_dnn.cpp',
  'agentlib/copilot_manager.cpp',
  'agentlib/data/turn.cpp',
  'agentlib/data/system_turn.cpp',
  'agentlib/data/user_turn.cpp',
  'agentlib/data/model_response_turn.cpp',
  'agentlib/data/tool_execution_turn.cpp',
  'agentlib/data/error_turn.cpp',
  'agentlib/data/transaction.cpp',
  'agentlib/data/episode.cpp',
  'agentlib/data/conversation.cpp',
  'agentlib/data/turn_registry.cpp',
  'mcp/mcp_server.cpp',
  'mcp/mcp_manager.cpp',
  'mcp/mcp_client_setup.cpp',
  'mcp/mcp_stdio_server.cpp',
  'a2a/a2a_server.cpp',
  'a2a/a2a_server_manager.cpp',
  'a2a/a2a_client.cpp'
)

ui_sources = files(
  'mcp/turbomcp_server.cpp',
  'ui/menu_bar.cpp',
  'ui/status_bar.cpp',
  'editor.cpp',
  'editor_events.cpp',
  'editor_events_mouse.cpp',
  'editor_events_ui.cpp',
  'editor_events_file.cpp',
  'editor_events_window.cpp',
  'editor_events_search.cpp',
  'editor_events_git.cpp',
  'editor_events_build.cpp',
  'editor_events_lsp.cpp',
  'editor_events_key.cpp',
  'ui/window.cpp',
  'ui/hex_editor_window.cpp',
  'ui/agent_window.cpp',
  'ui/agent_center_window.cpp',
  'ui/diff_window.cpp',
  'ui/crashdump_window.cpp',
  'ui/code_review_window.cpp',
  'ui/inspector_window.cpp',
  'ui/ansi_terminal_emulator.cpp',
  'ui/terminal_window.cpp',
  'ui/ui_element.cpp',
  'ui/components/ui_textbox.cpp',
  'ui/components/ui_multiline_edit.cpp',
  'ui/components/ui_listbox.cpp',
  'ui/components/ui_button.cpp',
  'ui/components/ui_buttons_horizontal.cpp',
  'ui/components/ui_buttons_vertical.cpp',
  'ui/components/ui_horizontal_flow.cpp',
  'ui/components/ui_vertical_flow.cpp',
  'ui/components/ui_grid_flow.cpp',
  'ui/components/ui_durmovie.cpp',
  'ui/components/ui_agent_tile.cpp',
  'ui/components/ui_checkbox.cpp',
  'ui/components/ui_checkbox_group.cpp',
  'ui/components/ui_color_picker.cpp',
  'ui/components/ui_radio.cpp',
  'ui/components/ui_ask_user_group.cpp',
  'ui/components/ui_group_box.cpp',
  'ui/components/ui_fileselector.cpp',
  'ui/components/ui_text_label.cpp',
  'ui/components/ui_dropdown.cpp',
  'ui/dialog.cpp',
  'ui/dialog_factories.cpp',
  'ui/dialog_basic.cpp',
  'ui/dialog_settings.cpp',
  'ui/dialog_ai.cpp',
  'ui/dialog_a2a.cpp',
  'ui/dialog_project.cpp',
  'ui/popup_menu.cpp',
  'ui/components/ui_thumbnail.cpp',
  'ui/components/ui_paged_container.cpp',
  'ui/components/ui_tabbed_container.cpp',
  'ui/dynamic_colors.cpp'
)

# Helper for embedding help text
embed_prog = find_program('python3')
help_text_h = custom_target('help_text.h',
  input : '../docs/keybindings.md',
  output : 'help_text.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'help_text_md']
)

default_movie_h = custom_target('default_movie.h',
  input : '../artwork/default.json',
  output : 'default_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'default_movie_json']
)

fs_compile_project_movie_h = custom_target('fs_compile_project_movie.h',
  input : '../artwork/fs_compile_project.json',
  output : 'fs_compile_project_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'fs_compile_project_movie_json']
)

run_shell_command_movie_h = custom_target('run_shell_command_movie.h',
  input : '../artwork/run_shell_command.json',
  output : 'run_shell_command_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'run_shell_command_movie_json']
)

run_python_movie_h = custom_target('run_python_movie.h',
  input : '../artwork/run_python.json',
  output : 'run_python_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'run_python_movie_json']
)

turbostar_movie_h = custom_target('turbostar_movie.h',
  input : '../artwork/turbostar.json',
  output : 'turbostar_movie.h',
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_text.py'), '@INPUT@', '@OUTPUT@', 'turbostar_movie_json']
)

project_template_files = files(
  '../templates/cargo_rust/.gitignore',
  '../templates/cargo_rust/AGENTS.md',
  '../templates/cargo_rust/Cargo.toml',
  '../templates/cargo_rust/src/main.rs',
  '../templates/cmake_c/.gitignore',
  '../templates/cmake_c/AGENTS.md',
  '../templates/cmake_c/CMakeLists.txt',
  '../templates/cmake_c/src/main.c',
  '../templates/cmake_cpp/.gitignore',
  '../templates/cmake_cpp/AGENTS.md',
  '../templates/cmake_cpp/CMakeLists.txt',
  '../templates/cmake_cpp/src/main.cpp',
  '../templates/meson_c/.gitignore',
  '../templates/meson_c/AGENTS.md',
  '../templates/meson_c/meson.build',
  '../templates/meson_c/src/main.c',
  '../templates/meson_cpp/.gitignore',
  '../templates/meson_cpp/AGENTS.md',
  '../templates/meson_cpp/meson.build',
  '../templates/meson_cpp/src/main.cpp',
  '../templates/meson_cpp/src/main.cpp.C++17',
  '../templates/python_basic/.gitignore',
  '../templates/python_basic/AGENTS.md',
  '../templates/python_basic/pyproject.toml',
  '../templates/python_basic/src/__main__.py',
  '../templates/systemverilog/.gitignore',
  '../templates/systemverilog/8segbits.txt',
  '../templates/systemverilog/AGENTS.md',
  '../templates/systemverilog/pins.pcf',
  '../templates/systemverilog/src/top.sv',
  '../templates/systemverilog/tb/top_tb.sv',
  '../templates/systemverilog/turbostar.json',
)
project_templates_embedded_h = custom_target('project_templates_embedded.h',
  output : 'project_templates_embedded.h',
  depend_files : project_template_files,
  command : [embed_prog, join_paths(meson.project_source_root(), 'scripts/embed_templates.py'), join_paths(meson.project_source_root(), 'templates'), '@OUTPUT@']
)

# Define static libraries
libturbostar_base = static_library('turbostar_base',
  base_sources,
  include_directories : inc,
  dependencies : [nlohmann_json_dep, thread_dep, pcre2_dep, magic_dep, lsp_dep]
)

base_dep = declare_dependency(
  link_with : libturbostar_base,
  dependencies : [thread_dep, pcre2_dep, magic_dep, nlohmann_json_dep]
)

libturbostar_codeintel = static_library('turbostar_codeintel',
  codeintel_sources,
  include_directories : inc,
  dependencies : [base_dep, ctre_dep]
)

codeintel_dep = declare_dependency(
  link_with : [libturbostar_codeintel, libturbostar_base],
  dependencies : [base_dep, ctre_dep]
)

libturbostar_highlighter = static_library('turbostar_highlighter',
  highlighter_sources,
  include_directories : inc,
  dependencies : [codeintel_dep, base_dep, thread_dep, pcre2_dep, ctre_dep, ncurses]
)

highlighter_dep = declare_dependency(
  link_with : [libturbostar_highlighter, libturbostar_codeintel, libturbostar_base],
  dependencies : [codeintel_dep, base_dep, ctre_dep, pcre2_dep, ncurses]
)

libturbostar_hex = static_library('turbostar_hex',
  hex_sources,
  include_directories : inc,
  dependencies : [highlighter_dep, base_dep, zydis_dep]
)

hex_dep = declare_dependency(
  link_with : [libturbostar_hex, libturbostar_highlighter, libturbostar_codeintel, libturbostar_base],
  dependencies : [highlighter_dep, base_dep, zydis_dep]
)

libturbostar_document = static_library('turbostar_document',
  document_sources,
  include_directories : inc,
  dependencies : [highlighter_dep, base_dep, thread_dep, pcre2_dep, ctre_dep]
)

document_dep = declare_dependency(
  link_with : [libturbostar_document, libturbostar_highlighter, libturbostar_codeintel, libturbostar_base],
  dependencies : [highlighter_dep, codeintel_dep, base_dep, ctre_dep]
)

libturbostar_inspector = static_library('turbostar_inspector',
  inspector_sources,
  include_directories : inc,
  dependencies : [codeintel_dep, highlighter_dep, base_dep, lsp_dep]
)

inspector_dep = declare_dependency(
  link_with : [libturbostar_inspector, libturbostar_codeintel, libturbostar_highlighter, libturbostar_base],
  dependencies : [codeintel_dep, highlighter_dep, base_dep, lsp_dep]
)

libturbostar_core = static_library('turbostar_core',
  core_sources + [project_templates_embedded_h],
  include_directories : inc,
  cpp_args : ['-DPLUGIN_DIR="@0@"'.format(plugin_dir), '-DTURBOCATCH_DIR="@0@"'.format(turbocatch_dir)],
  dependencies : [inspector_dep, document_dep, hex_dep, highlighter_dep, codeintel_dep, base_dep, nlohmann_json_dep, thread_dep, ctre_dep, pcre2_dep, lsp_dep, libunwind_dep, zydis_dep, magic_dep, zlib_dep]
)

core_dep = declare_dependency(
  link_with : [libturbostar_core, libturbostar_inspector, libturbostar_document, libturbostar_hex, libturbostar_highlighter, libturbostar_codeintel, libturbostar_base],
  dependencies : [inspector_dep, document_dep, hex_dep, highlighter_dep, codeintel_dep, base_dep, libunwind_dep, zydis_dep, ncurses, zlib_dep, pcre2_dep]
)

# Optional Semcode SQLite C/kernel code-intelligence backend. Kept separate from core_dep so
# standalone tools like turbostar-verilog do not link libsqlite3.
libturbostar_semcode = static_library('turbostar_semcode',
  ['semcode_backend.cpp', 'semcode_indexer.cpp'],
  include_directories : inc,
  dependencies : [core_dep, sqlite3_dep, lsp_dep, nlohmann_json_dep, thread_dep]
)

semcode_dep = declare_dependency(
  link_whole : libturbostar_semcode,
  dependencies : [core_dep, sqlite3_dep]
)

libagentlib = static_library('agentlib',
  agentlib_sources + [research_agent_h, self_agent_h],
  include_directories : inc,
  dependencies : [core_dep, httplib_dep, nlohmann_json_dep, thread_dep, ctre_dep, pcre2_dep, lsp_dep, curl_dep, openssl_dep, yaml_cpp_dep]
)
agent_dep = declare_dependency(link_whole : libagentlib, dependencies : [core_dep, semcode_dep, curl_dep, openssl_dep, yaml_cpp_dep])
# Non-link_whole variant for standalone static binaries (e.g. turbostar-verilog) that do not dlopen plugins,
# allowing the linker to discard unused LLM/A2A/Copilot/HTTP translation units from libagentlib.
agent_static_dep = declare_dependency(link_with : libagentlib, dependencies : [core_dep])

tools_deps = [nlohmann_json_dep, ctre_dep, pcre2_dep, lsp_dep, zydis_dep, zlib_dep, magic_dep]
if graphicsmagick_dep.found()
  tools_deps += [graphicsmagick_dep]
endif

libtools_minimal = static_library('tools_minimal',
  tools_minimal_sources,
  include_directories : inc,
  dependencies : [nlohmann_json_dep, ctre_dep, pcre2_dep, lsp_dep, magic_dep])
tools_minimal_dep = declare_dependency(link_whole : libtools_minimal, dependencies : [nlohmann_json_dep, ctre_dep, pcre2_dep, lsp_dep, magic_dep])

libtools = static_library('tools',
  tools_sources,
  include_directories : inc,
  dependencies : tools_deps)
tools_dep = declare_dependency(link_whole : [libtools, libtools_minimal], dependencies : tools_deps)

libturbostar_ui = static_library('turbostar_ui',
  ui_sources + [help_text_h, default_movie_h, fs_compile_project_movie_h, run_shell_command_movie_h, run_python_movie_h, turbostar_movie_h],
  include_directories : inc,
  dependencies : [agent_dep, core_dep, ncurses, thread_dep, nlohmann_json_dep, lsp_dep, magic_dep]
)

ui_dep = declare_dependency(link_with : libturbostar_ui, dependencies : [agent_dep, core_dep, magic_dep])

subdir('plugins')
