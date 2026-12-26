# Development Environment Setup

fin-kit requires **LLVM Clang** with **libc++** for C++20 modules support.
This guide covers the core build toolchain. For Redis/Docker/TimescaleDB
workflows, see [LOCAL_SERVICES.md](LOCAL_SERVICES.md).

> **Critical:** Do not use Homebrew/system QuantLib for fin-kit.
> Build QuantLib from source with `./scripts/build-quantlib.sh` so it lands in
> `~/.local/quantlib-llvm/` and matches the LLVM libc++ toolchain.

## 0. What is required?

### Core build prerequisites

- LLVM Clang 21+ with libc++
- CMake 3.28+
- Ninja
- uv
- Boost headers

### QuantLib

- Must be built from source with `./scripts/build-quantlib.sh`
- Install prefix: `~/.local/quantlib-llvm/`
- The build will fail or be unstable if you use a Homebrew/system QuantLib build

### Local services for streaming/dashboard/data workflows

- Redis via Docker Compose
- Docker Desktop with WSL integration enabled if you are on WSL2
- TimescaleDB credentials for data-backed workflows

See [LOCAL_SERVICES.md](LOCAL_SERVICES.md) for the exact commands and checks.

## 1. Prerequisites

### macOS

```bash
# Install Homebrew packages
brew install llvm boost cmake ninja

# Install uv (Python package manager)
curl -LsSf https://astral.sh/uv/install.sh | sh
```

### Linux (Debian/Ubuntu with Linuxbrew)

```bash
# Install Linuxbrew if not already installed
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

# Add to PATH (add to ~/.bashrc or ~/.zshrc)
eval "$(/home/linuxbrew/.linuxbrew/bin/brew shellenv)"

# Install packages
brew install llvm boost cmake ninja

# Install uv
curl -LsSf https://astral.sh/uv/install.sh | sh
```

## 2. Setup Steps

### 2.1 Python Environment and Pre-commit Hooks

```bash
cd fin-kit
uv sync
uv run pre-commit install
```

This installs Python dependencies and sets up git hooks for linting/formatting.
The repo invokes Conan through `uv run conan`; you do not need to manage a
separate Python environment for it.

### 2.2 Build QuantLib from Source

**Why?** System/Homebrew QuantLib packages link against the system's default
libc++, which is ABI-incompatible with LLVM's libc++. Mixing them causes runtime
crashes.

If you already have a Homebrew QuantLib installed, keep it out of the way and
use the source build below instead.

```bash
./scripts/build-quantlib.sh
```

On macOS with the macOS 27 SDK and LLVM 22, the build stops with `use of undeclared identifier
'DBL_MIN'`. Build against the previous SDK instead:

```bash
SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk ./scripts/build-quantlib.sh
```

This builds QuantLib 1.40 with LLVM's toolchain and installs to `~/.local/quantlib-llvm/`.

**Environment variables:**
- `QUANTLIB_VERSION` - QuantLib version (default: 1.40)
- `INSTALL_PREFIX` - Installation directory (default: `~/.local/quantlib-llvm`)
- `LLVM_PREFIX` - LLVM installation path (auto-detected)
- `JOBS` - Parallel build jobs (auto-detected)

### 2.3 Install Conan Dependencies

Create a default Conan profile (first time only):
```bash
uv run conan profile detect
```

Install dependencies with LLVM Clang:

**macOS:**
```bash
CC=/opt/homebrew/opt/llvm/bin/clang \
CXX=/opt/homebrew/opt/llvm/bin/clang++ \
LDFLAGS="-L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++" \
uv run conan install . --build=missing -of=build \
  -s:a compiler=clang -s:a compiler.version=21 -s:a compiler.cppstd=20 -s:a compiler.libcxx=libc++
```

**Linux:**
```bash
LLVM_PREFIX=/home/linuxbrew/.linuxbrew/opt/llvm \
CC="${LLVM_PREFIX}/bin/clang" \
CXX="${LLVM_PREFIX}/bin/clang++" \
LDFLAGS="-L${LLVM_PREFIX}/lib -Wl,-rpath,${LLVM_PREFIX}/lib" \
uv run conan install . --build=missing -of=build \
  -s:a compiler=clang -s:a compiler.version=21 -s:a compiler.cppstd=20 -s:a compiler.libcxx=libc++
```

`-s:a` applies the settings to Conan's build profile as well. The detected profile may name a
newer compiler than the locked Conan version accepts, such as LLVM 22 or Apple clang 21.

This builds libpqxx, spdlog, and fmt from source (no pre-built binaries exist for this toolchain).

### 2.4 Configure CMake

**macOS:**
```bash
CC=/opt/homebrew/opt/llvm/bin/clang \
CXX=/opt/homebrew/opt/llvm/bin/clang++ \
cmake -S . -B build/build/Release -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=build/build/Release/generators/conan_toolchain.cmake \
  -DCMAKE_BUILD_TYPE=Release
```

**Linux:**
```bash
CC=/home/linuxbrew/.linuxbrew/opt/llvm/bin/clang \
CXX=/home/linuxbrew/.linuxbrew/opt/llvm/bin/clang++ \
cmake -S . -B build/build/Release -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=build/build/Release/generators/conan_toolchain.cmake \
  -DCMAKE_BUILD_TYPE=Release
```

`uv run conan install ... -of=build` generates the Conan toolchain under
`build/build/Release/generators/`. These explicit `cmake -S/-B` commands work
in a fresh clone and do not depend on any local, ignored preset files.

### 2.5 Build

```bash
cmake --build build/build/Release
```

### 2.6 Run Tests

```bash
ctest --test-dir build/build/Release --output-on-failure
```

Tests that need Redis or TimescaleDB are skipped unless you name a server. Use
throwaway ones: the tests create tables, change Redis settings and consume every
stream. Do not run the two suites against the same Redis at the same time.

```bash
docker run -d --name finkit-test-redis -p 127.0.0.1:16379:6379 redis:7-alpine
docker run -d --name finkit-test-tsdb -p 127.0.0.1:15432:5432 \
  -e POSTGRES_USER=finkit -e POSTGRES_PASSWORD=finkit timescale/timescaledb:2.32.3-pg17

export FINKIT_TEST_REDIS_URL=redis://127.0.0.1:16379

# C++: DataStoreTest and StreamRedisTest
TSDB_HOST=127.0.0.1 TSDB_PORT=15432 TSDB_USER=finkit TSDB_PASSWORD=finkit \
  ctest --test-dir build/build/Release --output-on-failure

# Web server, including Redis → database → history
cd web/server && bun install
FINKIT_TEST_TSDB_URL=postgres://finkit:finkit@127.0.0.1:15432/finkit bun test

docker rm -f -v finkit-test-redis finkit-test-tsdb
```

### 2.7 Run the Dashboard (optional)

Needs Docker and [Bun](https://bun.sh). Run each of these in its own terminal, from the
repository root:

```bash
docker compose up -d                                         # Redis
(cd web/server && bun install && bun run start)              # Web server, port 3000
(cd web/dashboard && bun install && bun run dev)             # http://localhost:5173
(cd adapters/mock && uv run publish_mock_data.py)            # Simulated prices
./build/build/Release/services/finkit-stream/finkit-stream   # Calculations (optional)
```

Install `web/server` first: the dashboard uses its types. The web server saves and serves history
only if `TSDB_HOST` (or `POSTGRES_HOST`) is set (see [TimescaleDB connection](#timescaledb-connection)). Bun reads
`.env` from `web/server`, not from the repository root, so set `WEB_HOST`, `WEB_PORT`, `REDIS_*`
and `TSDB_*` there or in the shell. The dashboard's development server also takes `WEB_PORT` from
there; if you set it in the shell, set it for both. The charts load up to 2,000 rows of history,
so after a longer interruption only the most recent rows are filled in.

## Dependencies

| Dependency | Source | Notes |
|------------|--------|-------|
| Python 3.13+ | System/uv | uv manages Python automatically |
| uv | curl install | Python package manager |
| LLVM Clang 21+ | Homebrew/Linuxbrew | Required for C++20 modules |
| Boost | Homebrew/Linuxbrew | Headers required by QuantLib |
| CMake | Homebrew/Linuxbrew | |
| Bun | [bun.sh](https://bun.sh) | Web server and dashboard only |
| Ninja | Homebrew/Linuxbrew | Required for C++20 module scanning |
| QuantLib 1.40 | Built from source | Must use LLVM libc++ |
| libpqxx | Conan (built) | PostgreSQL/TimescaleDB client |
| redis-plus-plus | Conan (built) | Redis client (streaming) |
| spdlog | Conan (built) | Logging (fmt is transitive) |
| tomlplusplus | Conan (header-only) | TOML parsing |
| eigen | Conan (header-only) | Linear algebra |

## Troubleshooting

### Linker errors with libc++

If you see errors like `cannot find -lc++`, ensure:
1. LLVM is installed: `brew install llvm`
2. You're using the correct library path in LDFLAGS
3. On Linux, the path is `/home/linuxbrew/.linuxbrew/opt/llvm/lib` (not `lib/c++`)

### ABI/runtime crashes

If the build succeeds but crashes at runtime, you likely have mixed libc++ versions. Verify QuantLib linkage:

**macOS:**
```bash
otool -L ~/.local/quantlib-llvm/lib/libQuantLib.dylib | grep libc++
```

**Linux:**
```bash
ldd ~/.local/quantlib-llvm/lib/libQuantLib.so | grep libc++
```

Both should show LLVM's libc++, not the system one.

### Conan cache issues

To rebuild a specific package:
```bash
uv run conan install . --build=libpqxx -of=build ...
```

To clear the cache:
```bash
rm -rf ~/.conan2/p/
```

### TimescaleDB connection

fin-kit connects to TimescaleDB for data storage. Set credentials via environment
variables:

```bash
# Via Infisical (recommended)
infisical run --env=dev --path="/kubernetes/infrastructure/timescaledb" -- \
  cmake --build build/build/Release

# Or set manually
export TSDB_HOST=localhost
export TSDB_PORT=5432
export TSDB_DATABASE=finkit
export TSDB_USER=finkit
export TSDB_PASSWORD=secret
```

The database defaults to `finkit`. The web server used to default to
`timeseries`: if you ran it without `TSDB_DATABASE` or `POSTGRES_DB`, set
`TSDB_DATABASE=timeseries` to keep using that database.

Alternatively, configure in `~/.config/finkit/config.toml`:
```toml
[database]
host = "localhost"
port = 5432
database = "finkit"
user = "finkit"
password = "secret"
```

For Redis, Docker Desktop, and WSL-specific local service setup, see
[LOCAL_SERVICES.md](LOCAL_SERVICES.md).

### Network access

Neither Redis nor the web server has a login, so by default both accept
connections from this machine only (`127.0.0.1`). Two variables change that:

| Variable | Used by | Effect |
|----------|---------|--------|
| `REDIS_BIND_ADDRESS` | `docker compose` | Address on which Redis is published |
| `WEB_HOST` | `web/server` | Address on which the dashboard server listens |

Set them to one of this machine's addresses to accept connections on that network
only, or to `0.0.0.0` for all networks. Anyone who can connect can then read and
change all data in Redis, or read all data from the web server, so only do this on
a network you trust. Docker publishes ports past most host firewalls, `ufw`
included. The dashboard's development server looks for `web/server` on
`127.0.0.1`, which `0.0.0.0` includes but a single other address does not.

**If the LSEG adapter, or any other publisher, runs on another machine** (for
example a Windows PC with LSEG Workspace), it can no longer connect until you let
it in. With this machine at `192.168.1.10`:

```bash
# On this machine. With 0.0.0.0, local services can still use localhost.
REDIS_BIND_ADDRESS=0.0.0.0 docker compose up -d

# On the adapter's machine
uv run ingest.py --redis-host 192.168.1.10
```

Put `REDIS_BIND_ADDRESS` in `.env` to make it permanent. Safer on an untrusted
network is to leave the default and use an SSH tunnel from the adapter's machine:
`ssh -N -L 6379:127.0.0.1:6379 user@192.168.1.10`.
