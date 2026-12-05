# Building

How to build the shim and the Magisk zip (the diagnostic zip included) and run the shim's desk test.

## The normal build

The shim is built with Python 3 and Zig 0.13.0 (`zig cc` and `zig ld.lld`); the Android NDK is not needed. The build
script finds Zig through the `ZIG` environment variable first, then `tools/zig/zig-windows-x86_64-0.13.0/zig.exe` in
the repository (ignored by git), then `zig` on the `PATH`, and stops unless the version is 0.13.0.

```powershell
py tools/build_usb_shim.py
py tools/verify_shim_hmi.py
py tools/build_magisk.py --audio-dump <path to an extracted ROM dump>
```

`build_magisk.py` checks the hash constants in `customize.sh` against an extracted ROM dump (the folder that contains
`vendor/lib/...` and `system/system/lib64/libaudiopolicymanagercustom.so`) and stops, naming the file, if one of the
three dump files is missing. To package without a dump, pass `--skip-dump-check`. It writes
`uis7870-usb-direct-hifi.zip` beside the repository folder.

The build compiles with `-Wall -Wextra -Werror` (only `-Wno-unused-parameter` is switched off), so any other warning
fails it. It checks that the output is stripped, targets 32-bit ARM with the same float ABI as the stock HAL, links
only `libc`, `libdl` and `liblog`, exports only the `HMI` symbol, and uses no compiler helper functions.

## The diagnostic build

The diagnostic build is the normal one with `--diag`; each packaging step refuses the other build's shim. What it
measures and how to use it is in [verifying.md](verifying.md#the-diagnostic-build).

```powershell
py tools/build_usb_shim.py --diag
py tools/verify_shim_hmi.py
py tools/build_magisk.py --diag --audio-dump <path to an extracted ROM dump>
```

## The desk test

The desk test `tools/desk_test_shim.c` (64 cases; 70 with the diagnostic code) runs the shim's stream handovers on a
virtual clock. It should pass before the module is packaged. It writes into `tools/shim_build`, which
`tools/build_usb_shim.py` creates, so run the build first:

```powershell
zig cc -target x86-windows-gnu tools/desk_test_shim.c -o tools/shim_build/desk_test_shim.exe
tools/shim_build/desk_test_shim.exe
```

It ends with `ALL PASSED (0 failures)` and exits non-zero otherwise. Its header gives the Linux variant. For the
diagnostic build, compile the test with `-DUSB_HIFI_DIAG`, which adds the cases D1-D6: the CRC of the three test
files through the direct and the mixer path, a changed sample, silence below the arm length, an overlay, the
late-write summary, and a restart in the middle of the block.

`py tools/desk_test_ps.py` checks the PowerShell blocks of the README, verifying.md and building.md: they parse, and
no Windows line ending reaches the Android shell.
