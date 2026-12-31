# What ZombieOS needs from Z# Gen 2

The local Gen 2 SDK builds the kernel directly. Its hosted CLI and freestanding compiler now build the release tools together. The remaining requests below come from the host operations still used by this checkout.

## What already works

ZombieOS now builds with the local Z# 2.0.0.0 SDK. [The kernel driver](native/zos-cc) links the generated translation unit unchanged. The user-mode probe uses the same compiler. [Kernel build](KERNEL.md) · [Desktop](Desktop.zsharp) · [Bluetooth firmware](Drivers/RealtekBluetooth.zsharp)

### Verified in the local Gen 2 build

- **Kernel ABI** passed both room orders with an unchanged native object and a binary callback. The real ISO boots with 48 kernel imports and 11 exports. The user probe imports its syscall separately.
- **Data layout** passed the simulated xHCI descriptor exchange. [BluetoothAssets.zsharp](Drivers/BluetoothAssets.zsharp) borrowed all five images from the retained boot file. The test compared 513 firmware fragments. The runtime exposes ordinary RAM, device registers and coherent DMA barriers separately.
- **Machine setup** uses [Timer.zsharp](Drivers/Timer.zsharp) for the interrupt table, PIC and PIT. QEMU passed the 24 MiB BIOS and 128 MiB UEFI desktop checks. The register and privilege transitions remain native.
- **EFI** has an independent Gen 2 console example that booted under OVMF from FAT and ISO. The production GOP, PCI and Limine handoff still use Zig.
- **Libraries** passed the existing trusted and untrusted TLS, stack recovery and simulated WPA2/DHCP tests. Native C and Zig implementations remain.
- **Hosted tools** use the current CLI for byte ranges, SHA-256, directory enumeration, checked child processes, replacement files and stored ZIPs. [Release.zsharp](tools/Packages/Release.zsharp) now writes the production archive, catalog, raw preload and binary index. [Build.zsharp](tools/Packages/Build.zsharp) checks all three outputs before replacement.
- **Installer formats** run on the build machine. [Iso.zsharp](tools/Packages/Iso.zsharp) emits and compiles the Z# disk encoders against the SDK ordinary RAM helpers. The Gen 2 writers reproduced the old protective MBR and GPT, FAT32 system volume, FAT12 boot image and sparse installer run list byte for byte on the same inputs. [Asset staging](tools/Packages/Assets.zsharp) reproduces the retained ELF trailers, including on a second staging pass.

## Remaining requests for the hosted SDK

| Current host dependency | Useful API and acceptance check |
| --- | --- |
| [Release launcher](tools/build-release) and [installer adapter](tools/install_image.cpp) | Provide exclusive temporary directories, scoped cleanup, directory locks, hard links and atomic renames. A release must keep the previous ISO, app and ZIP together if a later rename fails. Try two competing builds and an interrupted build. |
| [Package adapter](tools/build-optional-bundle) and [shared reader](tools/inspect_optional.c) | Support bounded binary child input and output, or expose the guest reader through a shared host ABI. Provide seekable ZIP member access with local and central header verification. Test a desktop package larger than guest memory with a small stored ZOS target and a malformed directory. |
| [Package filenames](tools/build-optional-bundle) | Add Unicode case folding and ZIP entry aliases independent of source basenames. Include non-UTF-8 host filenames, reserved characters, and names equal after folding in the tests. Ordinal comparison alone gives a different order. |
| [Component adapter](tools/export_components.py) and [Notes preview](tools/build-notepad-iso) | Allow stat with link and mode checks, metadata-preserving copies, executable permissions and directory-relative operations that reject link traversal during use. Verify identical content and mode, then change only an execute bit and confirm the check fails. |
| [Installer manifest](tools/install_image.cpp) | Provide native byte buffers, file size, exact offset writes and efficient transfer between hosted and freestanding modules. The current adapter owns the manifest, file and buffer lifetimes, the Limine host process and rollback. Verify a second staging pass with every boot file unchanged. |

Compiler support and OS ports are separate work. The new EFI target can build an application. The production [display bootstrap](native/uefi/display.zig) still needs GOP, PCI and Limine integration tests before replacement. Native drivers, libraries, filesystem writers and the guest VM have their own porting work. Keep external tests in the sibling ZombieOS-Tests folder.
