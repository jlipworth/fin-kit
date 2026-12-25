#!/usr/bin/env bash
set -euo pipefail

# Build dependencies for fin-kit CI on Debian bookworm
# Usage: [QUANTLIB_VERSION=1.40] [LLVM_VERSION=21] [CMAKE_VERSION=3.31.10] ./build-deps.sh

QUANTLIB_VERSION="${QUANTLIB_VERSION:-1.40}"
# Keep in step with the minimum documented in docs/SETUP.md (LLVM Clang 21+) and
# with compiler.version in ci/.woodpecker.yml.
LLVM_VERSION="${LLVM_VERSION:-21}"
# C++20 modules need CMake 3.28+; Debian bookworm ships 3.25.
CMAKE_VERSION="${CMAKE_VERSION:-3.31.10}"
BOOST_VERSION="${BOOST_VERSION:-1.83}"
INSTALL_PREFIX="${INSTALL_PREFIX:-/usr/local}"
JOBS="${JOBS:-$(nproc)}"

echo "=== Building fin-kit CI dependencies ==="
echo "QuantLib: ${QUANTLIB_VERSION}"
echo "Boost: ${BOOST_VERSION}"
echo "LLVM: ${LLVM_VERSION}"
echo "CMake: ${CMAKE_VERSION}"
echo "Install prefix: ${INSTALL_PREFIX}"
echo "Parallel jobs: ${JOBS}"

# Install system packages
# Boost comes from backports: QuantLib needs 1.75+ and bookworm defaults to 1.74,
# while its packaged 1.81 uses std::unary_function, which libc++ omits in C++20.
echo "deb http://deb.debian.org/debian bookworm-backports main" > /etc/apt/sources.list.d/backports.list
apt-get update
apt-get install -y --no-install-recommends \
    build-essential \
    ninja-build \
    python3 \
    python3-pip \
    python3-venv \
    git \
    curl \
    wget \
    pkg-config \
    ca-certificates \
    "libboost${BOOST_VERSION}-dev" \
    uuid-dev

# Install CMake from the official release (Kitware's apt repo only covers Ubuntu)
CMAKE_DIST="cmake-${CMAKE_VERSION}-linux-$(uname -m)"
CMAKE_URL="https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}"
cd /tmp
wget -q "${CMAKE_URL}/${CMAKE_DIST}.tar.gz" "${CMAKE_URL}/cmake-${CMAKE_VERSION}-SHA-256.txt"
grep " ${CMAKE_DIST}.tar.gz\$" "cmake-${CMAKE_VERSION}-SHA-256.txt" | sha256sum --check --strict -
tar xzf "${CMAKE_DIST}.tar.gz" --strip-components=1 -C /usr/local
rm -f "${CMAKE_DIST}.tar.gz" "cmake-${CMAKE_VERSION}-SHA-256.txt"
hash -r

# Install LLVM/Clang for C++20 modules support
# GCC's module support differs from Clang - use Clang for consistency with local dev
# clang-tools provides clang-scan-deps, which CMake needs for module scanning.
wget -qO- https://apt.llvm.org/llvm-snapshot.gpg.key | tee /etc/apt/trusted.gpg.d/apt.llvm.org.asc > /dev/null
echo "deb http://apt.llvm.org/bookworm/ llvm-toolchain-bookworm-${LLVM_VERSION} main" > /etc/apt/sources.list.d/llvm.list
apt-get update
apt-get install -y --no-install-recommends \
    "clang-${LLVM_VERSION}" \
    "clang-tools-${LLVM_VERSION}" \
    "libc++-${LLVM_VERSION}-dev" \
    "libc++abi-${LLVM_VERSION}-dev" \
    "lld-${LLVM_VERSION}"

# Set up alternatives for clang
update-alternatives --install /usr/bin/clang clang "/usr/bin/clang-${LLVM_VERSION}" 100
update-alternatives --install /usr/bin/clang++ clang++ "/usr/bin/clang++-${LLVM_VERSION}" 100
update-alternatives --install /usr/bin/clang-scan-deps clang-scan-deps "/usr/bin/clang-scan-deps-${LLVM_VERSION}" 100
update-alternatives --install /usr/bin/cc cc "/usr/bin/clang-${LLVM_VERSION}" 100
update-alternatives --install /usr/bin/c++ c++ "/usr/bin/clang++-${LLVM_VERSION}" 100

# Build QuantLib from source
# Note: Using 1.40 to match local dev (scripts/build-quantlib.sh); our code uses the 1.40 Bond::Price API
cd /tmp
wget -q "https://github.com/lballabio/QuantLib/releases/download/v${QUANTLIB_VERSION}/QuantLib-${QUANTLIB_VERSION}.tar.gz"
tar xzf "QuantLib-${QUANTLIB_VERSION}.tar.gz"
cd "QuantLib-${QUANTLIB_VERSION}"

# -stdlib=libc++ is required: fin-kit and its Conan packages use libc++, whose
# ABI is incompatible with Debian's default libstdc++. The release tarball ships
# its own build/ directory, so use a distinct name.
CC=clang CXX=clang++ cmake -S . -B build-ci \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}" \
    -DCMAKE_CXX_STANDARD=20 \
    -DCMAKE_CXX_FLAGS="-stdlib=libc++" \
    -DQL_BUILD_EXAMPLES=OFF \
    -DQL_BUILD_TEST_SUITE=OFF \
    -DQL_BUILD_BENCHMARK=OFF

cmake --build build-ci -j "${JOBS}"
cmake --install build-ci
ldconfig

# Clean up build artifacts
cd /tmp && rm -rf "QuantLib-${QUANTLIB_VERSION}" "QuantLib-${QUANTLIB_VERSION}.tar.gz"

# Verify installation
echo "=== Verifying installation ==="
cmake --version
clang++ --version
clang-scan-deps --version
if ! ldd "${INSTALL_PREFIX}/lib/libQuantLib.so" | grep "libc++"; then
    echo "Error: QuantLib is not linked against libc++"
    exit 1
fi

echo "=== Done ==="
