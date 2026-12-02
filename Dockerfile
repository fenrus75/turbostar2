# ==============================================================================
# Turbostar MCP Server Dockerfile (Glama.ai / OCI compatible)
#
# Multi-stage Debian Trixie (GCC 14 / C++23) build producing a lean runtime
# image containing both `turbostar-verilog` (Verilog/SystemVerilog/FPGA MCP)
# and `turbomcp` (full 60+ tool C/C++ systems MCP server).
#
# Build locally with Podman or Docker:
#   podman build -t turbostar-mcp .
#
# Run Verilog/FPGA MCP server (default):
#   podman run -i --rm -v "$PWD:/workspace" turbostar-mcp
#
# Run full C/C++ Systems MCP server:
#   podman run -i --rm -v "$PWD:/workspace" --entrypoint turbomcp turbostar-mcp --project-dir /workspace
# ==============================================================================

# ------------------------------------------------------------------------------
# Stage 1: Build Turbostar & turbostar-verilog from source
# ------------------------------------------------------------------------------
FROM debian:trixie-slim AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    g++ \
    gcc \
    git \
    lld \
    meson \
    ninja-build \
    pkg-config \
    python3 \
    libbz2-dev \
    libcpp-httplib-dev \
    libctre-dev \
    libcurl4-openssl-dev \
    libdtl-dev \
    liblz4-dev \
    liblzma-dev \
    libmagic-dev \
    libncurses-dev \
    libpcre2-dev \
    libsqlite3-dev \
    libssl-dev \
    libunwind-dev \
    libyaml-cpp-dev \
    libzstd-dev \
    nlohmann-json3-dev \
    zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY meson.build meson_options.txt ./
COPY agents ./agents
COPY include ./include
COPY scripts ./scripts
COPY src ./src
COPY subprojects ./subprojects
COPY system ./system
COPY templates ./templates
COPY docs/systemverilog-agents.md ./docs/systemverilog-agents.md

RUN meson setup build \
      --prefix=/usr/local \
      --buildtype=release \
      -Denable-tests=false \
  && ninja -C build \
  && DESTDIR=/staging meson install -C build

# ------------------------------------------------------------------------------
# Stage 2: Runtime image (MCP server + open-source EDA toolchain)
# ------------------------------------------------------------------------------
FROM debian:trixie-slim AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    g++ \
    git \
    make \
    libbz2-1.0 \
    libcurl4 \
    liblz4-1 \
    liblzma5 \
    libmagic1 \
    libncursesw6 \
    libpcre2-8-0 \
    libsqlite3-0 \
    libssl3 \
    libunwind8 \
    libyaml-cpp0.8 \
    libzstd1 \
    zlib1g \
    # Open-source Verilog / FPGA EDA toolchain (optional: add OSS CAD Suite for sby/slang)
    verilator \
    yosys \
    nextpnr-ice40 \
    fpga-icestorm \
    z3 \
  && rm -rf /var/lib/apt/lists/*

COPY --from=builder /staging/usr/local /usr/local
RUN ldconfig

WORKDIR /workspace

# Default entrypoint runs the focused Verilog/SystemVerilog/FPGA MCP server over stdio.
# Override with `--entrypoint turbomcp` for the full 60+ tool C/C++ systems MCP server.
ENTRYPOINT ["turbostar-verilog", "mcp"]
