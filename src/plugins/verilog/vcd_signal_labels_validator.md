# `vcd_signal_labels_validator`

## Goals & Constraints
- Validates arguments for the `vcd_signal_labels` tool (`list`, `set`, `delete`, `auto_detect` actions on per-VCD label sidecars).
- Enforces argument-aware purity (`is_pure(args)`): only `action == "list"` is pure; mutating actions (`set`, `delete`, `auto_detect`) are impure and require `access_type::write` validation on the target VCD/sidecar path via `ctx.fs_security`.
- Belongs to the `"verilog"` tool family.

## Lessons Learned
- Never return unconditional `true` from `is_pure()` on multi-action tools that combine read (`list`) and write (`set`/`delete`/`auto_detect`) operations; always override `is_pure(const nlohmann::json &args)` so read-only agents cannot mutate sidecar files on disk.
