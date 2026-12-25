FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive
ENV QUANTLIB_VERSION=1.40
ENV LLVM_VERSION=21
ENV INSTALL_PREFIX=/usr/local

# Copy and run build script
COPY ci/build-deps.sh /tmp/build-deps.sh
RUN chmod +x /tmp/build-deps.sh && /tmp/build-deps.sh && rm /tmp/build-deps.sh

# Toolchain used by Conan and CMake (LLVM_PREFIX is read by conanfile.py)
ENV CC=clang
ENV CXX=clang++
ENV LLVM_PREFIX=/usr/lib/llvm-${LLVM_VERSION}

# Install uv (Python deps installed at runtime via uv sync)
RUN curl -LsSf https://astral.sh/uv/install.sh | sh
ENV PATH="/root/.local/bin:$PATH"

# Bake in Python so the .venv created by one CI step stays valid in the next
RUN uv python install 3.13

# Library paths
ENV LD_LIBRARY_PATH="${INSTALL_PREFIX}/lib"
ENV PKG_CONFIG_PATH="${INSTALL_PREFIX}/lib/pkgconfig"

WORKDIR /workspace
