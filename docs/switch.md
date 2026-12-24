# Nintendo Switch build

The Switch release build uses devkitA64/libnx, a pinned devkitPro SDL3 revision, a pinned PPSSPP FFmpeg revision, `-O3`, LTO, and 16 parallel jobs by default. It produces:

- `dist/PPSSPP.nro`: the complete emulator with the standard PPSSPP frontend.
- `dist/PPSSPP-build.txt`: source, dependency, compiler, and SHA-256 metadata.

The Mesa SDK is not stored in this repository. The build takes the newest `mesa-*-switch-unified-horizon-sdk.zip` from `../mesa-nx/dist` and extracts it into its dependency directory:

```sh
bash scripts/build-switch.sh
```

`SWITCH_MESA_SDK` names another zip. For an SDK that is already extracted, point to the directory containing its `include`, `lib`, and `share` directories:

```sh
SWITCH_MESA_PREFIX=/path/to/mesa-sdk/opt/devkitpro/portlibs/switch bash scripts/build-switch.sh
```

SDL and FFmpeg sources are fetched from their public repositories at fixed revisions and built into ignored local directories. Use `bash scripts/build-switch.sh clean` for a full dependency and application rebuild.

No Mesa or Vulkan SDK files are copied into the repository or release directory.

Required devkitPro components are devkitA64, libnx, switch-tools, CMake, Ninja, Make, Git, and the Switch portlibs required by PPSSPP and the Mesa SDK. Run the script from a devkitPro MSYS2 shell on Windows. Override the job count with `JOBS=n` if necessary.

## Installation

Copy the NRO to:

```text
sdmc:/switch/ppsspp-nx/PPSSPP.nro
```

PPSSPP configuration and Memory Stick data are stored below `sdmc:/switch/ppsspp-nx/PSP`.

Lossless Scaling frame generation is optional, Vulkan-only, and never bundled. To enable it, supply your own compatible library at:

```text
sdmc:/switch/ppsspp-nx/lsfg/Lossless.dll
```
