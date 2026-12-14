# verilog_area_info_validator

## Goals & Design Intent
- Validates arguments and enforces sandbox read-access checks for the `verilog_area_info` tool.
- Marked statically pure (`is_pure() == true`) so read-only analysis subagents can inspect FPGA area breakdowns safely.

## Lessons Learned
- Accepting common parameter aliases (`top_module`, `rtl_module`, `top`, `top_k`) reduces LLM tool-call validation retries.
