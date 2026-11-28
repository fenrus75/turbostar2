# Turbostar LLM Agent Tools

This document outlines all the built-in LLM tools currently registered in the Turbostar `tool_registry`. These tools are provided to the LLM backend via the standard OpenAI function-calling schema, allowing the agent to perform actions securely within the Turbostar workspace.

All tools are validated through a robust two-stage pipeline. Path resolution automatically prevents directory traversal (e.g., `../../`) and ensures operations respect the permissions enforced by the `file_security_manager`.

---

## Tool Parameter Naming & Description Guidelines

All tools in Turbostar follow a **"Standardized Unless..."** design policy for parameter names and parameter descriptions:

### Parameter Naming Rules
1. **Primary Input Target**: Always use **`path`** for single file or directory input targets. Do NOT use `filename`, `file_path`, or `filepath` for general filesystem paths.
2. **Input + Output Operations**: For format conversions or transformations taking an input target and producing an output file, use **`path`** (or `input_path`) for input, and **`output_path`** for destination output. Both support workspace relative paths and VFS URIs (`tmp://...`).
3. **Item & Result Count Caps**: Always use **`limit`** when capping the maximum number of items, search results, files, or entries returned by a list or query tool. Do NOT use `max_results` or `count`.
4. **Byte Range Slicing**: Always use **`offset`** for start byte position and **`size`** for number of bytes to read or process. Do NOT use `length` for byte range sizes.
5. **Domain-Specific Name Spaces**: Tools operating strictly in non-filesystem name spaces (such as `images://` asset names in image tools or database names in database tools) may use domain-appropriate parameter names like `filename` or `database`.

### Parameter Description Rules
1. **Standard Base Description**: Every `path` and `output_path` parameter description MUST start with the standard base phrase:
   - **For file paths:** `"Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt')."`
   - **For directory paths:** `"Relative directory path under the project workspace or VFS URI (e.g., 'tmp://dir')."`
2. **Tool-Specific Additions**: If a tool has specific requirements or rules for its path argument, append it as a **second sentence** directly following the standard base description.

### Tool Purity & Read-Only Execution
Tools in Turbostar implement `is_pure()` to enforce read-only agent security rules. A tool call is **PURE** (`is_pure() == true`) if it does not modify, delete, or overwrite persistent files in the Project Codebase or Workspace Source Tree. Read-only agents are permitted to execute pure tools, agent workflow tools (`activate_tool_family`, `invoke_subagent`, `report_final_result`), code review database tools (`create_code_review_item`), in-memory VFS memory (`images://`), and temporary scratchpads (`tmp://`). See [design-pure.md](file:///home/arjan/git/turbostar2/docs/design-pure.md) for full specification.

### Tool Execution Tracing (`--tooltrace`)
Turbostar supports tracing all LLM tool calls and outputs to sequential log files by specifying the `--tooltrace` CLI flag on startup. Each tool invocation creates a file named `toolcall.0`, `toolcall.1`, `toolcall.2`, etc., in the current working directory. Log files contain the tool call JSON object, followed by a `---` separator line, followed by the exact tool output payload returned to the LLM.

### Cross-Harness Parameter Aliasing & MCP Tool Identities (`--mcp-identity`)
All tools in `tool_validator` automatically normalize incoming `PascalCase` and `camelCase` parameter names to canonical `snake_case` via `utf8::to_snake_case`, and resolve cross-harness vocabulary aliases (e.g., `AbsolutePath`/`TargetFile`/`filePath` $\to$ `path`, `CommandLine` $\to$ `command`, `TargetContent`/`oldString` $\to$ `target_content`, `ReplacementContent`/`newString` $\to$ `replacement_content`, `ReplacementChunks` $\to$ `chunks`), including recursively inside nested array-of-object elements.
When running as an MCP server (`turbomcp`), `tools/list` can advertise parameter names in the host harness's preferred naming style (`turbostar` = `snake_case`, `antigravity` = `PascalCase`, `copilot` = `camelCase`), auto-detected from `clientInfo.name` during the MCP `initialize` handshake or configured via `--mcp-identity` / `TURBOSTAR_MCP_IDENTITY`.

---

## 1. File System Reading & Inspection

### `fs_list_dir`
*   **Description:** Lists the contents of a directory as a Markdown table (Type, Size, Lines, Permissions, and optional rich metadata). ALWAYS use this tool to list directory contents instead of running `ls` in a shell command.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative directory path under the project workspace or VFS URI (e.g., 'tmp://dir'). Defaults to '.' (project root). (Aliases: `directory`, `dir`, `target_dir`.)
    *   `rich_metadata` *(boolean, optional)*: If true, runs file header inspection to detect MIME types and format metadata (e.g. image dimensions, ELF architectures).
    *   `limit` *(integer, optional)*: Maximum number of files to return in the list. Defaults to 100.
    *   `offset` *(integer, optional)*: Starting offset for pagination. Defaults to 0.

### `fs_read_lines`
*   **Description:** Reads a specific range of text lines from a file. Output lines are prefixed with their 1-based line number in `<line_number>: <line_text>` format. Automatically appends a compact symbol codemap overview table when reading a partial range of a source or header file. For C/C++ implementation files, automatically extracts a mini Class Context preview showing the header declarations and types of referenced member variables and sibling methods used within the read range. When referenced user-defined structs, classes, or enums have known definitions within the project workspace, opportunistically appends a compact `### Type Definitions:` table with their definition paths and line ranges (asynchronously resolved via an opportunistic type cache and deduplicated per session). When a requested file path does not exist, automatically searches the project for existing files with matching basenames and suggests the closest candidate by path prefix.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').
    *   `start_line` *(integer, optional)*: The 1-based line number to start reading from. Defaults to 1 if omitted. Mutually exclusive with `tail`.
    *   `end_line` *(integer, optional)*: The 1-based line number to end reading at (inclusive). Defaults to reading the rest of the file if omitted. Mutually exclusive with `tail` and `length`.
    *   `length` *(integer, optional)*: The number of lines to read starting from `start_line`. Mutually exclusive with `end_line` and `tail`. (Aliases: `lines`, `num_lines`, `line_count`, `lines_count`, `count`.)
    *   `tail` *(integer, optional)*: Reads the specified number of lines from the end of the file. Mutually exclusive with `start_line`, `end_line`, and `length`.

### `fs_batch_read`
*   **Description:** Reads multiple files or code chunks in a single batched operation. Supports reading line ranges (`lines`), symbol definitions (`symbol`), or class context previews (`class_context`). Individual item failures (e.g. unknown symbol or file not found) output inline error notes rather than aborting the entire batch. Suppresses codemap overviews and candidate type tables when `batch_size > 1` to preserve context window tokens; when `batch_size == 1` and `type == "lines"`, retains the full codemap overview like `fs_read_lines`.
*   **Arguments:**
    *   `items` *(array of objects, required)*: List of read requests. (Aliases: `files`, `chunks`, `requests`.) Each item specifies:
        *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'src/mime.h'). (Aliases: `file`, `filename`.)
        *   `type` *(string, optional)*: Type of read operation: `'lines'` (default), `'symbol'`, or `'class_context'`.
        *   `start` *(integer, optional)*: 1-based start line (for type `'lines'`). (Aliases: `start_line`.)
        *   `end` *(integer, optional)*: 1-based end line (for type `'lines'`). (Aliases: `end_line`.)
        *   `length` *(integer, optional)*: Number of lines to read starting from `start`. Mutually exclusive with `end` and `tail`. (Aliases: `lines`, `num_lines`, `line_count`.)
        *   `tail` *(integer, optional)*: Number of lines to read from the end of the file. Mutually exclusive with `start`, `end`, and `length`.
        *   `name` *(string, optional)*: Symbol name (required for type `'symbol'`) or optional class name (for type `'class_context'`). (Aliases: `symbol`, `symbol_name`, `class_name`.)

### `fs_read_symbol`
*   **Description:** Read the full definition of a function, method, class, struct, or variable by name from a file. Use this to inspect a specific symbol`s implementation without guessing line numbers or reading full files.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').
    *   `symbol_name` *(string, required)*: The name of the function, method, class, struct, or variable to read. Supports namespace/class scopes (e.g. `Class::method`).

### `fs_file_codemap`
*   **Description:** Provide a symbol codemap overview table for a file showing functions, methods, classes, and structs along with their start line and end line numbers. Use this tool to inspect symbol boundaries and locate specific functions before reading full source files into context. When a file contains more than 50 symbols and `min_lines` is not explicitly passed, automatically performs kind-aware adaptive pruning to filter out trivial 1-line fields and enum members while preserving function/method declarations and class structures, appending a transparent disclosure note.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'src/ui/terminal_window.cpp').
    *   `min_lines` *(integer, optional)*: Minimum line count threshold to filter out trivial inline declarations (default: 1). If explicitly passed as `1`, disables kind-aware adaptive pruning.
    *   `full` *(boolean, optional)*: Whether to return un-truncated whole-file symbols and section headings (default: true).
    *   `max_symbols` *(integer, optional)*: Maximum symbol count cap (default: 0 for unlimited).

### `fs_grep_files`
*   **Description:** Search for a pattern (string or RE2 regular expression) across files or directories. Use this instead of shell grep. Returns formatted markdown with line numbers, enclosing symbol annotations, and inline code snippets for matched LSP symbol definitions. When a specified search path does not exist, validates the path and suggests closest matching alternatives by path prefix. Ideal for finding definitions, usages, or error messages across the codebase.
*   **Arguments:**
    *   `pattern` *(string, required)*: The RE2 regular expression to search for.
    *   `case_insensitive` *(boolean, optional)*: Set to true to ignore case during regex/literal matching. Defaults to false (case-sensitive search).
    *   `include_binary` *(boolean, optional)*: Set to true to search binary files as well. Defaults to false (files containing control characters or null bytes are skipped).
    *   `include_ext` *(string, optional)*: Filter by file extension (e.g., '.cpp', '.py').
    *   `path` *(string, optional)*: Restrict search to a specific file or directory path relative to project root. Defaults to the document root if omitted. (Alias for `search_path`.)
    *   `search_path` *(string, optional)*: Restrict search to a specific file or directory path relative to project root. Defaults to the document root if omitted.
    *   `exclude_path` *(string, optional)*: Filter out files/directories containing this path substring or prefix (e.g. 'build/', 'vendor/'). Optional.
    *   `exclude_ext` *(string, optional)*: Filter out files with specified extension(s), single (e.g. '.log') or comma-separated (e.g. '.log,.json'). Optional.
    *   `exclude_pattern` *(string, optional)*: Regex or substring pattern to exclude matching file paths or lines. Optional.
    *   `limit` *(integer, optional)*: Cap the total number of detailed matches to prevent blowing out the context window. Defaults to 50. If exceeded, only filenames are listed for the remaining matches.

### `fs_read_binary`
*   **Description:** Reads binary content from a file and returns it as a base64 encoded string or space-separated hex bytes. Can read a specific range using offset and size.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').
    *   `offset` *(integer, optional)*: The 0-based byte offset to start reading from. Defaults to 0.
    *   `size` *(integer, optional)*: The number of bytes to read. Defaults to reading the rest of the file if omitted. A maximum limit (e.g., 50MB) may apply.
    *   `format` *(string, optional)*: The output format (`'base64'` or `'hex'`). Defaults to `'base64'`.

### `fs_regexp_lines`
*   **Description:** Search for a regular expression within a file and return matching lines as a Markdown table.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').
    *   `pattern` *(string, required)*: The RE2 regular expression pattern to search for (e.g., `'function.*foo'`).
    *   `case_insensitive` *(boolean, optional)*: Set to true to ignore case during regex matching. Defaults to false.

### `fs_file_size`
*   **Description:** Get the size of a single target file in bytes. Note: File sizes are also included in fs_list_dir; use fs_file_size only when you need the size of a single target file without listing full directory contents or incurring heavier metadata inspection.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').

### `fs_list_tests`
*   **Description:** Returns a markdown table of available test names in the project, optionally filtered by a pattern.
*   **Arguments:**
    *   `pattern` *(string, optional)*: Optional pattern (string or RE2 regular expression) to filter test names.

### `fs_glob`
*   **Description:** Returns a list of files matching a glob pattern (e.g. `src/**/*.cpp`, supporting double-star ** wildcards) relative to the project root. Can be scoped to a directory with `path`. Registered with alias `fs_find_files`. When `path` is an explicit directory (not `.`), `pattern` defaults to `*`.
*   **Arguments:**
    *   `pattern` *(string, optional)*: The glob pattern to search for (e.g. `*.cpp`, `src/**/*.cpp`, or `*turbomcp*`). Alias: `query`. Required when `path` is project root (`.`), defaults to `*` when `path` is a subdirectory.
    *   `path` *(string, optional)*: The root directory to search within, relative to the project root or VFS URI (e.g. `src`, `build`, or `include://`). Defaults to project root (`.`). Aliases: `search_path`, `directory`.

### `fs_man`
*   **Description:** Lookup and render system man pages (library functions, system calls, or commands) as Markdown. Use this to find exact C/C++ function signatures, parameter names/types, required header files, return codes, and behavior of standard library APIs (e.g., malloc, printf, sockets, pthread) or system utilities. Highly recommended before writing or debugging API calls.
*   **Arguments:**
    *   `name` *(string, required)*: The name of the function, library call, system call, or command to lookup (e.g., `'malloc'`, `'mmap'`, `'open'`, `'printf'`, `'pthread_create'`).
    *   `section` *(string, optional)*: Optional man page section (e.g., `"3"` for library functions, `"2"` for system calls, `"1"` for commands). If omitted, prioritizes library calls (section 3) first.
    *   `filter` *(string, optional)*: Optional. Extract only the portion of the rendered man page matching this directive or section name (e.g., `'ProtectKernelTunables'` or `'SANDBOXING'`). Use this to avoid returning a large man page when you only need a specific part.
    *   `output_path` *(string, optional)*: Optional relative file path under the project workspace or VFS URI (e.g., `'tmp://man.md'`) to save the rendered Markdown output to instead of returning it.

### `fs_man_search`
*   **Description:** Search system manual page names and descriptions for a keyword (similar to 'man -k' or 'apropos'). Returns matching commands, system calls, or library functions with their section numbers and descriptions in a markdown table.
*   **Arguments:**
    *   `query` *(string, required)*: The keyword or search phrase (e.g., `'socket'`, `'pthread'`, `'printf'`).
    *   `section` *(string, optional)*: Optional section to filter results (e.g., `"1"` for commands, `"2"` for system calls, `"3"` for library functions).

### `markdown_extract`
*   **Description:** Extract specific sections, directives, or topics from a Markdown document or VFS file (e.g. `docs/design.md` or `system://tools_detailed.md`). Use this to extract targeted documentation sections without reading massive files into context.
*   **Arguments:**
    *   `path` *(string, required)*: Relative file path under the project workspace or VFS URI (e.g., `docs/design.md` or `system://tools_detailed.md`).
    *   `query` *(string, required)*: The specific topic, directive name (e.g., `ProtectKernelTunables`), question, or section heading to extract.
    *   `output_path` *(string, optional)*: Optional relative file path under the project workspace or VFS URI (e.g. `tmp://extract.md`) to save the extracted Markdown result.
    *   `async` *(boolean, optional)*: Optional. If true, runs extraction in the background. Default is false (synchronous extraction).

---

## 2. File System Mutation

*Note: All mutation tools enforce write-access permissions and strictly prevent modifying files currently active in an editor buffer to avoid race conditions.*

### `fs_replace_lines`
*   **Description:** Surgically edit a file by providing an array of line operations (add, remove, replace). Edits MUST be sorted in descending line_number order to prevent line-shifting offsets.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Path to the file to edit.
    *   `edits` *(array of objects, required)*: A list of edit operations.
        *   `line_number` *(integer, required)*: The 1-based line number to target.
        *   `type` *(string, required)*: The type of edit operation (`add`, `remove`, `replace`).
        *   `original_text` *(string, optional)*: Required for `remove` and `replace`. The exact full content of the original line(s) being modified. You MAY provide multiple lines separated by \n to replace entire blocks of code. Used for safety verification. Pass empty string for `add`.
        *   `replace_with` *(string, optional)*: Required for `add` and `replace`. The new content to insert or replace the line with. You MAY use newline characters (\n) here to insert multiple lines. Pass empty string for `remove`.
    *   `strict` *(boolean, optional)*: If true, reject (and revert) the edits when they would leave braces unbalanced, instead of applying them and only issuing a warning. Defaults to false.

### `fs_replace_content`
*   **Description:** Edit a file by replacing a unique contiguous block of text (target_content) with a new block (replacement_content), avoiding line-shifting errors. Use function_hint or line_hint to resolve ambiguity if target_content appears multiple times in a file.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Path to the file to edit.
    *   `target_content` *(string, required)*: The exact, contiguous block of text to replace in the file.
    *   `replacement_content` *(string, required)*: The new content that will replace `target_content`.
    *   `line_hint` *(integer, optional)*: A 1-based line number hinting where the block starts. Required to resolve ambiguity if the target content appears multiple times.
    *   `function_hint` *(string, optional)*: The name of the enclosing function, method, or class (e.g., `'execute'`). Highly recommended for long files to restrict search scope and resolve ambiguity.
    *   `start_line` *(integer, optional)*: A 1-based start line number establishing a search window boundary for target content.
    *   `end_line` *(integer, optional)*: A 1-based end line number establishing a search window boundary for target content.
    *   `strict` *(boolean, optional)*: If true, reject (and revert) the edit when it would leave braces unbalanced, instead of applying it and only issuing a warning. Defaults to false.

### `fs_multi_replace_content`
*   **Description:** Replaces multiple non-contiguous blocks of text across a single file in a single atomic transaction. If any chunk fails to match or breaks syntax/brace-balance in strict mode, all changes are cleanly rolled back.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Path to the file to edit.
    *   `chunks` *(array of objects, required)*: Array of replacement chunks to apply atomically.
        *   `target_content` *(string, required)*: The exact block of text in the file to replace.
        *   `replacement_content` *(string, required)*: The new text block that will replace `target_content`.
        *   `line_hint` *(integer, optional)*: A 1-based line number hinting where `target_content` is located.
        *   `function_scope` *(string, optional)*: Enclosing function/class/method name (e.g. `'validate_args_impl'`) to restrict search scope.
        *   `start_line` *(integer, optional)*: A 1-based start line boundary for search scope.
        *   `end_line` *(integer, optional)*: A 1-based end line boundary for search scope.
    *   `strict` *(boolean, optional)*: If true, reject (and revert) the edits if they leave braces unbalanced. Defaults to false.

### `fs_write_file`
*   **Description:** Creates a new file, overwrites an existing file, or safely appends content to an existing file.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Path to the file to write.
    *   `content` *(string, required)*: The entire complete content to write into the file, or content to append.
    *   `force_overwrite` *(boolean, optional)*: Set to true to overwrite an existing file. Defaults to false. Mutually exclusive with `append`.
    *   `append` *(boolean, optional)*: Set to true to safely append `content` to the end of an existing file. Defaults to false. Mutually exclusive with `force_overwrite`.

### `fs_mkdir`
*   **Description:** Create a directory, including any necessary parent directories (like mkdir -p). Supports workspace relative paths or virtual URIs (e.g., `tmp://dir`). Use this tool when creating directory structures before writing files, instead of running shell `mkdir` commands.
*   **Arguments:**
    *   `path` *(string, required)*: Relative directory path under the project workspace or VFS URI (e.g., 'tmp://dir'). Path to the directory to create.

### `fs_purge_tmp`
*   **Description:** Purges (deletes) files and directories in the virtual `tmp://` scratch space. If a substring is provided, only deletes files/directories whose names contain the substring.
*   **Arguments:**
    *   `substring` *(string, optional)*: Only delete files containing this substring in their name/path.

---

## 3. Compilation & Diagnostics

### `fs_run_tests`
*   **Description:** Runs the project's test suite and returns console output. Catches crashes and dumps backtraces. Multiple test names can be passed in `test_names` (e.g. `["unit_foo", "unit_bar"]`) to compile and execute them together in a single batch without parallel build lock contention. To discover test names, read system://project/testlist.md (or system://project/testlist.md?search=<query>) with fs_read_lines instead of running `meson test --list` in a shell command.
*   **Arguments:**
    *   `test_names` *(string or array of strings, optional)*: Specific test name(s) or substrings to execute (e.g. `["unit_foo", "unit_bar"]`). If some requested names resolve and others do not, the resolved tests are executed and the unresolved names (with fuzzy suggestions if any) are reported at the end. If omitted, runs the full test suite. (Aliases: `test_name`, `tests`, `test`.)
    *   `timeout` *(integer, optional)*: Optional execution timeout in seconds. Defaults to 300.
    *   `verbose` *(string or boolean, optional)*: Controls output verbosity. Accepts `"auto"` (default), `"true"` / `true`, or `"false"` / `false`. Error logs (`--print-errorlogs` / `--output-on-failure`) are always enabled so failing tests always surface their failure logs. Setting `true` additionally passes `-v` / `-V` to print full stdout/stderr even for passing tests.
    *   `build_dir` *(string, optional)*: Optional build directory path relative to project root (e.g. `"build"` or `"build-asan"`). Defaults to the configured project build directory. (Aliases: `build_directory`, `builddir`.)
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before auto-backgrounding (`0` = immediate background, max `120`). Defaults to `30s` in TUI or `90s` over MCP. Live Ninja build and Meson/CTest progress is reported via `manage_task`.

### `fs_compile_project`
*   **Description:** Compiles the entire project and returns raw console output. Populates the workspace error list. Supports clean rebuilds and bounded-wait auto-backgrounding via `wait_sec` (tracked via `manage_task` with live Ninja `[cur/tot]` progress).
*   **Arguments:**
    *   `clean` *(boolean, optional)*: If true, forces a completely clean rebuild before compiling to clear out stale artifacts. Defaults to false.
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before returning a background task ID (`0` = immediate background, max `120`). Defaults to `30s` in TUI or `90s` over MCP.
    *   `timeout` *(integer, optional)*: Optional compilation timeout in seconds. Defaults to 600.
    *   `build_dir` *(string, optional)*: Optional build directory path relative to project root (e.g. `"build"` or `"build-asan"`). Defaults to the configured project build directory. (Aliases: `build_directory`, `builddir`.)

### `fs_compile_file`
*   **Description:** Compiles a single file and returns the console output. Use this for fast compile and syntax feedback on a single file without running a full project build or link. NOTE: This does NOT link the project, so the binary is NOT updated; to rebuild/link the executable, use `fs_compile_project`.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file to compile, relative to the project root.
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before returning a background task ID (`0` = immediate background, max `120`). Defaults to `30s` in TUI or `90s` over MCP.
    *   `timeout` *(integer, optional)*: Optional timeout in seconds. Defaults to 600.

### `fs_compile_info`
*   **Description:** Retrieves the exact compile command (from compile_commands.json), the last compile time, and any active build/LSP diagnostics for a specific file.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file, relative to the project root.

---

## 4. UI Overlays & Feedback

### `flag_as_error`
*   **Description:** Flags a specific line in a file as an error or warning, creating a diagnostic overlay in the editor UI.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').
    *   `line` *(integer, required)*: The 1-based line number of the error.
    *   `column` *(integer, required)*: The 1-based start column number of the error. Use 1 if unknown.
    *   `length` *(integer, required)*: The length of the error highlight in characters. Use 0 to highlight the whole line.
    *   `error_string` *(string, required)*: The description of the error.
    *   `is_warning` *(boolean, required)*: True if this is a warning, false if it is a hard error.

### `clear_all_errors`
*   **Description:** Clears all currently flagged errors and warnings from the editor UI.
*   **Arguments:** None.

### `agent_set_status`
*   **Description:** Sets a brief status message in the editor's status bar to inform the user of progress.
*   **Arguments:**
    *   `message` *(string, required)*: The brief status message (e.g., 'Analyzing code...').

### `open_in_editor`
*   **Description:** Open a file in the editor UI for the user to view or edit. If the file is already open in a window, that window is activated and focused; otherwise, the file is loaded in a new window.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt').

---

## 5. Semantic Code Analysis (LSP)

Semantic code intelligence (symbol outlines, called dependencies, type definitions, class context previews, and LSP symbol definitions) is integrated directly into `fs_read_lines`, `fs_batch_read`, `fs_read_symbol`, `fs_file_codemap`, and `fs_grep_files`.

---

## 6. Environment & Misc

### `ask_user`
*   **Description:** Ask the user one or more questions to gather preferences, clarify requirements, or make decisions. When using this tool, prefer providing multiple-choice options. An `Other` text input field is automatically added.
*   **Arguments:**
    *   `questions` *(array of objects, required)*:
        *   `question` *(string, required)*: The complete question to ask the user.
        *   `options` *(array of strings, optional)*: The selectable choices for the question.

### `activate_skill`
*   **Description:** Activates a specialized agent skill by name. Returns the skill's instructions wrapped in `<skill_content>` tags. These provide specialized guidance for the current task. Use this when you identify a task that matches a skill's description. ONLY use names exactly as they appear in the *Available Skills* section.
*   **Arguments:**
    *   `name` *(string, required)*: The name of the skill to activate.

### `activate_tool_family`
*   **Description:** Activates a specialized tool family by name. This makes all tools belonging to that family available in the agent's context. By default, only the 'base' family is active.
*   **Arguments:**
    *   `name` *(string, required)*: The name of the tool family to activate.

### `get_current_datetime`
*   **Description:** Returns the current date and time as a markdown table. Includes Unix time, Year, Month, Day, Hour, Minute, Second, and Timezone.
*   **Arguments:** None.

### Tool, Skill & State Discovery via `system://` VFS
Tool discovery, skill discovery, and workspace diagnostic summaries are performed via the Virtual Filesystem (`system://`) scheme rather than function calls:
*   `system://tools.md` (or `system://tools.md?search=pattern`): Reads a Markdown table summarizing all active tools (`| Tool Name | Description |`).
*   `system://tools_detailed.md` (or `system://tools/details.md`): Reads full parameter schemas (types, descriptions, required fields) for deep inspection.
*   `system://skills.md` (or `system://skills.md?search=pattern`): Reads a Markdown table of all available agent skills, URIs, and descriptions (replacing `list_skills`).
*   `system://project/diagnostics.md` (or `system://project/summary.md`, `system://diagnostics.md`): Reads a Markdown summary of compiler errors, compiler warnings, and LSP diagnostics across workspace files (replacing `fs_compile_summary`).
*   `system://project/info.md` (or `system://project/overview.md`): Reads project workspace overview details, including root path, build system type, and instruction files (`GEMINI.md`, `AGENTS.md`).
*   `system://toolcalls.md` (or `system://toolcalls/summary.md`): Reads live per-tool execution timing statistics (calls, errors, last duration, total prepare/execute duration, average/max duration) and `mapped_file` cache telemetry for the current session.
*   `system://toolcalls/<tool_name>/last_timing`: Reads detailed timing breakdown (`prepare_duration_us`, `execute_duration_us`, `total_duration_us`), `mapped_file` cache deltas, and arguments for the most recent invocation of `<tool_name>`, plus session aggregates.

### `run_python`
*   **Description:** Executes Python code in a sandboxed environment. You MUST use print() statements to see output, as the script runs headlessly. Provide either `code` (direct execution) OR `path` (to run an existing script file). Optionally provide an array of PyPI `dependencies` to be temporarily installed via `uv`. Dynamically indicates whether script execution is strictly offline or has network access enabled.
*   **Arguments:**
    *   `code` *(string, optional)*: The raw Python code string to execute.
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://script.py'). Path to a Python script to execute.
    *   `dependencies` *(array of strings, optional)*: PyPI dependencies to temporarily install via 'uv' (if available). If a `venv` is also provided, they are installed into that virtual environment instead.
    *   `venv` *(string, optional)*: Path to a Python virtual environment directory (e.g. '.venv'). Its interpreter (`<venv>/bin/python`) is used to run the script, and any `dependencies` are installed into it. Resolved relative to the project root.

### `run_cpp`
*   **Description:** Compiles and executes C/C++ source code snippets or standalone probe files in a sandboxed environment. Use this to test C/C++ logic, verify API behavior, or run isolated probes without modifying codebase files. Supports compiler flags (`cflags`), linker flags (`ldflags`), pkg-config packages (`packages`), extra translation units (`sources`), and custom VFS paths (`tmp://`, `include://`). Provides proactive diagnostic tips on link failures suggesting appropriate packages or flags. Dynamically indicates whether code execution is strictly offline or has network access enabled.
*   **Arguments:**
    *   `code` *(string, optional)*: Inline C/C++ source code string to compile and run. Omitting `main()` relies on automatic entry point wrapping, which is for trivial cases only; for non-trivial code (headers, functions, structs), provide complete source including `main()`. Either `code` or `path` must be provided.
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g. `tmp://probe.c`, `src/main.cpp`) to a source file to compile and execute. Resolves disk paths and VFS URIs (`tmp://`, `include://`, `skills://`).
    *   `cflags` *(array of strings, optional)*: Array of compiler flags (e.g. `["-O2", "-Wall", "-DDEBUG=1", "-Iinclude"]`). Supports VFS URI include paths (e.g. `"-Itmp://"`, `"-Iinclude://"`). Defaults to the project's configured language standard (e.g. `"-std=c++23"`), or `"-std=c17"` for C source files.
    *   `ldflags` *(array of strings, optional)*: Array of linker library flags (e.g. `["-lncursesw", "-lsqlite3", "-L/usr/lib"]`) appended after source files on the compiler command line.
    *   `packages` *(array of strings, optional)*: Array of pkg-config package names (e.g. `["libpng", "zlib", "sqlite3"]`). Automatically queries `pkg-config --cflags --libs` and appends the necessary include directories, preprocessor definitions, and linker flags. Aliases: `pkg_config`, `pkgconfig`, `pkgs`.
    *   `sources` *(array of strings, optional)*: Array of extra translation unit source files or VFS URIs (e.g. `["src/fs_utils.cpp", "tmp://helper.cpp"]`) to compile and link into the probe binary.
    *   `timeout` *(integer, optional)*: Maximum execution runtime in seconds (1 to 60). Defaults to `10`.




### `web_fetch`
*   **Description:** Fetches content from a URL via HTTP/HTTPS. Useful for reading documentation or external resources. Implements domain-based access controls and prompts the user for permission.
*   **Arguments:**
    *   `url` *(string, required)*: The full URL to fetch (must start with http:// or https://).
    *   `method` *(string, optional)*: Optional HTTP method to use (e.g. `GET`, `POST`, `PUT`, `DELETE`, `HEAD`). Defaults to `GET`.
    *   `headers` *(object, optional)*: Optional custom HTTP request headers as key-value pairs (e.g. `{"Authorization": "Bearer token", "Content-Type": "application/json"}`).
    *   `output_path` *(string, optional)*: Optional relative file path under the project workspace or VFS URI (e.g. `tmp://file.txt`) to save the fetched content directly to disk.
    *   `filter` *(string, optional)*: Optional content processing filter to apply before returning or saving (e.g. `html_to_markdown`, `html_to_markdown_plain`, `html_extract_tables`).
    *   `no_ask` *(boolean, optional)*: If true, the tool will fail silently with a permission error if the domain is not pre-approved, rather than prompting the user for permission.


### `apply_text_filter`
*   **Description:** Applies a named content processing or format conversion filter (e.g., converting HTML to Markdown via `html_to_markdown`, aligning tables via `markdown_align_tables`, or sanitizing input via `strip_ansi`/`strip_utf8`) to input text or a workspace/VFS file. Optionally saves converted output directly to a workspace file.
*   **Arguments:**
    *   `filter` *(string, required)*: The name of the filter to apply (e.g., `strip_utf8`, `strip_ansi`, `html_to_markdown`, `html_to_markdown_plain`, `html_extract_tables`, `markdown_align_tables`, `meson_compile`, `meson_test`).
    *   `text` *(string, optional)*: The input text string to convert or filter. Either `text` or `path` must be provided.
    *   `path` *(string, optional)*: Optional relative file path under the project workspace or VFS URI (e.g. `tmp://page.html`) to read input text from.
    *   `output_path` *(string, optional)*: Optional relative file path under the project workspace or VFS URI (e.g. `tmp://out.md`) to save the converted output directly to disk.

### `run_shell_command`
*   **Description:** Runs an arbitrary shell command safely within the sandbox. Requires explicit user permission approval and interrupts the agent flow. Do NOT use run_shell_command to read files (use fs_read_lines), search code (use fs_grep_files), list tests (read system://project/testlist.md via fs_read_lines), run unit tests (use fs_run_tests), or check git status/diff/files (use git_status, git_list_files, git_diff_unstaged, git_log). Dynamically indicates whether command execution is strictly offline or has network access enabled.
*   **Arguments:**
    *   `command` *(string, required)*: The exact shell command to execute.
    *   `timeout` *(integer, optional)*: Optional timeout in seconds. Default is 300.
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion after user approval before returning a background task ID (`0` = immediate background, max `120`). Defaults to `30s` in TUI or `90s` over MCP.
    *   `force` *(boolean, optional)*: Set to true ONLY if native specialized tools are genuinely insufficient and you require explicit user approval for a raw shell command.

### `manage_task`
*   **Description:** Lists, inspects, waits for, or cancels background tasks (and active `run_executable` sessions). Always includes a compact table of currently running/queued tasks. Full outputs of completed tasks are persisted at `system://tasks/<task_id>.md`, and the live task index is at `system://tasks/index.md`.
*   **Arguments:**
    *   `action` *(string, optional)*: `"list"` (default when `task_id` is omitted), `"status"` (default when `task_id` is provided), `"wait_any"` (wait until any active task finishes), or `"cancel"` / `"kill"`.
    *   `task_id` *(string, optional)*: Task ID to inspect, wait for, or cancel (e.g., `"sim-1"`, `"build-2"`, `"app-1001"`).
    *   `wait_sec` *(integer, optional)*: Seconds to wait for `task_id` to finish (`0..120`). Defaults to `0` when `task_id` is omitted (instant snapshot), or `30s` (TUI) / `90s` (MCP) when `task_id` is provided.

---

## 7. Agent State & To-Do Management

### `agent_mark_milestone`
*   **Description:** Used to signal that a major task is complete or that you are pivoting to a completely new area. This helps the system manage long-term memory and context windows efficiently by compressing old history. Upon success, the tool response includes a reminder message listing the number of remaining outstanding todos and the text of the next todo item (repetition-limited to 2 reminders per item).
*   **Arguments:**
    *   `title` *(string, required)*: A short title for the completed task or the new milestone.
    *   `summary` *(string, required)*: A concise summary of the work that was just completed and the goal of the new phase.

### `agent_compress_history`
*   **Description:** Proactively pages out conversational history prior to this tool call into a saved milestone archive. This frees up your context window. A highly dense pointer message replaces the old history, allowing you to restore it later if needed.
*   **Arguments:**
    *   `title` *(string, required)*: A short title for the milestone you are archiving.
    *   `summary` *(string, required)*: A concise summary of the history being paged out.
    *   `tags` *(array of strings, optional)*: Semantic tags to label this archive.
    *   `target_episode_id` *(string, optional)*: The exact ID of the milestone or system message (e.g., 'episode_123') that acts as the UPPER boundary. If omitted, pages out the active/current block.
    *   `include_all_prior` *(boolean, optional)*: If true, ignores the lower boundary and compresses everything from the target back to the system prompt.

### `agent_restore_context`
*   **Description:** Pages in a previously saved context archive (episode). Use this if you need to resume work on an old task or look up historical context. Find the episode_id by using the `/memory` command or reading the SYSTEM MEMORY pointers in your history.
*   **Arguments:**
    *   `episode_id` *(string, required)*: The exact ID of the episode to restore.
    *   `compression_level` *(integer, optional)*: Controls how aggressively the archive is optimized during restoration. `0` = Raw history. `1` = Think-Free reasoning stripping (default). `2` = Terminal truncation / active level 2. Defaults to `1`.

### `agent_list_episodes`
*   **Description:** Lists all archived/paged-out episodes, returning a markdown table showing the Episode ID and their 'when to resume' reactivation hint.
*   **Arguments:** None.

### `agent_set_timer`
*   **Description:** Sets a timer (in seconds) that runs in the background. Once the timer expires, if the agent is idle, a notification wakes the agent.
*   **Arguments:**
    *   `seconds` *(integer, required)*: The duration of the timer in seconds.

---

## 8. Subagent Orchestration

### `invoke_subagent`
*   **Description:** Invokes a subagent to delegate tasks to. You must provide a `subagent_name`, a `task` (user request), or a `profile` (system instructions), or a combination of them.
*   **Arguments:**
    *   `name` *(string, required)*: A short, descriptive name for the subagent.
    *   `subagent_name` *(string, optional)*: Optional name of a pre-configured subagent profile.
    *   `profile` *(string, optional)*: System instructions and personality profile for the subagent.
    *   `task` *(string, optional)*: The initial task or request for the subagent to perform.
    *   `repository_url` *(string, optional)*: Optional git repository URL to pre-seed the remote A2A subagent workspace before execution. If omitted during remote A2A invocation, auto-defaults to the active project repository URL.
    *   `git_ref` *(string, optional)*: Optional branch or commit hash to checkout when pre-seeding the repository.
    *   `wait` *(boolean, optional)*: If true, the tool will wait for the subagent to complete its task and will return its final response directly. Defaults to false (asynchronous).
    *   `local_only` *(boolean, optional)*: If true, strictly restricts execution to local subagents. Defaults to false.

### `a2a_connect_server`
*   **Description:** Connects to a remote A2A server and registers it for remote subagent invocation (`invoke_subagent`).
*   **Arguments:**
    *   `name` *(string, required)*: Unique short name for the server (e.g. `devpc` or `gpu_node`).
    *   `url` *(string, required)*: Base URL of the A2A server (e.g. `http://devpc.local:7820`).
    *   `auth_token` *(string, optional)*: Optional bearer token or API key for authentication.
    *   `persistent` *(boolean, optional)*: If true, saves server connection to project-local settings (`.cache/turbostar/projects/<hash>/a2a_servers.json`). Defaults to false (ephemeral).

### `list_subagents`
*   **Description:** Lists all active subagents managed by the current agent. Returns a Markdown table of ID, Name, and Status.
*   **Arguments:** None.

### `get_subagent_status`
*   **Description:** Returns detailed status information about a specific subagent.
*   **Arguments:**
    *   `id` *(integer, required)*: The ID of the subagent to query.

### `send_message`
*   **Description:** Sends a message or command to an active subagent, appending it to their processing queue.
*   **Security:**
    *   Maximum message length: 100KB (prevents DoS attacks)
    *   Validates target agent exists and is a direct child of the calling agent
*   **Arguments:**
    *   `id` *(integer, required)*: The ID of the subagent.
    *   `message` *(string, required)*: The text message or instruction to send (max 100KB).

### `wait_for_subagent`
*   **Description:** Pauses execution until the specified subagent finishes its current task and returns to an idle state.
*   **Arguments:**
    *   `id` *(integer, required)*: The ID of the subagent to wait for.

### `get_subagent_output`
*   **Description:** Retrieves the entire interaction history of a specific subagent.
*   **Arguments:**
    *   `id` *(integer, required)*: The ID of the subagent to query.

### `report_final_result`
*   **Description:** Reports the final result or summary of the completed task back to the parent agent. This replaces the default full interaction history returned to the parent with only the reported final result.
*   **Arguments:**
    *   `result` *(string, required)*: The final result or outcome to report to the parent.

### `kill_subagent`
*   **Description:** Closes and terminates a specific subagent by its ID.
*   **Arguments:**
    *   `id` *(integer, required)*: The ID of the subagent to terminate.

---

## 9. Crashdump & Crash Analysis

### `crashdump_list`
*   **Description:** Returns a markdown table of recent crashdumps (crashes) generated by commands in the sandbox, up to a specified limit.
*   **Arguments:**
    *   `limit` *(integer, optional)*: Optional limit on the maximum number of recent crash dumps to return. Defaults to 20.

### `crashdump_get_info`
*   **Description:** Retrieves detailed backtrace analysis and info for a specific crashdump by Crash ID (PID). If `crash_id` is omitted, retrieves information for the most recent crash.
*   **Arguments:**
    *   `crash_id` *(string, optional)*: The Crash ID of the crashed executable. If omitted, defaults to the latest crash.

### `crashdump_clear`
*   **Description:** Deletes all crash dumps from the disk and clears the internal crash dump list. Use this to remove stale crash dumps after they have been investigated.
*   **Arguments:** None.

---

## 10. SQLite Database Operations

### `sqlite_create_db`
*   **Description:** Creates a new persistent SQLite database for the project.
*   **Arguments:**
    *   `database` *(string, required)*: The simple name of the database to create (no paths or extensions).

### `sqlite_delete_db`
*   **Description:** Deletes an existing SQLite database for the project.
*   **Arguments:**
    *   `database` *(string, required)*: The simple name of the database to delete.

### `sqlite_list_db`
*   **Description:** Lists all persistent SQLite databases available for the project.
*   **Arguments:** None.

### `sqlite_perform`
*   **Description:** Executes arbitrary SQL queries on a persistent SQLite database. Returns results as a Markdown table.
*   **Arguments:**
    *   `database` *(string, required)*: The simple name of the database to query.
    *   `query` *(string, required)*: The SQL command(s) to execute.

---

## 11. Git Operations

These tools allow the agent to interact with the project's Git repository.

### `git_status`
*   **Description:** Get the git status of the project repository as a Markdown table (shows staged, unstaged, and untracked files). Use this instead of running `git status` via run_shell_command.
*   **Arguments:** None.

### `git_list_files`
*   **Description:** List tracked files in the Git repository index under a specified path or directory as a Markdown table with real-time status annotations (MOD, DEL, UNM). Use this tool to query tracked git files instead of running `git ls-files` via run_shell_command.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path or directory under project root (defaults to '.').
    *   `pattern` *(string, optional)*: Optional pattern or substring to filter filenames (e.g. '.cpp' or 'src/').
    *   `limit` *(integer, optional)*: Maximum number of files to return (defaults to 500, max 5000).

### `git_add`
*   **Description:** Stages specific files or directories for the next commit (git add <paths>).
*   **Arguments:**
    *   `paths` *(array of strings, required)*: List of paths relative to the project root to stage (e.g., ['src/main.cpp', 'docs/']).

### `git_unstage`
*   **Description:** Unstage files that have been added to the Git index (git reset HEAD <paths>). Does not discard local file changes.
*   **Arguments:**
    *   `paths` *(array of strings, required)*: List of paths relative to the project root to unstage.

### `git_commit`
*   **Description:** Commit the currently staged changes with the provided commit message.
*   **Arguments:**
    *   `message` *(string, required)*: The commit message.

### `git_diff_unstaged`
*   **Description:** View the uncommitted/unstaged git diff for a specific file or directory (use '.' for the entire project). Use this instead of running 'git diff' via the shell. Returns raw patch output.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file or directory to diff, relative to the project root.

### `git_diff_staged`
*   **Description:** View the staged git diff for a specific file or directory (use '.' for the entire project). Use this instead of running 'git diff --staged' or 'git diff --cached' via the shell. Returns raw patch output.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file or directory to diff, relative to the project root.

### `git_log`
*   **Description:** View recent commit messages in the repository (git log -n <limit> --oneline). Use this instead of running `git log` or `git show` via run_shell_command.
*   **Arguments:**
    *   `limit` *(integer, optional)*: The maximum number of commits to retrieve. Defaults to 10. Parameter aliases like `max_count`, `n`, `max_commits`, `count`, and `max_results` are supported.
    *   `path` *(string, optional)*: Optional path to a file or directory relative to the project root. Defaults to '.' (entire workspace). Parameter aliases like `file_path`, `filepath`, `filename`, and `file` are supported.

### `git_blame`
*   **Description:** View the commit-level git blame history of a file, consolidated into contiguous ranges of lines with commit summary and date. Grounding code is provided for the start line of each range to assist the agent.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file, relative to the project root.
    *   `start_line` *(integer, optional)*: Optional 1-based start line. Defaults to 1.
    *   `end_line` *(integer, optional)*: Optional 1-based end line. Defaults to the end of the file.

### `git_branch_list`
*   **Description:** List all git branches in the repository as a Markdown table, indicating the currently active branch.
*   **Arguments:** None.

### `git_branch_create`
*   **Description:** Create a new git branch from the current HEAD.
*   **Arguments:**
    *   `branch_name` *(string, required)*: The name of the new branch to create.

### `git_checkout_branch`
*   **Description:** Switch to an existing git branch (git checkout <branch>).
*   **Arguments:**
    *   `branch_name` *(string, required)*: The name of the branch to switch to.

### `git_diff_from_branch`
*   **Description:** Compare the current working tree against another branch (git diff <branch>). Returns raw patch output.
*   **Arguments:**
    *   `branch_name` *(string, required)*: The name of the branch to compare against.

### `git_pull`
*   **Description:** Synchronize the current branch with the remote (git pull).
*   **Arguments:** None.

### `git_push`
*   **Description:** Push the current branch to the remote repository. Note: force pushing requires explicit user approval.
*   **Arguments:**
    *   `force` *(boolean, optional)*: Whether to force push.

### `git_restore`
*   **Description:** Discard uncommitted local changes to a file or directory (git checkout/restore <path>). Does not affect staged files.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the file or directory to restore.

### `git_init`
*   **Description:** Initialize a new Git repository in the current project root. Fails if a .git directory already exists.
*   **Arguments:** None.

## 8. Agent Mode Management

### `enter_plan_mode`
*   **Description:** Switch to Plan Mode to safely research, design, and plan complex changes using read-only tools.
*   **Arguments:**
    *   `reason` *(string, optional)*: Short reason explaining why you are entering plan mode.

### `exit_plan_mode`
*   **Description:** Exit Plan Mode and request user approval for the finalized plan. Upon approval, modifying tools will be unlocked.
*   **Arguments:**
    *   `plan_title` *(string, required)*: A short title for the plan (1-5 words).
    *   `plan_summary` *(string, required)*: The complete, step-by-step finalized plan to present to the user.
    *   `page_out_history` *(boolean, optional)*: If true, compresses all exploratory work done since entering Plan Mode into a single milestone on disk, leaving only the plan in the active context window to save tokens. Strongly recommended.

## 9. Interactive Execution & Debugging

### `agent_set_application_binary`
*   **Description:** Sets the main application binary/executable path for run and debug operations. Note: The path must be specified relative to the `build/` directory (e.g., `'turbostar'` or `'test_tool_infrastructure'`).
*   **Arguments:**
    *   `path` *(string, required)*: The path to the main application executable, relative to the `build/` directory.

### `run_executable`
*   **Description:** Runs a binary/executable located within the project directory (or the configured main application if omitted), optionally under GDB debugging with split screen or CPU performance sampling. Unlike `run_shell_command`, this tool runs directly without requiring user permission or confirmation prompts. Always prefer this tool over `run_shell_command` for running project executables, binaries, and benchmarks. Returns JSON with `app_run_id` and `gdb_run_id`. In GDB mode (`debugger: true`), send commands to GDB via `agent_write_to_run(run_id="gdb", data="break <loc>\ncontinue\n", output=true)` (or simply omit `run_id`), inspect state with `agent_write_to_run(data="bt\n" or "p <var>\n", output=true)`, and clean up with `agent_terminate_run()`. Terminating either ID terminates both linked sessions and reports both IDs.
*   **Arguments:**
    *   `binary` *(string, optional)*: Optional relative or build path to the executable within the project directory (e.g., `'crash'`, `'build/crash'`, `'turbostar'`). Defaults to the configured main application binary. Aliased by `executable` and `path`.
    *   `arguments` *(string, optional)*: Command line arguments to pass to the application. Aliased by `args`.
    *   `args` *(string, optional)*: Command line arguments to pass to the application. Alias for `arguments`.
    *   `debugger` *(boolean, optional)*: If true, starts the application with a split screen debugger (GDB/GDBServer). Defaults to false.
    *   `wait_sec` *(integer, optional)*: Optional time in seconds to wait for the application to finish or exit after starting. Defaults to `0` (async execution, max `300`), or `5` if `output` is true and `wait_sec` is omitted. (Alias: `wait_for_time`.) Also registers `app-<id>` (and `gdb-<id>` in debugger mode) in `manage_task`.
    *   `collect_performance` *(boolean, optional)*: If true, enables CPU cycle performance profiling sampling via `LD_PRELOAD` during execution. Defaults to false.
    *   `output` *(boolean, optional)*: Optional. If true, captures and returns the application output that results from running the executable. When true, waits up to `wait_sec` seconds (defaulting to 5s if omitted) for the process to finish before returning. Defaults to false.

### `agent_get_profile_summary`
*   **Description:** Returns top functions and source lines ranked by CPU cycle percentage from the active or specified performance profile run.
*   **Arguments:**
    *   `run_id` *(string or integer, optional)*: The execution run ID returned by `run_executable` (e.g. `'run_1'`, `1`, or `'editor'`). If omitted or empty, returns the active profile from the most recent run.
    *   `limit` *(integer, optional)*: Maximum number of top functions and lines to return. Defaults to 10.

### `agent_get_profile_details`
*   **Description:** Returns line-by-line performance profiling details with source lines and CPU cycle percentages (file_percentage or function_percentage) for a target source file or function name.
*   **Arguments:**
    *   `run_id` *(string or integer, optional)*: The execution run ID returned by `run_executable` (e.g. `'run_1'`, `1`, or `'editor'`). If omitted or empty, returns details for the active profile from the most recent run.
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Source file path to filter line performance samples.
    *   `function_name` *(string, optional)*: Function name to filter line performance samples.

### `agent_wait_for_app`
*   **Description:** Waits until a running process has either ended/crashed or reached a settled state without output for at least 500ms. Returns JSON with execution status, is_alive, age_ms, and optional crash_notification.
*   **Arguments:**
    *   `run_id` *(integer or string, optional)*: Optional execution run ID (e.g. `1010`, `'1010'`, `'run_1010'`) or alias: `'app'` (latest application run), `'gdb'` (latest debugger session), or `'latest'`. If omitted, automatically defaults to the most recent application run.
    *   `type` *(string, optional)*: The wait condition: `'ended'` (default) waits for process termination or crash, `'settled'` waits for either termination or 500ms of no output.
    *   `timeout_sec` *(integer, optional)*: Maximum time in seconds to wait before returning status `'timeout'`. Defaults to 30.

### `agent_debug_coredump`
*   **Description:** Launches a GDB session attached to the coredump for a given crash_id. Returns JSON containing gdb_run_id. Next, send `bt` via `agent_write_to_run` to locate crash frame N, then `frame <N>` to inspect variables, and clean up with `agent_terminate_run`.
*   **Arguments:**
    *   `crash_id` *(string, required)*: The unique crash ID from the crash database to debug.

### `agent_write_to_run`
*   **Description:** Writes/injects keyboard input sequences into the application or debugger PTY master stream (e.g. sending commands to GDB).
*   **Arguments:**
    *   `run_id` *(integer or string, optional)*: Optional execution run ID (e.g. `1010`, `'1010'`, `'run_1010'`) or alias: `'gdb'` (latest debugger session), `'app'` (latest application run), or `'latest'`. If omitted, automatically defaults to the active debugger session (if present) or the most recent run.
    *   `data` *(string, required)*: The raw string data or escape sequence to inject.
    *   `output` *(boolean, optional)*: If true, records terminal output, waits for the terminal state to settle, and returns the recorded text in the tool response. Defaults to false.

### `agent_get_run_terminaldump`
*   **Description:** Returns an ASCII terminal dump of the screen buffer, cursor coordinates, and process alive status (`process running` / `process ended`) for a given run ID formatted as clean Markdown with a fenced code block (with trailing spaces per line and trailing empty lines stripped).
*   **Aliases:** `agent_get_run_screenshot`, `agent_run_get_terminaldump`, `agent_run_get_screenshot`.
*   **Arguments:**
    *   `run_id` *(integer or string, optional)*: Optional execution run ID (e.g. `1010`, `'1010'`, `'run_1010'`) or alias: `'gdb'` (latest debugger session), `'app'` (latest application run), or `'latest'`. If omitted, automatically defaults to the active debugger session (if present) or the most recent run.
    *   `settle` *(boolean, optional)*: If true, waits up to 3 seconds for terminal content to settle before dumping the screen.

### `agent_terminate_run`
*   **Description:** Terminates/stops a running process and closes its window based on its run ID. If the run is linked to another session (e.g. application and attached GDB debugger), both sessions are terminated and both IDs are reported. Redundant calls to terminate the companion session succeed benignly.
*   **Arguments:**
    *   `run_id` *(integer or string, optional)*: Optional execution run ID (e.g. `1010`, `'1010'`, `'run_1010'`) or alias: `'app'`, `'gdb'`, or `'latest'`. If omitted, automatically defaults to the most recent application run or active session.

---

## 10. Specialized Tool Families

### `x86_disassemble` (Family: `x86`)
*   **Description:** Disassembles x86/x64 machine code from either an ELF/binary file (`path` with optional `symbol`, `offset`, `size`) or raw bytes (`data` in hex or Base64). Automatically resolves ELF call targets, PLT stubs, global objects, intra-function branch offsets (`<+0x...>`), and `.rodata` string literals (`<str#N>` with a `#### Referenced String Literals` table below).
*   **Arguments:**
    *   `path` *(string, optional)*: Path to an ELF or binary file relative to the project root. Either `path` or `data` is required.
    *   `symbol` *(string, optional)*: Function symbol or section name (e.g. `'main'` or `'.text'`) when `path` is provided. Automatically resolves offset and size from `.symtab`.
    *   `offset` *(integer or string, optional)*: Starting byte offset (or virtual address) when `path` is provided (e.g. `0` or `'0x114D8'`).
    *   `size` *(integer or string, optional)*: Number of bytes to disassemble when `path` is provided. Defaults to the symbol size (or 256 bytes, max 4096).
    *   `data` *(string, optional)*: Raw machine code bytes to disassemble (Base64 or space-separated/contiguous ASCII hex) when `path` is not used.
    *   `format` *(string, optional)*: The input format (`'hex'`, `'base64'`, or `'auto'`). Defaults to `'auto'`.
    *   `mode` *(string, optional)*: The CPU mode (`'16'`, `'32'`, or `'64'`). Defaults to `'64'` (or auto-detected from ELF header).
    *   `syntax` *(string, optional)*: Assembly syntax format (`'att'` or `'intel'`). Defaults to `'att'`.
    *   `address` *(integer or string, optional)*: The starting runtime address/IP offset for raw `data`. Defaults to 0.
    *   `brief` *(boolean, optional, alias `asm_only`)*: If `true`, omits the address and raw byte columns as well as parenthesized hex target addresses, emitting only clean assembly instructions, labels, symbolic call targets, and source line comments. Defaults to `false`.

### `x86_assemble` (Family: `x86`)
*   **Description:** Assembles a single x86/x64 assembly instruction string into its corresponding machine code bytes (space-separated hex).
*   **Arguments:**
    *   `instruction` *(string, required)*: The assembly instruction to assemble (e.g. `'mov eax, eax'`).
    *   `mode` *(string, optional)*: The CPU mode (`'16'`, `'32'`, or `'64'`). Defaults to `'64'`.
    *   `syntax` *(string, optional)*: Assembly syntax format (`'intel'` or `'att'`). Defaults to `'intel'`.

### `hexdump` (Family: `hexedit`)
*   **Description:** Generates a formatted hexadecimal dump of a binary file. Annotates output with binary structure details (like ELF or PNG segments) automatically using registered syntax highlighters.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the binary file relative to project root.
    *   `offset` *(integer or string, optional)*: 0-based byte offset to start the dump. Defaults to 0.
    *   `size` *(integer or string, optional)*: Number of bytes to dump. Defaults to symbol/section size when `offset_by_name` is used, otherwise 256 (maximum 4096).
    *   `offset_by_name` *(string, optional, alias `symbol`)*: Optional section/chunk/symbol name (e.g. `'.text'` or `'main'`) to resolve offset and default size automatically.
### `hexwrite` (Family: `hexedit`)
*   **Description:** Overwrites/patches raw bytes at a specific offset in a binary file. Creates a new file or expands an existing file if the offset exceeds the current file size.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the binary file relative to project root.
    *   `data` *(string, required)*: Hexadecimal bytes to write, optionally space-separated or with prefix (e.g. `'0x7f 0x45'` or `'7f 45'`).
    *   `offset` *(integer, optional)*: 0-based byte offset to write the data. Defaults to 0.

### `hexinspect` (Family: `hexedit`)
*   **Description:** Inspects the semantic/structural details of a binary file range using registered syntax highlighters (like ELF or PNG). Returns a markdown list of fields, offsets, sizes, and annotations in the range.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the binary file relative to project root.
    *   `start_offset` *(integer, optional)*: 0-based byte offset to start inspecting. Defaults to 0.
    *   `size` *(integer, optional)*: Number of bytes to inspect. Defaults to 256. Maximum 4096.

### `html_extract_tables` (Family: `html`)
*   **Description:** Parses an HTML file, extracts all tables, and formats them as beautifully aligned markdown tables. Prepends active heading structures (H1, H2, H3) above each table automatically.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the HTML file relative to project root.
    *   `output_path` *(string, optional)*: Optional path relative to project root to write the markdown output file to.

### `html_list_links` (Family: `html`)
*   **Description:** Extracts all hyperlink anchor text and URLs from an HTML document and formats them into an aligned markdown table.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the HTML file relative to project root.

### `html_list_images` (Family: `html`)
*   **Description:** Extracts all image alt texts and source URLs from an HTML document and formats them into an aligned markdown table.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the HTML file relative to project root.

### `html_extract_text` (Family: `html`)
*   **Description:** Extracts structured text from an HTML document as Markdown, keeping lists, headers, code blocks, tables, and links.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the HTML file relative to project root.
    *   `rich` *(boolean, optional)*: If true (default), inline elements (bold/italic) will be preserved in Markdown format. If false, they will be stripped.

### `image_import` (Family: `image`)
*   **Description:** Imports an image from a local file or a web URL into the virtual VFS image database.
*   **Arguments:**
    *   `filename` *(string, optional)*: Path to a local image file relative to the project root.
    *   `URL` *(string, optional)*: HTTP/HTTPS URL of the image to download.
    *   `output` *(string, required)*: The alias name to assign to the imported image (e.g. `logo.png`).

### `image_export` (Family: `image`)
*   **Description:** Exports an image from the virtual image database to a real file in the workspace.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image to export.
    *   `filename` *(string, required)*: The destination path relative to the project root where the file will be saved.

### `image_resize` (Family: `image`)
*   **Description:** Resizes an image to target dimensions or by a scaling ratio. If output is specified, saves the resized image as a new image alias; otherwise, resizes in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image (e.g. `images://by-name/image.png` or `image.png`).
    *   `newX` *(integer, optional)*: Optional new width in pixels.
    *   `newY` *(integer, optional)*: Optional new height in pixels.
    *   `ratio` *(number, optional)*: Optional scaling ratio (e.g. 0.5 to shrink to 50%).
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the resized image as.

### `image_crop` (Family: `image`)
*   **Description:** Crops a rectangular selection from an image. If output is specified, saves the cropped selection as a new image alias; otherwise, crops in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the source image.
    *   `width` *(integer, required)*: Width of the crop selection in pixels.
    *   `height` *(integer, required)*: Height of the crop selection in pixels.
    *   `x` *(integer, required)*: X coordinate offset of the selection.
    *   `y` *(integer, required)*: Y coordinate offset of the selection.
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the cropped image as.

### `image_rotate` (Family: `image`)
*   **Description:** Rotates an image counter-clockwise by specified degrees. If output is specified, saves the rotated image as a new image alias; otherwise, rotates in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image.
    *   `degrees` *(number, required)*: The number of degrees to rotate counter-clockwise.
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the rotated image as.

### `image_mirror` (Family: `image`)
*   **Description:** Mirrors (flips/flops) an image horizontally, vertically, or both. If output is specified, saves the mirrored image as a new image alias; otherwise, mirrors in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image.
    *   `direction` *(string, optional)*: The direction to mirror: `'horizontal'` (flop), `'vertical'` (flip), or `'both'`. Default is `'horizontal'`.
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the mirrored image as.

### `image_grayscale` (Family: `image`)
*   **Description:** Converts an image to grayscale. If output is specified, saves the grayscale image as a new image alias; otherwise, converts in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image.
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the grayscale image as.

### `image_threshold` (Family: `image`)
*   **Description:** Applies standard or adaptive thresholding (binarization) to an image. If output is specified, saves the binarized image as a new image alias; otherwise, binarizes in place.
*   **Arguments:**
    *   `name` *(string, required)*: The name alias or VFS URI of the image.
    *   `level` *(number, optional)*: Optional standard threshold level. If specified, standard binarization thresholding is used. If omitted, local adaptive thresholding is performed.
    *   `windowWidth` *(integer, optional, default: 16)*: Neighborhood window width for adaptive thresholding.
    *   `windowHeight` *(integer, optional, default: 16)*: Neighborhood window height for adaptive thresholding.
    *   `offset` *(number, optional, default: 0.0)*: Local constant subtraction offset for adaptive thresholding.
    *   `output` *(string, optional)*: Optional new alias name or VFS URI to save the binarized image as.

### `image_compose` (Family: `image`)
*   **Description:** Composes (overlays) a small image onto a main destination image at the specified x, y coordinates. If output is specified, saves the composed result as a new image alias; otherwise, modifies the main image in place.
*   **Arguments:**
    *   `main_image` *(string, required)*: The name alias or VFS URI of the destination/main image.
    *   `small_image` *(string, required)*: The name alias or VFS URI of the source/small image to overlay.
    *   `x` *(integer, required)*: X coordinate offset to place the small image on the main image.
    *   `y` *(integer, required)*: Y coordinate offset to place the small image on the main image.
    *   `output` *(string, optional)*: Optional new friendly alias name or VFS URI to save the composed image as.

### `image_getdata` (Family: `image`)
*   **Description:** Retrieves the binary content of a VFS image, returned as a Base64-encoded Data URL entity. Optionally returns an ephemeral thumbnail to keep the payload small.
*   **Arguments:**
    *   `filename` *(string, required)*: The friendly alias name or full VFS URI of the image.
    *   `max_bytes` *(integer, optional, default: 51200)*: Maximum allowed byte size for returned image data.
    *   `thumbnail` *(boolean, optional, default: false)*: If true, returns an ephemeral thumbnail with the largest dimension shrunk to 96px (aspect ratio preserved). This is a pure read: the VFS image is left unchanged and the thumbnail is computed on-the-fly and never persisted.

### `elf_list_sections` (Family: `x86`)
*   **Description:** Lists all section headers of an ELF file, providing their index, name, type, offset, size, and address mapping.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the ELF file relative to project root.

### `elf_list_symbols` (Family: `x86`)
*   **Description:** Lists all symbols in the symbol table of an ELF file, providing their name, offset/value, and size. Allows optional case-insensitive substring or regex filtering via the 'pattern' argument.
*   **Arguments:**
    *   `path` *(string, required)*: The path to the ELF file relative to project root.
    *   `pattern` *(string, optional)*: Optional substring or regex pattern to filter symbol names.

---

## 11. Code Review Tools

### `perform_code_review`
*   **Description:** Spawns code reviewer subagent(s) to inspect a set of files. In asynchronous mode (default) the review runs in the background and reviewer agent IDs are returned immediately; set `async=false` to wait synchronously for reviewer findings. *(Note: Not exposed over the external MCP interface (`expose_in_mcp() == false`) to prevent client timeouts).*
*   **Arguments:**
    *   `files` *(array of strings, required)*: List of file paths relative to the project root to perform code review on.
    *   `instructions` *(string, optional)*: Optional custom review instructions or specific focus areas.
    *   `result_file` *(string, optional)*: Optional file path relative to project root where the final summary report will be written.
    *   `async` *(boolean, optional)*: If true, runs the code review asynchronously in the background. Defaults to `true`.

### `create_code_review_item`
*   **Description:** Creates a new code review finding/item for a specific file and stores it in the project database.
*   **Arguments:**
    *   `summary` *(string, required)*: Brief one-line summary of the issue.
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). File containing the issue.
    *   `line_number` *(integer, optional)*: 1-based line number target. Defaults to 0 if omitted.
    *   `line_content` *(string, optional)*: Exact content of the line. If omitted but line_number is given, it will be auto-resolved from the file.
    *   `severity` *(string, required)*: Severity of the issue (`'nit'`, `'low'`, `'medium'`, `'high'`, `'critical'`).
    *   `description` *(string, required)*: Detailed description of the bug or code quality issue.
    *   `proposed_fix` *(string, required)*: Clear step-by-step description of the proposed solution.

### `update_code_review_item`
*   **Description:** Updates fields (state, severity, description, proposed_fix) of an existing code review item in the database.
*   **Arguments:**
    *   `item_id` *(integer, required)*: The unique ID of the code review item (`id` is accepted as an alias).
    *   `state` *(string, optional)*: The new state (`'invalid'`, `'new'`, `'confirmed'`, `'disputed'`, `'stale'`, `'resolved'`, `'verified-fixed'`).
    *   `severity` *(string, optional)*: The new severity.
    *   `description` *(string, optional)*: Updated description.
    *   `proposed_fix` *(string, optional)*: Updated proposed fix.

### `confirm_code_review_item`
*   **Description:** Confirms the correctness of a code review item (new -> confirmed) or verifies its resolution (resolved -> verified-fixed). Only accessible by the verifier role.
*   **Arguments:**
    *   `item_id` *(integer, required)*: The unique ID of the code review item to confirm/verify (`id` is accepted as an alias).

### `resolve_code_review_item`
*   **Description:** Resolves a code review item (or multiple items in batch) by marking their state as `resolved` and recording the commit hash where the fix was implemented. Only accessible by developer and verifier roles.
*   **Arguments:**
    *   `item_id` *(integer, optional)*: The unique ID of the code review item to resolve (`id` is accepted as an alias).
    *   `item_ids` *(array of integers, optional)*: Array of code review item IDs to resolve together in a single batch (`ids` is accepted as an alias). Either `item_id` or `item_ids` must be provided.
    *   `commit_hash` *(string, required)*: The git commit hash containing the resolution/fix.

### `list_code_review_items`
*   **Description:** Lists all code review items as a compact Markdown table, with optional filters for filename, severity, state, and resolution status.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://file.txt'). Optional file path prefix to filter items.
    *   `severity` *(string, optional)*: Optional severity filter (one of: `nit`, `low`, `medium`, `high`, `critical`). Specifying a level returns all items of that severity or more severe.
    *   `state` *(string, optional)*: Optional state filter (one of: `active` (default), `new`, `confirmed`, `disputed`, `stale`, `resolved`, `verified-fixed`, `all`).
    *   `include_resolved` *(boolean, optional)*: If true, lists resolved/verified items (restricted to verifiers).

### `get_code_review_item`
*   **Description:** Retrieves the full details of a specific code review item by its unique ID. Access to resolved items is restricted to the verifier role.
*   **Arguments:**
    *   `item_id` *(integer, required)*: The unique ID of the code review item (`id` is accepted as an alias).

### `security_review_with_agent`
*   **Description:** Spawns a dedicated security code review subagent (equipped with security scanning tools) to perform an audit of a set of files.
*   **Arguments:**
    *   `files` *(array of strings, required)*: List of file paths relative to the project root to perform security code review on.
    *   `instructions` *(string, optional)*: Optional custom instructions or specific focus areas for the security agent.
    *   `output_path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://findings.md'). Optional file path where the final markdown findings will be written.

---

## 12. Binary Compression Tools

### `data_compress` (Family: `binary`)
*   **Description:** Compresses data into various formats (`zstd`, `gzip`, `zlib`, `deflate`, `xz`, `bzip2`, `lz4`). Supports reading from an input file path / VFS URI or raw data strings. Output can be returned as text, hex, base64, or written directly to a file.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., `tmp://file.bin`) of the file to compress. Mutually exclusive with `input_data`.
    *   `input_data` *(string, optional)*: Raw data string, hex, base64, or data URL to compress. Mutually exclusive with `path`.
    *   `format` *(string, optional)*: Compression format (one of: `zstd`, `gzip`, `zlib`, `deflate`, `xz`, `bzip2`, `lz4`). Defaults to `zstd`.
    *   `output_format` *(string, optional)*: Format to return the output (one of: `hex`, `base64`, `text`). Defaults to `hex`.
    *   `output_path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., `tmp://file.bin`). Optional file path to write output instead of returning it.

### `data_decompress` (Family: `binary`)
*   **Description:** Extracts and decompresses data from various sources (file paths, VFS URIs, data URLs, hex/base64/ascii85 strings). Supports offset and size ranges to extract nested streams. Output can be returned as text, hex, base64, or written directly to a file.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., `tmp://file.bin`) of the file to decompress. Mutually exclusive with `input_data`.
    *   `input_data` *(string, optional)*: Raw data string, hex, base64, or data URL to decompress. Mutually exclusive with `path`.
    *   `format` *(string, optional)*: Compression format (one of: `auto`, `zstd`, `gzip`, `zlib`, `deflate`, `xz`, `bzip2`, `lz4`, `pdflzw`, `lzw`, `pdfrunlength`, `runlength`, `ascii85`, `none`). Defaults to `auto`.
    *   `output_format` *(string, optional)*: Format to return the output (one of: `hex`, `base64`, `text`). Defaults to `text`.
    *   `output_path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., `tmp://out.txt`). Optional file path to write output instead of returning it.
    *   `offset` *(integer, optional)*: Byte offset to start reading from. Defaults to 0.
    *   `size` *(integer, optional)*: Maximum number of bytes to read. Defaults to -1 (read all).

---

## 13. Agent-to-Agent (A2A) Tools

### `a2a_validate_card` (Family: `a2a`)
*   **Description:** Validates an A2A Agent Card JSON file or raw string against the formal A2A Agent Card specification. Returns a structured Markdown validation report.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'tmp://agent.card.json'). Optional path to the A2A card JSON file to validate.
    *   `card_data` *(string, optional)*: Optional raw JSON string of the A2A card to validate directly.

### `a2a_generate_card_with_agent` (Family: `a2a`)
*   **Description:** Spawns the `a2acardgenerator` subagent to convert a human-written subagent `.md` definition file into a formal, validated A2A Agent Card JSON file.
*   **Arguments:**
    *   `path` *(string)*: Relative path under the project workspace or VFS URI (e.g., 'src/plugins/securityagent/securityagent.md') of the agent .md definition file.
    *   `output_path` *(string, optional)*: Relative path under the project workspace or VFS URI (e.g., 'src/plugins/securityagent/securityagent.card.json'). Optional output card path (defaults to sidecar next to .md).

---

## 14. Verilog & Simulation Waveform Tools (Family: `verilog`)

Tools in this family assist in digital ASIC and FPGA hardware engineering, simulation verification, and waveform analysis for IEEE 1364/1800 Value Change Dump (`.vcd`) files.

### `vcd_file_info` (Family: `verilog`)
*   **Description:** Inspects an IEEE 1364/1800 Value Change Dump (VCD) simulation file. Returns timescale, simulation start/end times, detected reference clock with period and tick counts, and a Markdown table of signals filtered by hierarchical scope or name pattern. Signals with 0 transitions throughout the trace are automatically annotated with `**` (dead/stuck-at signal detection). When `stats: true` is passed, expands the table with cycle-accurate `First Toggle (Tick)` and `Toggle Rate` (percentage of clock cycles where posedge-sampled values change). Supports cycle windowing via `start_tick` and `end_tick`.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI of the VCD simulation file (e.g. `'dump.vcd'` or `'tmp://trace.vcd'`).
    *   `clock_signal` *(string, optional)*: Optional signal name to analyze as the reference clock. If omitted, the tool automatically detects the primary clock candidate.
    *   `scope` *(string, optional)*: Optional hierarchical module scope to filter signals (e.g. `'tb_main.uut.cpu8008'`).
    *   `filter` *(string, optional)*: Optional wildcard pattern to filter signal names (e.g. `'*addr*'` or `'*data*'`).
    *   `max_signals` *(integer, optional)*: Maximum number of signals to display in the output table. Defaults to 100.
    *   `stats` *(boolean, optional)*: If true, expands the signal table with 'First Toggle' tick and 'Toggle Rate' columns.
    *   `start_tick` *(integer, optional)*: Optional starting clock tick for toggle statistics windowing (inclusive). Automatically enables stats.
    *   `end_tick` *(integer, optional)*: Optional ending clock tick for toggle statistics windowing (inclusive). Automatically enables stats.

### `vcd_wave` (Family: `verilog`)
*   **Description:** Samples simulation waveform traces synchronously at clock edges (`posedge`, `negedge`, or `both`) and renders a clean Markdown table. Specify `signals` explicitly or pass `instance` (a module instance name/path or RTL module name) to automatically sample all input and output ports of that module (inputs first, then outputs, excluding the reference clock). Formats multi-bit buses into hexadecimal (`0x36`) by default, with `b:` prefix for binary bit-masks and `x:` for hex. Automatically collapses runs of consecutive unchanged idle cycles ($\ge 3$ cycles). When windowing into traces (`start_tick > 0` or `start_time > 0`), prepends a `*(since clock)*` (or `*(since time)*`) provenance row showing the earliest tick each signal held its initial window value (`'now'` for transitions on the current tick, `'init'` for values held since simulation initialization). When leaf/shorthand signal names are queried, appends a resolved hierarchy mapping table. Can export an open-in-GTKWave `.gtkw` save file configured with display radices, open scopes, and time cursors.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI of the VCD simulation file. Auto-detected from project testbenches if omitted.
    *   `instance` *(string, optional)*: Module instance name/path (e.g. `'alu'`, `'cpu8008.alu'`, `'A_reg'`) or RTL module name (e.g. `'alu_mod'`, `'register'`) whose input and output ports should be sampled. If multiple instances of a module exist in the VCD, the first instance is selected and other instances are listed in a note. (`module`, `rtl_module`, `mod`, `inst`, and `scope` accepted as aliases).
    *   `signals` *(array of strings, optional)*: List of signal names or hierarchical paths to sample (e.g. `['rst', 'clk', 'tb_main.uut.opcode', 'b:flags']`). Optional when `instance` is specified; if both are provided, extra signals are appended to the module's I/O ports.
    *   `clock_signal` *(string, optional)*: Optional clock signal to sample on. If omitted, auto-detects the primary clock candidate.
    *   `edge` *(string, optional)*: Clock transition edge to sample on: `'posedge'` (default), `'negedge'`, or `'both'`.
    *   `start_tick` *(integer, optional)*: Starting clock tick index (0-based). Defaults to 0.
    *   `end_tick` *(integer, optional)*: Ending clock tick index.
    *   `start_time` *(integer, optional)*: Optional start time window in VCD timescale units.
    *   `end_time` *(integer, optional)*: Optional end time window in VCD timescale units.
    *   `max_rows` *(integer, optional)*: Maximum number of output table rows to display. Defaults to 50. (`max_ticks` accepted as backwards-compatible alias).
    *   `collapse_idle` *(boolean, optional)*: If true (default), collapses runs of $\ge 3$ identical unchanged clock cycles into summary rows.
    *   `gtkw_output` *(string, optional)*: Optional output file path to write a GTKWave save file (`.gtkw`) with configured signals, display radices, and marker timestamps.

### `vcd_signal_labels` (Family: `verilog`)
*   **Description:** Maps raw simulation signal bit values (hex, decimal, or binary with wildcards) to human-readable symbolic state or opcode names (e.g. `0x06` $\to$ `"LAI"`). By default (`global: true`), persists labels to project-wide `vcd_labels.json` so they apply across all testbenches and VCD files (or `<path>.labels.json` when `global: false`), and automatically renders them in `vcd_wave` output tables and `vcd_search` queries. Supports wildcard signal patterns (e.g. `'*opcode'`) to label matching nets across all hierarchy levels.
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI of the VCD simulation file. If omitted, automatically resolved from the project's testbench.
    *   `signal` *(string, optional)*: Signal name or wildcard pattern (e.g. `'opcode'` or `'*state*'`). Required when registering labels.
    *   `labels` *(object, optional)*: Key-value map of signal values (hex `'0x06'`, decimal `'6'`, or binary with wildcards `'b01???01'`) to string labels (e.g. `'LAI'`). If omitted and clear is false, lists all currently active labels.
    *   `clear` *(boolean, optional)*: If true, clears labels for the specified signal (or all signals if signal is omitted).
    *   `global` *(boolean, optional)*: If true (default), saves labels to project-wide `vcd_labels.json`. Set to false to save only to `<path>.labels.json`.

### `vcd_search` (Family: `verilog`)
*   **Description:** Searches simulation traces for clock cycles matching signal values, registered symbolic labels, or binary wildcard patterns. Aggregates contiguous cycles into tick ranges (`"4-12, 23-59"`), supports multi-signal conditions (logical AND matching across buses and strobes), and provides bidirectional scanning (`forward`, `backward`) with `first` / `last` match shortcuts.
*   **Arguments:**
    *   `path` *(string, required)*: Relative path under the project workspace or VFS URI of the VCD simulation file.
    *   `conditions` *(object, optional)*: Key-value map of signal names to expected values to match simultaneously (logical AND), e.g. `{"valid": "1", "opcode": "0x36"}`.
    *   `signal` *(string, optional)*: Signal name or path for single-signal search.
    *   `value` *(string, optional)*: Value to match against for single-signal search: hex (`'0x36'`), binary with wildcards (`'b01???01'`), or registered label (`'LMA'`).
    *   `clock_signal` *(string, optional)*: Optional clock signal to sample on. If omitted, auto-detects the primary clock candidate.
    *   `edge` *(string, optional)*: Clock transition edge to sample on: `'posedge'` (default), `'negedge'`, or `'both'`.
    *   `direction` *(string, optional)*: Search direction: `'forward'` (default) or `'backward'`.
    *   `limit` *(integer, optional)*: Maximum number of matched intervals to return. Defaults to 10.
    *   `first` *(boolean, optional)*: If true, returns only the first matched interval.
    *   `last` *(boolean, optional)*: If true, returns only the last matched interval.
    *   `start_tick` *(integer, optional)*: Starting clock tick index. Defaults to 0.
    *   `end_tick` *(integer, optional)*: Ending clock tick index.
    *   `start_time` *(integer, optional)*: Optional start time window in VCD timescale units.
    *   `end_time` *(integer, optional)*: Optional end time window in VCD timescale units.

### `vcd_signal_qualifier` (Family: `verilog`)
*   **Description:** Binds data signals to 1-bit strobe or enable qualifiers (e.g. `valid` or active-low `~cs_n`). During simulation cycles where the qualifier is inactive (`0`, `X`, or `Z`), the qualified signal's value is masked to `"-"`. Masked cycles collapse cleanly in `vcd_wave`, are excluded from `vcd_search` matches, and are ignored when evaluating toggle statistics. By default (`global: true`), persists bindings to project-wide `vcd_labels.json` (or `<path>.labels.json` when `global: false`).
*   **Arguments:**
    *   `path` *(string, optional)*: Relative path under the project workspace or VFS URI of the VCD simulation file. If omitted, automatically resolved from the project's testbench.
    *   `signal` *(string, optional)*: Signal name or wildcard pattern to qualify (e.g. `'opcode_data'` or `'uut.*.data'`).
    *   `qualifier` *(string, optional)*: 1-bit qualifier signal name. Prefix with `'~'` or `'!'` for active-low (e.g. `'valid'` or `'~cs_n'`).
    *   `bindings` *(object, optional)*: Batch map of signal names to qualifier names (e.g. `{"wdata": "we", "rdata": "re"}`).
    *   `clear` *(boolean, optional)*: If true, clears qualifiers for the specified signal, or all qualifiers if signal is omitted.
    *   `global` *(boolean, optional)*: If true (default), saves qualifiers to project-wide `vcd_labels.json`. Set to false to save only to `<path>.labels.json`.
### `vcd_compare` (Family: `verilog`)
*   **Description:** Performs cycle-by-cycle differential comparison between two VCD simulation traces (e.g. golden reference vs. candidate bug trace). Identifies the exact clock cycle of first divergence and summarizes differing signal values. Automatically applies registered validity qualifiers symmetrically so inactive bus cycles do not cause false alarms.
*   **Arguments:**
    *   `path_a` *(string, required)*: Relative path under the project workspace or VFS URI of the first VCD file (reference / golden trace).
    *   `path_b` *(string, required)*: Relative path under the project workspace or VFS URI of the second VCD file (candidate / test run trace).
    *   `signals` *(array of strings, optional)*: Optional list of signal names or wildcard patterns (`*`, `?`) to compare. If omitted, compares the intersection of common signals.
    *   `scope` *(string, optional)*: Optional hierarchical scope prefix to filter signals (e.g. `'tb_main.uut'`).
    *   `clock_signal` *(string, optional)*: Optional clock signal to sample on. If omitted, auto-detects from the reference trace.
    *   `edge` *(string, optional)*: Clock transition edge to sample on: `'posedge'` (default), `'negedge'`, or `'both'`.
    *   `start_tick` *(integer, optional)*: Starting clock tick index (default: 0, useful to skip reset sequences).
    *   `end_tick` *(integer, optional)*: Ending clock tick index.
    *   `start_time` *(integer, optional)*: Optional start time window in VCD timescale units.
    *   `end_time` *(integer, optional)*: Optional end time window in VCD timescale units.
    *   `strict` *(boolean, optional)*: If true, fails if signal manifests differ between files. Defaults to false.
    *   `ignore_invalid` *(boolean, optional)*: If true (default), ignores differences on clock cycles where signals are masked as invalid (`'-'`) by registered qualifiers.
    *   `use_qualifiers` *(boolean, optional)*: If true (default), applies signal validity qualifiers symmetrically across both files.

### `vcd_signal_to_code` (Family: `verilog`)
*   **Description:** Traces simulation signal names back to source RTL declarations across module hierarchy levels, driving sequential/combinational cells and ports, and downstream consumer nets. Uses elaborated flattened Yosys JSON netlists to resolve interconnects across module boundaries. Only registered when `yosys` is present in system PATH.
*   **Arguments:**
    *   `signal` *(string, required)*: Simulation signal name or path (e.g. `'tb_main.uut.cpu8008.A_val'` or `'cpu8008.A_val'`).
    *   `netlist` *(string, optional)*: Optional path to a hierarchy-preserving Yosys elaboration netlist JSON (generated via `yosys ... prep -flatten; write_json netlist.json`). If omitted, automatically discovers elaboration netlists in the project workspace.

### `verilog_logic_depth` (Family: `verilog`)
*   **Description:** Analyzes pre-place-and-route structural logic depth ("layers of logic") and standalone module area (LUTs, Flip-Flops, Carry, RAM/DSP) for a Verilog/SystemVerilog module. Evaluates In->Reg, Reg->Out, Reg->Reg, and In->Out timing boundaries, renders the sidecar contract table, traces the top $K$ worst critical combinational paths with cell types, interconnect nets, and source coordinates (`file.sv:line`), and appends a standalone module `Area Summary`. Only registered when `yosys` is present in system PATH.
*   **Arguments:**
    *   `module` *(string, optional)*: Target module name to analyze. If omitted, defaults to `top_module` configured in `turbostar.json`.
    *   `file` *(string, optional)*: Source RTL file containing the module. If omitted, scans synthesizable RTL files under `sv_path` (or auto-detected `sv/`, `rtl/`, `src/`).
    *   `netlist` *(string, optional)*: Pre-synthesized Yosys JSON netlist path. If omitted, triggers on-the-fly synthesis via Yosys.
    *   `target` *(string, optional)*: Synthesis target mode when synthesizing on-the-fly (`"Generic LUT4"`, `"Generic LUT6"`, `"Generic Gates"`, or `"iCE40"`). If omitted, defaults to project `target` (e.g. `"iCE40"`) or `"Generic LUT4"`.
    *   `top_k` *(integer, optional)*: Number of worst-case critical paths to report (default: `3`).
    *   `group_by_sink` *(boolean, optional)*: Whether to group redundant paths converging on the same sink register/output into a single bottleneck entry with compacted source signal ranges (default: `true`).
    *   `collapse` *(boolean, optional)*: Whether to collapse consecutive unlabeled logic hops and demangle noisy signal names into compact stages (default: `true`).
    *   `show_code` *(integer or boolean, optional)*: Number of RTL source code lines to display per hop/endpoint: `1` (default, or `true`) shows a concise 1-line statement snippet inline, `>1` prints a multi-line code block of up to $N$ lines, and `0` (or `false`) disables code snippets (aliases: `code_lines`, `snippet_lines`, `include_code`).

### `verilog_update_timing` (Family: `verilog`)
*   **Description:** Scans a directory or project workspace for Verilog/SystemVerilog modules, synthesizes them using Yosys against the selected target architecture, annotates each module's port declaration lines in-place inside its `.sv`/`.v` source file with vertically aligned `// [timing: ...]` comments (e.g., `// [timing: 0 -> Reg]`, `// [timing: 13 <- Reg]`), and returns a per-module depth and LUT/FF area summary table. Only registered when `yosys` is present in system PATH.
*   **Arguments:**
    *   `path` *(string, optional)*: Directory path to scan for Verilog modules (defaults to `sv_path` from project settings, or auto-detected `sv/`, `rtl/`, `src/`).
    *   `target` *(string, optional)*: Synthesis target mode (`"Generic LUT4"`, `"Generic LUT6"`, `"Generic Gates"`, or `"iCE40"`). Defaults to project target architecture or `"Generic LUT4"`.
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before auto-backgrounding (`0` = immediate background, max `120`; defaults to `30s` TUI / `90s` MCP).
### `verilog_project_map` (Family: `verilog`)
*   **Description:** Maps a Verilog/SystemVerilog project's module instantiation hierarchy, RTL/testbench subdirectories, and testbench coverage in one fast read-only pass (no Yosys/Verilator invocations). Ideal as the first step when exploring a project.
*   **Arguments:**
    *   `module` *(string, optional)*: Root module name to map. Defaults to `top_module` from `turbostar.json` or auto-detected root modules.
    *   `max_depth` *(integer, optional)*: Maximum hierarchy depth to display (default: `16`).
### `verilog_project_settings` (Family: `verilog`)
*   **Description:** Inspects or updates FPGA hardware project configuration (persisted in `turbostar.json` or `project.json`). When called without parameters or with `action='get'`, reports current settings, detected EDA tools (`nextpnr-ice40`, `nextpnr-generic`, `yosys`), discovered `.pcf` pin constraint files, and missing parameter guidance. When called with configuration parameters or `action='set'`, updates and saves the project settings.
*   **Arguments:**
    *   `action` *(string, optional)*: Action to perform: `'get'` (default) or `'set'`.
    *   `target` *(string, optional)*: Target FPGA architecture (e.g. `'ice40'`, `'generic'`, `'ecp5'`).
    *   `device` *(string, optional)*: FPGA device part or flag (e.g. `'hx8k'`, `'lp8k'`, `'--hx8k'`).
    *   `package` *(string, optional)*: FPGA package type or flag (e.g. `'cb132'`, `'sg48'`, `'--package cb132'`).
    *   `top_module` *(string, optional)*: Synthesizable top-level SystemVerilog module name (e.g. `'main'` or `'top'`).
    *   `freq_mhz` *(number, optional)*: Target clock frequency in MHz (e.g. `60.0`).
    *   `pcf_file` *(string, optional)*: Path to physical pin constraint file (`*.pcf`), e.g. `'pcf/cu.pcf'`.
    *   `sv_path` *(string, optional)*: Root directory for synthesizable RTL sources (e.g. `'sv'`, `'rtl'`, `'src'`). Auto-detected if not specified.
    *   `yosys_synth_args` *(string, optional)*: Optional extra synthesis arguments for Yosys (e.g. `'-abc9'`).

### `verilog_pnr_timing` (Family: `verilog`)
*   **Description:** Analyzes physical place-and-route timing (`nextpnr` report), reporting achieved $F_{\max}$ (with adaptive multi-seed median and min-max range when on-demand P&R runs fast enough), clock domain slack, hardware device utilization, and top $K$ distinct critical endpoints decomposed into logic delay vs. routing wire delay with net fanout (sink count) and physical placement distance attribution. Correlates physical cells and nets back to original project-relative SystemVerilog `file:line` anchors and inline RTL statements. Focuses on Reg -> Reg clock-limiting paths by default. Accepts pre-existing reports (`timing.json`) or runs automated on-demand synthesis + P&R using `turbostar.json` settings.
*   **Arguments:**
    *   `timing_report` *(string, optional)*: Optional path to pre-generated nextpnr timing report (e.g. `'synth/timing.json'`). If omitted, runs automated on-demand synthesis and P&R.
    *   `netlist` *(string, optional)*: Optional path to Yosys synthesis netlist JSON (e.g. `'synth/main.json'`) for cell-to-RTL correlation.
    *   `file` *(string, optional)*: Optional RTL source file in the design to anchor on-demand synthesis scan (e.g. `'sv/main.sv'`).
    *   `module` *(string, optional)*: Optional target RTL module name or source file (e.g. `'top'` or `'cpu'`). Defaults to the configured `top_module` in `turbostar.json`; if a submodule is given, runs out-of-context unconstrained PnR for that submodule.
    *   `top_k` *(integer, optional)*: Maximum number of worst critical paths or bottlenecks to display (default: `3`).
    *   `seeds` *(integer, optional)*: Optional number of placement seeds (accepted for compatibility with `verilog_compile`; default: `1`).
    *   `group_by_sink` *(boolean, optional)*: Whether to collapse redundant paths converging on the same bottleneck sink into single entries (default: `true`).
    *   `path_filter` *(string, optional)*: Path category filter: `'reg_to_reg'` to focus exclusively on internal clock-limiting register paths (default), or `'all'` to include async IO pads.
    *   `collapse` *(boolean, optional)*: Whether to collapse noisy multi-hop carry chains and intermediate techmap routing hops into concise stages with logic/routing breakdown, fanout, and physical span (default: `true`).
    *   `verbose` / `show_segments` *(boolean, optional)*: When `true`, prints the full hop-by-hop segment list (cell type, input/output pins, tile coordinates, and intermediate nets) for each critical path in addition to the stage summary (default: `false`; aliases: `segments`, `detailed`, `full_path`).
    *   `show_code` *(integer or boolean, optional)*: Number of RTL source code lines to display per hop/endpoint: `1` (default, or `true`) shows a concise 1-line statement snippet inline, `>1` prints a multi-line code block of up to $N$ lines, and `0` (or `false`) disables code snippets (aliases: `code_lines`, `snippet_lines`, `include_code`).
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before auto-backgrounding (`0` = immediate background, max `120`; defaults to `30s` TUI / `90s` MCP).

### `verilog_simulate` (Family: `verilog`)
*   **Description:** Compiles and runs one or more SystemVerilog/Verilog testbenches together with project RTL using Verilator (`--binary --timing --trace`), supporting module-targeted unit testing (`module`), optional bottom-up submodule testing (`hierarchical`), and test tier filtering (`level`: `'quick'`, `'comprehensive'`, `'extreme'`). Automatically stages relative `$readmemh`/`$readmemb` initialization files, detects `$dumpfile` VCD collisions across testbenches (renaming colliding outputs to `<tb_stem>.vcd` and warning the agent), preserves prior waveforms as `<stem>.previous.vcd` (and `<stem>.lastpass.vcd` on passing runs), automatically compares the new waveform against `.previous.vcd` and `.lastpass.vcd`, warms `vcd_parser_cache`, and returns simulation stdout along with pass/fail summaries and next-step `vcd_file_info`, `vcd_wave`, and `vcd_compare` commands.
*   **Arguments:**
    *   `testbench` *(string, optional)*: Optional path to a specific testbench `.sv`/`.v` file (e.g. `'tb/tb_main.sv'`). If omitted, uses `module` associations or auto-discovers testbenches in `tb/`, `testbench/`, or matching `tb_*.sv` / `*_tb.sv`.
    *   `module` *(string, optional)*: Optional RTL module name or source file path (e.g. `'alu_mod'`, `'alu'`, or `'sv/alu/alu.sv'`). Runs all testbenches associated with this module (configured via `verilog_configure_testbench` or auto-discovered by instantiation).
    *   `hierarchical` *(boolean, optional)*: When `true` and `module` is specified, also runs testbenches for all submodules instantiated transitively by `module`, deduplicated and ordered bottom-up (leaf submodules first, `module` last). Defaults to `false`, unless `module` is configured in `"hierarchical_modules"` in `turbostar.json` via `verilog_configure_testbench(module="...", hierarchical=true)`.
    *   `level` *(string, optional)*: Cumulative test tier filter: `'quick'` runs only quick tests; `'comprehensive'` runs quick + comprehensive tests; `'extreme'` runs quick + comprehensive + extreme tests (default: `'comprehensive'`).
    *   `top_module` *(string, optional)*: Optional top-level testbench module name (e.g. `'tb_main'`). If omitted, automatically extracted from each testbench file.
    *   `timeout_sec` *(integer, optional)*: Maximum wall-clock runtime in seconds per testbench before timing out (default: `30`).
    *   `wait_sec` *(integer, optional)*: Seconds to wait for completion before auto-backgrounding (`0` = immediate background, max `120`; defaults to `30s` TUI / `90s` MCP). Reports live `completed/total` testbench progress via `manage_task`.

### `verilog_configure_testbench` (Family: `verilog`)
*   **Description:** Configures, scans, lists, or removes many-to-many associations between SystemVerilog/Verilog testbenches (e.g. `'tb/tb_alu.sv'`) and the RTL modules they verify (e.g. `'alu_mod'` or `'sv/alu/alu.sv'`), along with a test duration/rigor tier (`'quick'`, `'comprehensive'`, or `'extreme'`) or per-module default `hierarchical` setting persisted in `turbostar.json`. Pass `scan=true` to auto-discover all workspace testbenches, infer their DUT bindings, enable `hierarchical=true` on composite parent modules, and persist the full configuration in one step. Also warns if multiple testbenches share colliding `$dumpfile("...")` VCD paths.
*   **Arguments:**
    *   `testbench` *(string, optional)*: Path to the testbench `.sv`/`.v` file (e.g. `'tb/tb_alu.sv'`). Omit to list all configured and auto-discovered testbenches, when running `scan=true`, or when setting a per-module default `hierarchical` preference.
    *   `modules` *(array of strings or string, optional)*: One or more RTL module names or source file paths tested by this testbench (e.g. `['alu_mod']` or `['sv/alu/alu.sv']`; alias: `module`). If omitted when adding a testbench, modules instantiated by the testbench are auto-detected.
    *   `level` *(string, optional)*: Test tier for filtering in `verilog_simulate`: `'quick'`, `'comprehensive'`, or `'extreme'` (default: `'quick'`).
    *   `hierarchical` *(boolean, optional)*: When provided along with `modules`/`module` (e.g. `verilog_configure_testbench(module='cpu', hierarchical=true)`), configures whether `verilog_simulate(module=...)` defaults to `hierarchical=true` for those module(s) in `turbostar.json`.
    *   `scan` *(boolean, optional)*: When `true`, scans the workspace for all unconfigured testbenches, auto-discovers the RTL modules they instantiate (preferring explicit `dut`/`uut` instances over helper harness modules), enables default `hierarchical=true` on composite parent modules, and saves all bindings to `turbostar.json` (default: `false`; aliases: `auto`, `discover`, `auto_discover`).
    *   `remove` *(boolean, optional)*: When `true`, removes the specified module association(s) from the testbench, or removes the testbench configuration entirely if `modules` is omitted (default: `false`; aliases: `delete`, `clear`).

### `verilog_compile` (Family: `verilog`)
*   **Description:** Compiles and verifies SystemVerilog/Verilog RTL health using Verilator lint (`--lint-only -Wall --Wno-fatal`), Yosys synthesis (`synth_ice40`/`synth_ecp5`/`synth` + `check` + `stat`), and `nextpnr` single-seed place-and-route. Writes the full raw compilation/synthesis/place-and-route log to `output_file` (default: `'tmp://synthesis.log'`) and returns a concise diagnostic summary of errors, lint/synthesis warnings, inferred latches, combinational loops, cell statistics, and device utilization.
*   **Arguments:**
    *   `module` *(string, optional)*: Optional target RTL module name or source file path (e.g. `'main'`, `'alu_mod'`, or `'sv/alu/alu.sv'`; aliases: `file`, `path`, `top_module`, `top`, `rtl_module`). Defaults to `top_module` configured in `turbostar.json`.
    *   `lint_only` *(boolean, optional)*: When `true`, runs Verilator in `--lint-only -Wall` mode for fast syntax, width, and lint checking without running Yosys or `nextpnr` (default: `false`).
    *   `synth_only` *(boolean, optional)*: When `true`, runs Verilator lint and Yosys synthesis (checking for inferred latches, combinational loops, and cell counts) without running `nextpnr` place-and-route (default: `false`).
    *   `output_file` *(string, optional)*: Path or VFS URI where the full raw compiler, synthesis, and place-and-route output log is saved (default: `'tmp://synthesis.log'`; aliases: `log_file`, `log`, `out`).
