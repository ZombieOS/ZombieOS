# ZombieOS Kernel

The ZombieOS kernel uses freestanding Z# with native bindings in C and C++. The kernel project targets Z# 2.0.0.0. The OS release label comes from `VERSION` and changes independently of the compiler.

## Building with Gen 2

Use the Gen 2 Linux SDK with kernel imports, exports, packed records and
the retained-file API. The public Beta 4 compiler predates these features.
The image build uses Python 3, C and C++ compilers, binutils, xorriso and
Zig 0.15.2. On Linux or WSL, start in this checkout.

```sh
export ZOS_ZSHARP="$HOME/.cache/zos-toolchain/gen2-sdk/zsharp"
export ZOS_ZIG="$HOME/.cache/zos-toolchain/zig-x86_64-linux-0.15.2/zig"
"$ZOS_ZSHARP" kernel-settings project.zsettings --json
./tools/build-release build/local
```

The ISO goes in `build/local/core/`. The optional app archive and the standalone [NotesOS](Packages/NotesOS/README.md) package are separate outputs under `build/local/`.

On Windows, use WSL from PowerShell in the project root to refresh
`ZombieOS.iso`, `build/optional-apps.zip` and `build/Programs/NotesOS.zapp`
without running any Git commands.

```powershell
wsl.exe --cd $PWD.Path --exec bash ./tools/build-release --root-iso
```

The launcher checks explicit Linux tool paths first, then the cached
executables shown above, then Linux PATH. If you see
`expected '(' before kernel block` on an `import[...]` line, check the
compiler version in the build log. Windows Z# Beta 4 cannot parse that syntax.

To build the SDK from a sibling Gen 2
checkout, follow the Z# build prerequisites and run the following commands
before building the release.

```sh
cmake -S "../Z#" -B "$HOME/.cache/zos-toolchain/gen2-build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DZSHARP_BUILD_GAME_RUNTIME=OFF
cmake --build "$HOME/.cache/zos-toolchain/gen2-build" --target zsharp --parallel
export ZOS_ZSHARP="$HOME/.cache/zos-toolchain/gen2-build/zsharp"
```

## Kernel boundary

`Kernel.zkern` selects `Boot:Kernel:Start`. The compiler emits named C ABI
symbols directly. [The linker driver](native/zos-cc) compiles that output
unchanged with the graphics adapter, drivers, and firmware libraries.
The [user probe](tools/build-probe) calls a separate assembly syscall
entry. No build step recovers function names from compiler diagnostics.

[Timer.zsharp](Drivers/Timer.zsharp) owns the interrupt table, programmable
interrupt controller and timer setup. [idle.c](native/idle.c) keeps CPU
transitions and the IRQ return path. [BluetoothAssets.zsharp](Drivers/BluetoothAssets.zsharp)
returns checked slices of the retained kernel file to the native packet
encoder. The display bootstrap in the ISO remains [display.zig](native/uefi/display.zig).


## Build tools and tests

The [build entry point](tools/build-release) runs [Build.zsharp](tools/Packages/Build.zsharp) to package the image and validate its outputs. Set `ZOS_ZSHARP` and `ZOS_ZIG` as above when running individual helpers. The current Gen 2 SDK must provide `CLI.check`, `FS.storeZip`, `FS.readHex`, `FS.sha256` and `kernel-emit`. For a custom SDK layout, set `ZOS_KERNEL_HEADERS` to the directory containing `zsharp_kernel_memory.h` and `zsharp_kernel_runtime.h`.

All sources in [tools/Packages](tools/Packages/) run on the build machine. The hosted scripts prepare the [programs](tools/Packages/Programs.zsharp), [archive and preload](tools/Packages/Release.zsharp), [probe](tools/Packages/Probe.zsharp), [TLS library](tools/Packages/Tls.zsharp) and [ISO](tools/Packages/Iso.zsharp). The [component manifest](tools/Packages/Components.zsharp) is used by the standalone exporter.

The ISO step uses the freestanding Z# dialect for [GPT](tools/Packages/Partitions.zsharp), [FAT32](tools/Packages/Volume.zsharp), [FAT12](tools/Packages/DisplayImage.zsharp), [directory records and the installer payload](tools/Packages/Image.zsharp). These modules link into the host tool only. Generated C and objects are temporary. See [Gen 2 requirements](ZSHARP-NEEDS.md) for the remaining host adapters.

The Realtek driver builds with the checked-in tables. To regenerate them, run `./tools/import-rtl8851be-phy /path/to/linux-6.15/drivers/net/wireless/realtek/rtw89`. [Phy.zsharp](tools/Packages/Phy.zsharp) verifies the upstream inputs before generating the two includes.

The optional regression suite lives in a sibling `ZombieOS-Tests` directory. Its README covers the host tests, QEMU boots and hardware inventory image. Building a release requires only this source tree and the toolchain above.

# Memory & Storage

The Memory & Storage part of the kernel have been split off into seperate repositories, you can view the Memory split off [here](https://github.com/ZombieOS/ZombieOS-Memory), and the Storage split off [here](https://github.com/ZombieOS/ZombieOS-Storage).
