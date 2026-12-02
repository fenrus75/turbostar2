# MCP Client Setup (`mcp_client_setup`)

## Goals & Constraints
- Provide a single shared implementation in `libagentlib.a` for registering or uninstalling Turbostar MCP servers (`turbostar-verilog mcp` and `turbomcp`) across common MCP host clients (Claude Code, Claude Desktop, Gemini CLI, Antigravity, Cursor, VS Code).
- Support both interactive TTY selection and scriptable non-interactive CLI flags (`--client`, `--scope`, `--dry-run`, `--uninstall`).
- Never clobber unrelated user settings or other MCP servers: parse existing JSON with `nlohmann::json`, refuse to overwrite malformed JSON, keep a one-time `.bak` backup, and write atomically via temp file + `rename` with `0600` permissions.

## Lessons Learned
- **Symlink preservation in `resolve_self_command()`**: `turbomcp` is installed as a symlink to `turbostar`. Dereferencing `/proc/self/exe` directly yields `turbostar`, which would launch the TUI editor unless `--mcp` is passed. Resolving `argv[0]` via `find_executable` / `fs::absolute` first preserves the `turbomcp` path, and callers also pass `--mcp` whenever the resolved basename is `turbostar`.
- **Portable Verilog registration**: `turbostar-verilog mcp` auto-detects the active RTL workspace reliably, so `turbostar-verilog setup` intentionally omits `--project-dir` from generated MCP entries.
