# `github_vfs_provider`

## Goals & Constraints
- Implements the `github://` VFS scheme for read-only repository browsing and raw file fetching via `libcurl` (`api.github.com` and `raw.githubusercontent.com`), with an in-memory LRU cache (`file_cache_`, `dir_cache_`, `branch_cache_`).
- Self-registers with `virtual_file_system::register_default_provider_factory("github", ...)` so plugin-enabled binaries (`turbostar`, `turbomcp`, `agentcli`) automatically mount `github://` while standalone static tools (e.g. `turbostar-verilog`) do not link `libcurl` or OpenSSL.

## Lessons Learned
- Keeping `github_vfs_provider` inside `virtual_file_system.cpp` forced `libcurl` and ~25 transitive TLS/HTTP/LDAP/Kerberos libraries onto every binary using `system://` or `file://` VFS. Isolating it in its own translation unit with static factory registration keeps VFS modular and link dependencies minimal.
