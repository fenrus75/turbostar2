# Headless MCP Stdio Server (`mcp_stdio_server`)

## Goals & Constraints
- Implements the editor-independent Model Context Protocol (MCP) JSON-RPC 2.0 stdio transport (`initialize` with optional `instructions`, `ping`, `tools/list`, `tools/call`, `resources/list`, `resources/read`, `prompts/list`) and client-identity schema normalization (`turbostar` snake_case, `antigravity` PascalCase, `copilot` camelCase).
- Lives in `libagentlib.a` with **zero** dependency on `editor`, `ncursesw`, or `libturbostar_ui.a`, so both full `turbomcp_server` and standalone domain servers such as `turbostar-verilog mcp` share the exact same protocol engine.
- Never writes log messages to `stdout` (callers must disable stdout logging before entering `run_stdio_loop()`).

## Lessons Learned
- Delivering workflow guides via `InitializeResult.instructions` (and optional `resources/list` + `resources/read`) lets focused standalone MCP servers like `turbostar-verilog mcp` onboard host agents automatically without exposing a redundant `activate_tool_family` tool.
