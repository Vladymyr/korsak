# libkorsak

[![License: MIT](https://img.shields.io/github/license/Vladymyr/korsak)](LICENSE)
![C11](https://img.shields.io/badge/C-11-blue)
![Platforms: Linux | Windows](https://img.shields.io/badge/platforms-Linux%20%7C%20Windows-lightgrey)

libkorsak is a C11 library for keeping secrets in locked memory on Linux and Windows.
It wipes allocations on free and shutdown. Before suspend or hibernation, Korsak asks
the application to pause access so it can wipe the same pages in place. Locking keeps
pages out of swap. Keeping a secret out of a hibernation image also requires a wipe
that finishes before sleep. [Security guarantee](docs/DESIGN.md#security-guarantee)

## Install

Build from the repository root with a C11 compiler and CMake 3.16 or later.
Korsak has no macOS backend.

On Linux, install pthreads, pkg-config and development headers for libsystemd 246 or later
(`libsystemd-dev` on Ubuntu).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix "$HOME/.local"
```

Windows 10 or later and Windows Server 2016 or later build natively with
MinGW-w64 GCC from MSYS2 UCRT64, or with MSVC from Visual Studio 2022 and CMake
3.21 or later. At run time, Korsak loads `PowrProf.dll` from System32. For
MinGW, in the MSYS2 UCRT64 shell:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix install-mingw
```

For MSVC, in the x64 Native Tools Command Prompt for Visual Studio 2022:

```cmd
cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-msvc --config Release
cmake --install build-msvc --config Release --prefix install-msvc
```

Install each toolchain and each build configuration to its own prefix. Their
file names overlap, so a second install overwrites the first. Link an MSVC
application with the Korsak configuration that matches its own.

The install contains `include/korsak.h`, these libraries, and `korsak.pc` in
the library directory's `pkgconfig` subdirectory. On Windows the DLL goes to
`bin/`. On MSVC, `korsak.pc` selects the static library when built and the import
library otherwise.

| Toolchain | Static library | Shared library | Import library |
| --- | --- | --- | --- |
| Linux | `libkorsak.a` | `libkorsak.so.1` | none |
| MinGW | `libkorsak.a` | `korsak.dll` | `libkorsak.dll.a` |
| MSVC | `korsak.lib` | `korsak.dll` | `korsak_import.lib` |

Version 1.1.1 introduced the versioned Linux soname (`libkorsak.so.1`).
From 1.1.1 onward, an ABI change bumps the major version and the Linux
soname. Rebuild programs built against 1.0.x because `korsak_config` changed
in 1.1. Windows DLLs carry no soname, so rebuild after a major upgrade.

## Use

With CMake, set `CMAKE_PREFIX_PATH` to the install prefix.

```cmake
find_package(korsak 1.2 CONFIG REQUIRED)
target_link_libraries(app PRIVATE korsak::korsak)
```

`korsak::korsak` prefers the static library. To choose one, link
`korsak::korsak_static` or `korsak::korsak_shared`.

With pkg-config, add the `pkgconfig` directory to `PKG_CONFIG_PATH`.

```sh
cc app.c $(pkg-config --cflags --libs korsak) -o app
```

GCC and Clang select the shared library when both are installed. Put
`korsak.dll` in the directory of the executable. On Linux, if the prefix is not
in the loader's search path, set `LD_LIBRARY_PATH` or an rpath.

Define `KORSAK_SHARED` when compiling against the Windows DLL. The shared CMake
target and the `korsak.pc` of a shared-only install define it.

Give each loaded copy of Korsak one owner, which initializes it, sends events and
shuts it down. If `korsak_init()` fails, do not call `korsak_shutdown()`, because
another component can own the instance. A library should let its host own Korsak.

On Linux, fork or daemonize before `korsak_init()`. In a child of an initialized
process, managed buffers read as zeros and must not be used as keys.

`korsak_init()` can succeed without power notifications, for example in a
container that blocks the system bus. Korsak then wipes before sleep only if the
application sends the event. To make init fail instead, set `required_caps` to
`KORSAK_CAP_POWER_EVENTS`. On Linux, add `KORSAK_CAP_SUSPEND_DELAY` to require
the suspend delay too. Init also succeeds when the OS denies memory locking, but
allocations fail until the OS allows it. Add `KORSAK_CAP_LOCK`, and
`KORSAK_CAP_NODUMP` on Linux, to detect that at init.

Init checks `required_caps` only once. On Linux, check the two power bits with
`korsak_capabilities()` again before you restore secrets. The two memory bits
keep their values from init. Do not call `munlockall()` while managed memory
exists, because it also unlocks that memory.

`KORSAK_CAP_POWER_EVENTS` does not promise an event for every sleep. In a Linux
container or VM with its own logind, Korsak does not see the sleep of the host.
On Windows, a service in session 0 gets no event when Modern Standby starts.

On Windows, call `korsak_shutdown()` before `main` returns, not from `DllMain` or
a static destructor of a DLL.

## Wipe a key on session lock

[examples/session_lock.c](examples/session_lock.c) guards a 32-byte key with a
lock. The quiesce callback refuses immediately if a worker holds the lock.
Otherwise it clears `key_ready`, which keeps workers out until the application
rebuilds the key. It also sets `paused`, which stops a rebuild until the matching
resume. The build above compiles the example, and CTest runs it. Run it on an
awake system. With MSVC the program is
`build-msvc\examples\Release\session_lock.exe`.

```sh
build/examples/session_lock
```

```text
Session locked with wipe confirmed
```

For a session lock, send `SUSPEND` at lock and `RESUME` at unlock, but only after
a successful `SUSPEND`. The callbacks run on the thread that calls
`korsak_notify()`. If that is the event-loop thread, pause directly in the
callback instead of dispatching to the loop. For a one-shot wipe, send both at
once. An application with several lock conditions sends one pair spanning the
first lock to the last unlock. An OS suspend can overlap that interval. Korsak
calls `on_resume` after both holds end.

An accepted quiesce leaves the buffers zeroed even if the wipe ran late. In a
real application, require reauthentication or rebuild the key before allowing
workers to use it again. A new suspend can begin while the user types a password.
Before you write the rebuilt key, check under the same lock that access is still
open, as `rebuild_key()` does. Otherwise the key can be in memory during the sleep
while Korsak reports `KORSAK_SANITIZE_OK`. If each sleep needs a fresh password,
discard prompts that opened before it. Keep larger data encrypted in ordinary memory and
use the root key in place. Copies outside Korsak memory survive the wipe.

## Documentation

- [Public API and callback contract](include/korsak.h)
- [Design decisions and source map](docs/DESIGN.md)
- [Security limits and platform coverage](docs/LIMITATIONS.md)
- [Development and automated tests](docs/DEVELOPMENT.md)
- [Linux power tests](docs/LINUX_TESTING.md)
- [Windows power tests](docs/WINDOWS_TESTING.md)

Korsak is released under the [MIT License](LICENSE).
