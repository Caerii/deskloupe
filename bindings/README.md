# DeskLoupe bindings

Python, C# and Rust wrappers over the C API in `include/deskloupe/deskloupe.h`.
They all need the shared library, `deskloupe.dll`, which you build with CMake:

    cmake -S . -B build-shared -A x64 -DDESKLOUPE_SHARED=ON -DDESKLOUPE_BUILD_APP=OFF
    cmake --build build-shared --config Release

That gives you `deskloupe.dll` and its import library `deskloupe.lib` (the
release SDK zip ships both, under `bin` and `lib\shared`). Creating an engine
starts a render thread and a hidden overlay window; nothing appears until you
ask it to zoom. The engine does not read input, so your program decides when to
call zoom, toggle and reset.

## Python (`python/deskloupe.py`)

Pure ctypes, no dependencies. The DLL is found from the `dll=` argument, the
`DESKLOUPE_DLL` environment variable, or next to the module.

    import deskloupe
    with deskloupe.Engine(max_zoom=12, pan_mode=deskloupe.PanMode.EDGE) as eng:
        eng.zoom_by(1.25)
        print(eng.stats())

`Engine` takes any `dl_config` field as a keyword argument and an optional
`log=callable(str)`; enums are `IntEnum`s. See `python/example.py`.

## C# (`csharp/DeskLoupe.cs`)

Plain P/Invoke (cdecl), so it compiles with the .NET Framework `csc` and with
modern SDKs. Put `deskloupe.dll` next to your executable. `Engine` is
`IDisposable` and keeps the log delegate alive for you.

    csc /platform:x64 DeskLoupe.cs Example.cs
    dotnet run --project csharp        (net8.0-windows, uses DeskLoupe.csproj)

## Rust (`rust/`)

The `deskloupe` crate has raw FFI in `deskloupe::ffi` and a safe `Engine` that
calls `dl_destroy` on drop. `build.rs` links `deskloupe.lib` from the directory
named by `DESKLOUPE_LIB_DIR`; put the DLL next to the built executable.

    set DESKLOUPE_LIB_DIR=C:\path\to\build-shared
    cargo run --example basic

The `stats` feature enables a `dl_get_stats` call in the smoke example; the
library itself always declares it, so use a DLL from version 0.2.0 or newer.

## Smoke test

`pwsh bindings/test-bindings.ps1` builds the DLL into a scratch directory and
checks each binding by creating and destroying an engine and reading its idle
zoom and active flag. It never zooms, toggles or runs the self-test, so it draws
nothing on your screen. It prints PASS or FAIL per binding and exits non-zero on
failure.
