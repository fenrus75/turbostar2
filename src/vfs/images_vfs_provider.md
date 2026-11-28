# `images_vfs_provider`

## Goals & Constraints
- Implements the `images://` VFS scheme backed by `images::image_manager` for content-addressed image ingestion, lookup, and streaming writes.
- Self-registers with `virtual_file_system::register_default_provider_factory("images", ...)` so full `turbostar`/`turbomcp` binaries mount `images://` automatically while standalone static tools (e.g. `turbostar-verilog`) do not pull in `image_manager` or `libcrypto`.

## Lessons Learned
- Decoupling `images_vfs_provider` from `virtual_file_system.cpp` removes the transitive `EVP_sha256` (`libcrypto`) dependency from non-image CLI/MCP binaries.
