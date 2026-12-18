# Build and test

Use the [build dependencies for your platform](../README.md#install) and run
the commands from the repository root.

## Linux

The integration tests also need `dbus-daemon` and `busctl`. Install
`python3-dbusmock` so `python3` can import it.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
(cd build && ctest --output-on-failure)
```

Unit tests run with `DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent`. They
check the lifecycle, allocation errors, page protections, fork behavior and
concurrent use. The wipe test examines the mapping just before `munmap`.
The [integration runner](../scripts/run_with_mock_logind.sh) starts a private
bus and mock logind. It exercises inhibitor ordering, repeated cycles, clock
checks, refused and overlapping holds, owner changes, bus loss and shutdown
during callbacks. Run either group with `ctest -L unit` or `ctest -L integration`
inside the build directory. The `unit` label includes the
[session-lock example](../examples/session_lock.c), which CTest checks by exit status.

## Windows

For a native MinGW build, install [MSYS2](https://www.msys2.org) and its UCRT64
toolchain, then use the MSYS2 UCRT64 shell or put its `bin` directory on `PATH`
in PowerShell.

```sh
pacman -S --needed git mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
```

```text
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

64-bit MinGW runs the static and DLL unit tests (`test_unit_windows` and
`test_unit_windows_shared`), the PowrProf wrapper test (`test_power_windows`)
and the example (`example_session_lock`).

For MSVC, use the Visual Studio 2022 x64 generator.

```text
cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-msvc --config Release
ctest --test-dir build-msvc -C Release --output-on-failure
```

MSVC runs the static and DLL unit tests and the example. `test_power_windows`
requires GNU ld's `--wrap` option.

## Code style

C sources follow the [Google C++ style guide](https://google.github.io/styleguide/cppguide.html)
where it applies to C, as configured in [.clang-format](../.clang-format).
Format changed files before committing:

```sh
clang-format -i $(git ls-files '*.c' '*.h')
```

Names keep the existing C conventions (`korsak_` functions, `KORSAK_`
constants and `snake_case` internals) so the public API stays stable.

## Build options

| CMake setting | Effect |
| --- | --- |
| `KORSAK_BUILD_TESTS` | On by default at the top level. Builds the tests and registers them, and the examples, with CTest. |
| `KORSAK_BUILD_EXAMPLES` | On by default at the top level. Builds `examples/`. Set it and `KORSAK_BUILD_TESTS` to `OFF` for a library-only build. |
| `KORSAK_BUILD_SHARED`, `KORSAK_BUILD_STATIC` | Both default to on. Enable at least one. Tests that wrap library internals require the static target. |
| `KORSAK_INSTALL` | Defaults to on only at the top level. Sanitizer builds cannot be installed. |
| `KORSAK_SANITIZER` | Linux only. Empty by default. Set to `address` for ASan plus UBSan or `thread` for TSan. |

With `add_subdirectory`, tests, examples and installation default to off.
The targets are `korsak_static` and `korsak_shared`. Installed consumers use
`find_package(korsak CONFIG REQUIRED)` and `korsak::korsak_static` or
`korsak::korsak_shared`. In either setup, `korsak::korsak` selects the static
library when available and the shared one otherwise. The Windows
shared target sets `KORSAK_SHARED` for DLL consumers. For an installed Linux
library, use `pkg-config --cflags --libs korsak` with its `pkgconfig` directory
on `PKG_CONFIG_PATH`.

## Linux verification

The verification script requires CMake 3.20 or later and Python 3.

```sh
KORSAK_JOBS=2 scripts/check.sh
```

The [check script](../scripts/check.sh) runs GCC and Clang release builds with
`-Werror`, ASan/UBSan, TSan, Valgrind on the unit tests and cppcheck on `src/`.
It verifies zeroization with `-O3 -flto` for both `explicit_bzero` and the fallback.
It recreates its build directories under `build-check/`. Override the parent
directory with `KORSAK_CHECK_BUILD_DIR`.

## Windows cross-build

On Linux, use the x86-64 MinGW toolchain. With Wine installed at configure time,
CTest can run the static and DLL unit tests and the PowrProf wrapper tests.

```sh
cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw64.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-win -j2
(cd build-win && ctest --output-on-failure)
```

For suspend and hibernation tests, use an OS guest or physical hardware. See the
[Linux power tests](LINUX_TESTING.md) and
[Windows power tests](WINDOWS_TESTING.md).
