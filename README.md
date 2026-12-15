# Star Ocean (Japan) — SNES recompilation (clean export)

Native Windows build of the Star Ocean SNES recompilation. This export
contains only what is needed to compile: game sources, the AOT-translated
banks (`generated/`), the framework runner (`snesrecomp/runner/`), the AOT
profiles (`config/`) and the CMake build. It contains **no ROM** and no
game assets. You must supply your own legally obtained dump of
*Star Ocean (Japan)* (Super Famicom, 1996) to run the game.

Version in this export: StarOceanRecomp `126a319` +
snesrecomp `657568ad` (includes the mosaic transition fix, BEAM 22.116).

## 1. The ROM (you provide it)

Place your ROM in `rom/` with this exact name:

```
rom\Star Ocean (Japan).sfc
```

Expected dump (verified against the development copy):

| | |
|---|---|
| Size | 6,291,456 bytes (6 MiB) |
| SHA-1 | `a616ee3466256482bc0adc11f1fda7c30e66ef8d` |
| SHA-256 | `efae37be832d0ea1490784d57bef00761a8bf0b5bcef9c23f558e063441c3876` |
| MD5 | `d686ba6df942084216393ada009126dc` |
| CRC32 | `3dbdfdbf` |

No header (the size is a plain 6 MiB). Do not distribute the ROM with
builds if you redistribute them.

## 2. Requirements to compile

- Windows 10/11.
- Visual Studio 2022 (MSVC v143; the `Desktop development with C++`
  workload, or the Build Tools with the C++ workload).
- CMake 3.20 or newer.
- SDL3 development files (this export was built against SDL3 3.4.14).
  Get them from <https://github.com/libsdl-org/SDL/releases> and unpack
  the `*-devel-VC.zip` bundle anywhere (see `-DSDL3_DIR` below). Building
  needs the `.lib` files; running needs the matching `SDL3.dll` next to
  the executable (the build copies it automatically).
- Optional, only to regenerate `generated/`: Python 3 and Rust/cargo.
  Not needed for a normal build.

No absolute paths from the development machine are baked into the build
scripts: CMake resolves everything relative to this folder, except the
external SDL3 location you pass with `-DSDL3_DIR`.

## 3. Build (exact commands, from this folder)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" `
      -DSNESRECOMP_CLEAN_BUILD=ON `
      -DSNESRECOMP_SDL_BACKEND=SDL3 `
      -DSDL3_DIR="<path-to>\SDL3-3.4.14\cmake"
cmake --build build --config Release
```

`SNESRECOMP_CLEAN_BUILD=ON` compiles out the development monitoring
(loggers and trace hooks). Remove it for the instrumented dev build.

Output: `build\Release\StarOcean.exe`.

## 4. Run

Copy the executable and `SDL3.dll` (the build places the DLL next to the
EXE) wherever you want, and put the ROM in one of these ways:

```powershell
# (a) Pass the ROM path as the first argument (from build\Release):
.\StarOcean.exe "..\..\rom\Star Ocean (Japan).sfc"

# (b) Or put `rom.cfg` next to StarOcean.exe containing the ROM name/path:
Set-Content rom.cfg "Star Ocean (Japan).sfc"
.\StarOcean.exe
```

Option (a) is the simple one. Keyboard and gamepad both work; `keybinds.ini` is generated on first
run next to the EXE.

## Layout

```
CMakeLists.txt          Executable build
src/                    Game host sources (main, so_rtl, SPC player, ...)
generated/              AOT-translated 65816->C banks (committed; build as-is)
config/                 AOT profiles (bank*.cfg + funcs.h); only needed to regenerate
snesrecomp/runner/      Framework runner (SNES hardware model, launcher, SDL host)
rom/                    Empty: drop your own "Star Ocean (Japan).sfc" here
```

## Notes

- `src/scroll_native.c` was **not** copied: nothing in the build
  references it. It stays in the development tree.
- Regenerating `generated/` from a changed `config/` is out of scope of
  this export (it needs the Python/Rust toolchain in the development
  tree). The committed `generated/` builds as-is.
- The repository carries no license yet; Star Ocean is a trademark of its
  respective owners (tri-Ace / Enix). Unofficial, non-commercial project
  for study and preservation.

## Source

Game sources (`src/`, `generated/`, `config/`) plus the snesrecomp runner
(`snesrecomp/runner/`, the current framework). This export was verified to
build from a clean copy with the commands above.
