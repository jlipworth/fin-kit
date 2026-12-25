import os
import shutil
import subprocess
from pathlib import Path

from conan import ConanFile
from conan.tools.cmake import CMakeToolchain, cmake_layout


def _find_llvm_libcxx_dir():
    """Return the directory holding LLVM's own shared libc++, or None.

    Looks at LLVM_PREFIX, then the compiler named by CXX/CC, then Homebrew or
    Linuxbrew. Homebrew on macOS keeps libc++ in lib/c++; other layouts use lib.
    """
    prefixes = []
    if llvm_prefix := os.environ.get("LLVM_PREFIX"):
        prefixes.append(Path(llvm_prefix))
    else:
        compiler = os.environ.get("CXX") or os.environ.get("CC")
        if compiler:
            if path := shutil.which(compiler):
                # Prefer the path as given: resolving Homebrew's symlink would
                # bake a versioned Cellar path into the rpath. Distro packages
                # need the resolved path (/usr/bin/clang++ -> /usr/lib/llvm-N).
                prefixes += [Path(path).parent.parent, Path(path).resolve().parent.parent]
        elif brew := shutil.which("brew"):
            result = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True)
            if result.returncode == 0:
                prefixes.append(Path(result.stdout.strip()))

    for prefix in prefixes:
        for libdir in (prefix / "lib" / "c++", prefix / "lib"):
            if any((libdir / name).exists() for name in ("libc++.dylib", "libc++.so")):
                return libdir
    return None


class FinkitConan(ConanFile):
    name = "finkit"
    version = "0.2.0"
    settings = "os", "compiler", "build_type", "arch"
    generators = "CMakeDeps"

    def requirements(self):
        # QuantLib is built separately via scripts/build-quantlib.sh and found
        # by CMake at ~/.local/quantlib-llvm. Do not use Homebrew/system
        # QuantLib for fin-kit; it is ABI-incompatible with the LLVM libc++
        # toolchain used here.
        self.requires("libpqxx/7.9.2")
        self.requires("redis-plus-plus/1.3.15")
        self.requires("spdlog/1.17.0")
        # fmt is pulled in by spdlog - don't specify separately to avoid conflicts
        self.requires("tomlplusplus/3.4.0")
        self.requires("eigen/3.4.0")  # Linear algebra (covariance, factor models, Monte Carlo)

    def generate(self):
        tc = CMakeToolchain(self, generator="Ninja")
        # Use LLVM's libc++ instead of system libc++ to avoid ABI issues. These
        # append to, rather than replace, linker flags from profiles and LDFLAGS.
        if llvm_lib := _find_llvm_libcxx_dir():
            flags = [f"-L{llvm_lib}", f"-Wl,-rpath,{llvm_lib}"]
            tc.extra_exelinkflags.extend(flags)
            tc.extra_sharedlinkflags.extend(flags)
        else:
            self.output.warning("LLVM libc++ not found; set LLVM_PREFIX if linking fails")
        tc.generate()

    def layout(self):
        cmake_layout(self)
