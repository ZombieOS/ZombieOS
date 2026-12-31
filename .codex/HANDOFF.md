# ZombieOS project handoff

## Local PowerShell build

**Running `./Build-local.ps1` or `./Build-local.sh` publishes by default.**
After a successful build each runs `git add .`, commits with the version
and three co-author trailers, then pushes `main` to `origin`. These two
launchers are ignored by Git. The tracked `Build.ps1` and `Buid.sh` also
publish automatically.

For a build without Git, run `./Build-local.ps1 -BuildOnly`,
`./Build-local.sh --build-only` or the command in [KERNEL.md](../KERNEL.md).
On Windows the launcher uses WSL and `tools/build-release --root-iso`.
Both Windows and WSL now report Z# 2.0.0.0. A plain `zsharp package iso`
skips the platform linker and leaves undefined `zos_*` references in
`ZombieOS.iso.build/07-freestanding-ELF-link.log`. The release build
uses `native/zos-cc` and `tools/iso-layout` and validates the outputs in a
temporary directory. Explicit tool paths take priority, then the cached
SDK and Zig, then PATH.

The [root ISO](../ZombieOS.iso) is 8,206,336 bytes, SHA-256
`7b305e582c217a19dcb61d16706cca368eacf3ff7fd9a7ee4ff2cf3b1cfd86da`.
QEMU booted it through USB sign-in to the desktop on BIOS with 24 MiB
and UEFI with 128 MiB. The optional ZIP and NotesOS package match the
Gen 2 tools build below byte for byte. The full PowerShell build and
automatic push passed in a temporary checkout with a local Git remote.
Both launchers skipped Git on build failure and in build-only mode.

## Latest local Gen 2 tools build

The VS Code checkout produced [the rebuilt ISO](../build/gen2-tools/core/ZombieOS-A27.0.0.0.iso) (8,206,336 bytes, SHA-256 `d388b060236220c03be3ba61a5abe6ffb05300b5cfa68654b3f8eab972c5773b`). Its [checksum file](../build/gen2-tools/SHA256SUMS) covers this image, the optional ZIP and the standalone NotesOS package. The dated alpha and root image were left intact. Nothing was published.

The production ZIP, preload index, ELF asset trailers, TLS preparation, probe, demo builds, component manifest and ISO steps now run through Z# in [tools/Packages](../tools/Packages/). The freestanding modules Image, Partitions, Volume and DisplayImage compile into the build host's installer. They never load in the guest. The old display_boot.h was retired. The remaining native work and SDK requests are in [ZSHARP-NEEDS.md](../ZSHARP-NEEDS.md).

The suite verified 15 release and catalog cases, including failure preservation and re-staging. Re-encoding an identical reference stage reproduced all 17 files including install.bin and both EFI loaders byte for byte. The local QEMU runs covered BIOS and UEFI USB sign-in, simulated NVMe, package loading and NotesOS. See [the local evidence](../../ZombieOS-Tests/results/gen2-tools/). Physical hardware needs separate testing.

## Local Gen 2 SDK validation

The current source uses the Gen 2 kernel SDK in WSL at `$HOME/.cache/zos-toolchain/gen2-sdk`.
The compiler emits stable imports and exports. The old binder and SDK patch
are retired. Keep the native link driver for the drivers and platform code.
Use [KERNEL.md](../KERNEL.md) for a fresh build. Use `tools/build-release`
with an output directory for an isolated local build.

The local test image passed QEMU BIOS USB sign-in at 24 MiB, UEFI USB
sign-in at 128 MiB, memory permissions, the ring-3 probe, PIT idle, USB
packages, NotesOS, and the simulated Bluetooth firmware cases. The 24 MiB
BIOS guest reported 11,458,080 bytes in live mode and 10,437,664 installed
before opening apps, matching the original alpha. The optional ZIP and
NotesOS files match that release byte for byte. The [timer](../Drivers/Timer.zsharp)
and [firmware lookup](../Drivers/BluetoothAssets.zsharp) now run in Z#.
The native IRQ stubs, application VM, display bootstrap and other drivers
remain. This check did not replace the dated alpha or test physical devices.

## Tools in the VS Code checkout

This is the OneDrive checkout. The Codex workspace holds a separate kernel revision. Keep the two release sets separate. The tests and their fixtures live next door in [ZombieOS-Tests](../../ZombieOS-Tests/README.md). Run the examples from the OS root with the Gen 2 environment below.

[Release.zsharp](../tools/Packages/Release.zsharp) names the ISO and generates the package catalogs. [Phy.zsharp](../tools/Packages/Phy.zsharp) verifies the Linux 6.15 Realtek sources and regenerates the two driver tables. Both run on the build machine. See [Gen 2 requirements](../ZSHARP-NEEDS.md) for the remaining native dependencies. The owner chose JavaScript highlighting until GitHub Linguist recognizes Z#. Keep the generated-file exclusions when removing the temporary language overrides.

A clean local rebuild without the test suite passed BIOS USB sign-in at 24 MiB and UEFI USB sign-in at 128 MiB. Its optional archive and NotesOS package matched this checkout's own alpha copies. The existing release files were left in place.

## January 1, 2027 alpha preparation

As of December 17, the GitHub Wiki draft is local at `wiki/Home.md` in Markdown format. The owner is preparing the repository for launch and has asked to hold source publication. January 1 is the target date. Publication requires a separate instruction.

ZombieOS updates ship as needed. Z# keeps its own update policy. Z# Hub handles stable updates, opt-in beta checks and automatic beta updates according to user preferences. The local build uses a pinned compiler without changing Hub, registering a new system compiler or installing a guest update service.

## Current alpha candidate, December 31, 2026

Use **`build/alpha-2027-01-01/ZombieOS-A27.0.0.0.iso`**, 8,206,336 bytes, SHA-256 `13fb36925ca58840c88751c12fcc73ef5c7a2ed59c58d15ea7851b4c8b60a4ca`. Only this folder has the December 31 release set. It includes `SHA256SUMS`, `Programs/NotesOS.zapp`, `optional-apps.zip` and the Apache 2.0 LICENSE with Copyright 2027 ZombieOS, as directed by the owner. Older images reuse the same filename. Keep publication on hold until explicitly requested.

The January 1 core alpha passed virtual testing. The public optional ZIP still returned HTTP 404 on December 31. Setup defaults to **Core apps only**. An explicit download can fail and be skipped. Check the matching ZIP's byte ranges and an installed guest before announcing optional delivery. See [alpha preflight](ALPHA-PREFLIGHT.md) for tests, numbers, and physical checks. Local evidence is in `build/alpha-qa/`. The Memory and Storage sibling checkouts have existing edits. Their current source exports and validated Z# packages are in `build/alpha-components/` to keep those checkouts intact.

The production link favors size, removes unused sections and strips the staged boot copy. Limine's retained ELF holds the wallpaper, font and firmware outside the loaded segments. Preserve the trailer order in `tools/install_image.cpp` and `native/backdrop.c`. The 512 KiB TLS stack is temporary and wiped after returning to its caller. The installed system reads GPT with a 33-sector probe, and optional packages use 32 DMA sectors plus two metadata sectors. `InstalledApps.zsharp` borrows ordinary RAM while downloading, opening or deleting a package. The window owns its archive copy before `Main:Kernel:OpenCatalog` releases staging.

## Previous Gen 2 candidate, December 17

Use `build/gen2-beta4/ZombieOS-A27.0.0.0.iso` (8,493,056 bytes, SHA-256 `2acc1c73dea77d7e698abe853d66e7c9e026b08b39eebf89729bac62df180797`). Its matching `Programs/NotesOS.zapp`, `optional-apps.zip` and `SHA256SUMS` are in that same directory. Other directories contain older builds with the same ISO filename. See **Source and toolchain** below for the local SDK and rebuild steps.

The ISO uses Z# Gen 2 Beta 4 with the preserved 1.5 freestanding kernel backend. The project declares `ZSharp: [2.0.0.0]:` throughout the build. Plain app projects can use public Beta 4 directly. Keep older minimum versions in bundled projects where they still work with 1.x. The standalone `../NotepadOS` build scripts and README are in sync. Linux and Windows produced byte-identical NotesOS packages.

The package VM accepts the supported subset of ZSBC 0.26 through 0.34, validates optional Gen 2 source maps in place, and resolves unique same-project callback modules including nested folders and project-qualified names. Legacy callback files still load. Ordinary console packages run Start and Shutdown and retain printed output. Full desktop APIs, advanced game instructions and external-project callbacks remain outside this runtime. The SDK's full game example needs unsupported instructions.

The ISO passed QEMU BIOS at 24 MiB, UEFI at 128 MiB, nested USB hotplug under both, SettingsOS storage, and installs to a disposable NVMe drive in each firmware mode. Both installs preserved a second disk and reached Guest offline after removing the ISO. The BIOS desktop with a USB drive and Task Manager used 13,407,776 bytes (12.79 MiB), up 32 KiB from the December 10 image. Editing a short note used 13,627,392 bytes and closing it left 13,434,880 bytes.

The guest ran Windows Beta 4 packages marked 2.0.0.0 for NotesOS, ColorLab, Lime Catch and a console print test. NotesOS saves were checked on the disk from the host. Multi-platform packages ran from FAT16, ext4 and exFAT. Both 1.5 and Gen 2 passed the external app and game tests on FAT16 and ext4 after detaching USB. Hosted tests also covered eight simultaneous windows, a 1 MiB document, invalid modules, malformed debug data and the console lifecycle.

The site's home page returned HTTP 200, while range requests for `https://www.zombieos.com/downloads/optional-apps.zip` returned HTTP 404. In UEFI setup the optional download failed and **Esc** skipped it successfully. **Core apps only** worked in BIOS setup. Before advertising optional downloads, verify HTTP 206 range responses for the matching archive and test the download from an installed guest. Physical hardware checks are still pending.

## Previous December 10 image with expanded Wi-Fi, Bluetooth and USB support

The previous candidate is `build/hardware-coverage/ZombieOS-A27.0.0.0.iso`, 8,476,672 bytes. SHA-256 is `9eb743093b759c5eafdf480cefc04f961521a358f3f15ab33117013bdb56b59c`. It was built with a staged Z# SDK 1.5 project. Its matching optional archive is `build/optional-apps.zip` and its store package is `build/Programs/NotesOS.zapp`.

The release ISO passed the BIOS desktop smoke test with 24 MiB and the UEFI test with 128 MiB. In the same 24 MiB BIOS guest used for the preceding release, with one USB disk, Task Manager open and no radio, the desktop used **13,375,008 bytes (12.76 MiB)**, up **16 KiB**. Editing a short note used 13,586,432 bytes and closing it left 13,402,112 bytes in use. The Realtek USB Wi-Fi transport reserves 48 KiB of DMA space for a matching interface and requests 21,136 bytes of driver working memory on the first scan.

The two PCI Wi-Fi station drivers are RTL8821CE (C821 and B821) and RTL8851BE. Two additional USB families can scan and join networks. The RTL8821CU/RTL8811CU driver matches 14 USB IDs and the Broadcom BCM4320a/b Wireless RNDIS driver matches 12. The USB probes also check the actual interface layout and radio capabilities. Other Realtek PCI IDs B822, C822, C82F and D723 have factory diagnostics only. WPA2-Personal/CCMP on 2.4 GHz is the tested configuration. WPA3, 5 GHz and 6 GHz are outside this release's tested station coverage. A PCI station stays selected while connected, and unplugging an active USB station lets the previous PCI driver take over.

Bluetooth supports standard USB HCI interfaces and selected vendor-specific variants. The cold firmware loader gained seven RTL8761BU USB IDs, including revisions of ASUS USB-BT500 and TP-Link UB500. Classic boot-protocol keyboards and mice can pair, supply input at the lock screen and reconnect using a saved ZombieOS bond. A Classic keyboard can display a passkey prompt on ZombieOS for entry on the keyboard. Pair once **in ZombieOS** and use an installed system to retain the bond across reboots. A nearby phone or headset may need discoverable mode for first pairing. The Classic audio backend handles A2DP/SBC. BLE discovery is available. LE Audio and HID over GATT still need separate profiles.

USB host discovery accepts standard xHCI PCI controllers across vendors. Up to four controllers can be active. UEFI can supply validated BAR addresses and lengths, and BIOS uses PCI resource sizing where available. Descriptor-driven HID input handles numbered keyboard reports, bitmap keys, relative mice and absolute tablets. USB 3.x hubs can configure a 5 Gb/s downstream link on a 5 Gb/s upstream link. The hub fixture checks the real guest's downstream address command and endpoint context. End-to-end child input and disk I/O were exercised through USB 2 hubs. SuperSpeedPlus links, legacy EHCI/OHCI/UHCI hosts and peripherals requiring other vendor protocols need additional drivers.

On this exact ISO, emulated Realtek USB adapters with two, three and four output endpoints each loaded the full firmware, calibrated, joined over WPA2 and obtained an IPv4 lease. The Broadcom tests passed open and WPA2 association, authenticated key exchange, DHCP and unplug. All 18 Bluetooth firmware cases and six installed HID boots passed. Three headset captures each decoded to 19,200 stereo frames, and the occupied-headset test left the busy endpoint alone. BIOS and UEFI passed the nested USB 2 input and disk hotplug tests. A report-only USB keyboard and absolute tablet also completed sign-in on the NEC xHCI model. The independent store test launched the packaged NotesOS and verified saved text by reading the VM disk from the host.

The original ASUS and the newly covered adapters still need physical testing with this image. For a wireless report, record the adapter's PCI or USB ID, the SettingsOS driver stage, whether an SSID appeared and whether a join obtained an IPv4 address. For Bluetooth, record whether pairing, reconnection or the device's actual input/audio function failed.

From a staged SDK 1.5 source tree, pass the ISO path to `../ZombieOS-Tests/tools/test_rtl8821cu_guest.py` (repeat with `--outs 2`, `--outs 3`, `--outs 4`), `../ZombieOS-Tests/tools/test_usb_wlan.py`, `../ZombieOS-Tests/tools/test_bt_firmware.py`, `../ZombieOS-Tests/tools/test_bluetooth_hid.py`, `../ZombieOS-Tests/tools/test_bluetooth_transport.py`, `../ZombieOS-Tests/tools/test_report_input.py` and `../ZombieOS-Tests/tools/test_usb_ss_hub.py`. Run `../ZombieOS-Tests/tools/test_usb_nested.py` with `--multi-host --firmware bios` and again with `--firmware uefi`. The earlier PCI guest commands below also accept `--chip 8821ce-b821` for the alternate PCI ID.

## Previous ASUS wireless station image

The current ISO is `build/wifi-ax/ZombieOS-A27.0.0.0.iso`, 8,386,560 bytes. Its SHA-256 is `932ed1e7d5750fcb6ebf82e619bcfa749b2092d150c94a016db9d62fa5011f95`. The matching optional archive and NotesOS store package are byte-identical to the previous release. Use the staged SDK 1.5 build command below.

The image booted under BIOS and UEFI. With Task Manager open in the 24 MiB BIOS guest and no Wi-Fi adapter, it used 13,358,624 bytes, an increase of 328 KiB over `build/wireless/`. Editing a short note used 13,570,048 bytes and closing it left 13,385,728 bytes in use. The firmware asset is 166,130 compressed bytes outside the kernel's loadable segments.

The latest hardware photos show a cut-1 RTL8851BE reporting its factory MAC and the Realtek Bluetooth controller discovering a Pixel 9a. The photos predate the station driver. Open **SettingsOS → Wi-Fi → Scan nearby**, select a visible 2.4 GHz network and connect. A successful join shows the SSID and IPv4 address. If the radio stops during initialization, capture the driver step and detail along with the RFE value for follow-up.

ZombieOS has separate native radio backends for the Realtek RTL8821CE and RTL8851BE. Both use `native/wlan_station.c` for association, WPA2-Personal/CCMP and Ethernet packet delivery to IPv4. To support another chipset, implement `native/wlan_radio.h` and register the matching PCI or USB probe.

The RTL8851BE backend handles cut 1, factory radio front ends 1–6, 20 MHz channels 1–11 and the bundled firmware's factory-key configuration. Z# reserves one 248 KiB DMA arena on the first requested scan. Firmware unpacking temporarily uses 286,000 bytes. The compressed vendor image travels in the retained kernel file on the live ISO and installed disk. Board calibration, the AP power constraint and thermal tracking govern transmission. With incomplete factory TX calibration data the radio can still offer passive discovery. An active IOMMU without a supported DMA mapping precludes station operation.

The private QEMU RTL8851BE model runs the production firmware loader, PCI queues, MAC, transmit-power programming, firmware station commands, station and network stack. It supplies the factory record, controller replies and radio measurements. The separate register tests execute the actual RF setup and calibration for all six supported front ends. Physical association and headphone playback on the ASUS still need confirmation.

From a staged SDK 1.5 source tree, run `python3 ../ZombieOS-Tests/tools/test_wifi_guest.py --chip 8851be` for the AX station and `python3 ../ZombieOS-Tests/tools/test_wifi_guest.py --chip 8821ce` for the earlier station. Each boots a private ISO, joins through Settings or Setup and checks an encrypted DHCP lease. The Bluetooth discovery and bonding tests below run against the production ISO. A discoverable dual-mode peer advertising its public address can now pair through Classic even if it missed Classic inquiry. LE-only headphone audio still needs an LE Audio backend.

Run `python3 ../ZombieOS-Tests/tools/test_bluetooth_dual_pair.py build/wifi-ax/ZombieOS-A27.0.0.0.iso` and repeat with `--extended` to test mouse selection, confirmation, saved headphone classification and encrypted reconnect after an installed guest reboot. Pair the headset inside ZombieOS once. Live sessions keep newly paired devices for the current boot.

## Previous wireless image for the ASUS B850

The earlier release is `build/wireless/ZombieOS-A27.0.0.0.iso` (8,128,512 bytes, SHA-256 `1f1d7ec9c521a708aee75d1ab7cfc5042ddf85d393f9e2d636c858c0ffcedaf7`). It includes NotesOS 1.1.0.0. The matching optional archive is `build/optional-apps.zip` (SHA-256 `24acaea75474442c7556f6910f065f07517711bcfd9a6dd37c839d8b0adddbc7`). Use the staged Z# 1.5 SDK build command below. The project still declares its original 2.0 requirement.

QEMU booted the release under BIOS and UEFI. In the same 24 MiB q35 BIOS guest used for the previous NotesOS measurement, Task Manager reported 13,022,752 bytes before opening NotesOS, 13,234,176 while editing, and 13,049,856 after closing. The idle increase was 52 KiB. These measurements use one USB FAT16 disk and no radio. The wireless initialization and Bluetooth test results below come from register fixtures and emulated USB radios. The physical ASUS radio and the user's headphones still need testing.

SettingsOS now scans for both Bluetooth Classic and LE devices. A LE-only result can be listed and named, while audio playback currently uses Classic A2DP/SBC. The pairing state machine and the controller's discovery state machine live in `Drivers/BlueLink.zsharp` and `Drivers/Bluetooth.zsharp`. `Drivers/Bonds.zsharp` stores up to six consented Classic bonds, keyed by the local and remote controller addresses. Pair once inside ZombieOS. Windows pairing keys are separate.

Installed guests with a writable guest settings journal keep bonds across reboots. Live ISO sessions and older account-format disks keep new bonds in RAM. Settings marks a session-only entry **Paired this boot**. Forget removes the guest's key. Disconnect pauses automatic retries for that peer until a manual reconnect or radio reattach. A peer that lost its key needs an explicit new pairing.

The controller supports one active Classic link at a time. Saved devices can reconnect by address without a fresh inquiry. `Drivers/BtIncoming.zsharp` enables page scan for known devices and accepts headset-initiated requests through the same authenticated, encrypted connection flow. A busy peer keeps its saved key, and the driver retries other saved devices. A headset can expose multiple audio endpoints. ZombieOS skips endpoints that advertise that they are in use.

On the RTL8851BE, open **SettingsOS → Wi-Fi → Read adapter** to run the hardware checks. The driver powers the card on demand, reads the factory MAC and board configuration, prepares the on-card packet buffers and checks whether the WLAN boot ROM accepts host commands. The probe releases ownership afterward. Register-model tests exercise success, timeouts and rollback. Scanning, association and IP traffic on this chip still require the PCI firmware transport, RF setup and packet TX/RX. There is no firmware blob for this chipset in the core ISO. The RTL8821CE station and upper-layer WPA2 code stay available. The guest Wi-Fi network fixture exercises that shared station logic independently of either physical card.

For the next RTL8851BE driver change, the matching upstream source is Realtek's `rtw89` in Linux v6.15. In `pci.c`, check `rtw89_pci_ops_mac_pre_init_ax` and the delayed release of eight transmitted firmware command buffers before enabling bus mastering. A PCI consumer-index change alone cannot establish that the card has finished reading those buffers. Use `../ZombieOS-Tests/tools/test_rtl8851be.c`, `../ZombieOS-Tests/tools/test_rtl8851be_board.c`, and `../ZombieOS-Tests/tools/test_rtl8851be_rom.c` for the existing initialization checks. The final two tests link both `native/rtl8851be.c` and `native/rtl8851be_rom.c`.

Run the following checks from the ZombieOS directory in WSL. The audio verifier uses the host's `libsbc.so.1` to decode the transmitted stream.

```bash
iso=build/wireless/ZombieOS-A27.0.0.0.iso
python3 ../ZombieOS-Tests/tools/test_bt_firmware.py "$iso" --chip rtl8851bu
python3 ../ZombieOS-Tests/tools/test_bluetooth_inquiry.py "$iso" --extended
python3 ../ZombieOS-Tests/tools/test_bluetooth_bonds.py "$iso"
python3 ../ZombieOS-Tests/tools/test_bluetooth_incoming.py "$iso"
python3 ../ZombieOS-Tests/tools/test_bluetooth_audio.py "$iso"
python3 ../ZombieOS-Tests/tools/test_bluetooth_audio.py "$iso" --occupied-only
```

## Previous NotesOS release

The NotesOS release is `build/notesos/ZombieOS-A27.0.0.0.iso` (8,101,888 bytes, SHA-256 `3b972a011c0d1fc24de0db1cc4aeb4e1821ea85d65fc5473fc6bb649879164a5`). Its NotesOS 1.1.0.0 store package is 32,804 bytes with SHA-256 `5b81a48f1c819c6b17704a163e48579a3a4c25256cdcbadec7c17bf85d5dbd74`. The release image retains the ASUS B850 driver changes described below.

In a 24 MiB QEMU q35 BIOS guest with one USB FAT16 drive, a 1280×800 backbuffer and Task Manager open, guest memory use was 12,969,504 bytes before launching NotesOS, 13,180,928 bytes while editing a short note, and 12,996,608 bytes after closing. Task Manager attributed 180,224 bytes (176 KiB) to the application. Application pages returned to baseline on close. The first disk mount retained 27,104 bytes of DMA storage. In the same fixture NotesOS 1.0 used 152 KiB for the short note.

NotesOS is an ordinary, independently compiled Z# window application. Edit `Packages/NotesOS/Main.zsharp` for the window and menus, `Packages/NotesOS/Editor.zss` for colors and layout, and `Packages/NotesOS/Actions.zsharp` for document actions. `Packages/NotesOS/Document.settings` binds the FileOS open action, keyboard shortcuts and document notifications on ZombieOS. The app uses the ordinary `File.read`, `File.write` and `File.exists` APIs. `Apps/Documents.zsharp` keeps access for each ZombieOS package window tied to its folder. The shell launches the same package from the desktop and from FileOS. The ZombieOS window font displays ASCII and preserves other UTF-8 characters in the file.

The standalone store artifact is `build/Programs/NotesOS.zapp`. From a configured WSL shell run `Packages/NotesOS/tools/build-app build/Programs/NotesOS.zapp` to build just the app. The sibling `../NotepadOS` checkout also builds it with `tools/build-app`. To update the sibling source after changes, run `python3 tools/export_components.py --component NotepadOS` from the OS checkout.

To preview the shipped archive on Windows, run `zsharp run .\build\Programs\NotesOS.zapp` in PowerShell from the ZombieOS directory. The normal windowing runtime paints native Windows controls and the ZombieOS guest paints its own controls, so check both when changing the editor theme.

The ISO and its matching package are produced together by `tools/build-release`. Test the package on this generation of ZombieOS. Earlier images predate packaged multiline input and document access. Open and Save As take a filename in the window's original FileOS folder. A failed write keeps the unsaved buffer. The UTF-8 text limit is 1 MiB per document.

The Windows 1.5 host ran the release archive, gave the document initial keyboard focus, expanded the writing area on maximize, and opened, saved and reopened text through the menus. `build/notesos/NotesOS-Windows-document.png` shows the resulting Windows app. `build/notesos/NotesOS.png` shows the editor on ZombieOS. The guest store regression covers File/Edit/View mouse actions, keyboard file commands, two concurrent document windows and FAT16 readback. The exFAT test covers cold reopen, a failed read-only save and host filesystem verification. The hosted runtime exercised 1 MiB UTF-8/CRLF text, range selection, line and column counts, and restoring edits. The optional archive matched the previous release byte for byte.

From `ZombieOS`, run the following guest and hosted checks. The guest tests use temporary disk images. The store test also exercises stale-write detection with two windows and a folder change.

```bash
iso=build/notesos/ZombieOS-A27.0.0.0.iso
app=build/Programs/NotesOS.zapp
python3 ../ZombieOS-Tests/tools/test_notes_store.py "$iso" "$app"
python3 ../ZombieOS-Tests/tools/test_app_sessions.py --document "$app"
python3 ../ZombieOS-Tests/tools/test_storage_editor.py "$iso"
```

## Earlier ASUS compatibility image

The December 9 ASUS B850 test image is `build/asus-b850/ZombieOS-A27.0.0.0.iso`, built with the Z# 1.5 kernel SDK. It is 8,564,736 bytes (8.17 MiB). Its SHA-256 is `d8c7a038364a4d3c3ab78564d1287c72de13e1038700a4001583614969b48e27`. Its optional archive matches the existing `build/optional-apps.zip` exactly.

BIOS and UEFI QEMU tests passed with simultaneous USB controllers, disk removal and reattachment, a direct keyboard and a mouse behind nested hubs. When a secondary controller stopped, its disk disappeared from inventory and the keyboard on the primary controller still completed sign-in. The Bluetooth test matched all 198 cold-firmware packets for the simulated ASUS adapter and displayed two simulated nearby devices. SettingsOS reported 4,000,797,360 sectors under both BIOS and UEFI for a read-only NVMe namespace matching the Lexar. With one USB disk and Task Manager open in the 24 MiB BIOS guest, the image used 13,854,240 bytes (13.21 MiB), 104 KiB above USB Check 4 in the same configuration.

## Source and toolchain

`Kernel.zkern` selects `Boot.zsharp`. `Boot:Kernel:Start` initializes memory and devices, then calls `Main:Kernel:Start`. The desktop, setup, drivers and storage modules use the freestanding Z# dialect. `native/zos-cc` binds generated code to the existing hardware and runtime implementations. Edit the sources in this directory. `build/` contains generated files and older image variants.

The current kernel needs the Gen 2 ABI and memory intrinsics. Public Beta 4 predates them. `project.zsettings` declares project version 27.0.0.0 and requires Z# 2.0.0.0. `VERSION` determines the independent OS image name. Earlier SDK references below describe historical builds.

## Rebuild the Gen 2 image

Open Ubuntu WSL in the `ZombieOS` directory. Use host C/C++ compilers, binutils, Python 3, xorriso and Zig 0.15.2. Keep all releases local until the owner authorizes publication.

```bash
sdk="$HOME/.cache/zos-toolchain/gen2-sdk"
export ZOS_ZSHARP="$sdk/zsharp"
export ZOS_ZIG="$HOME/.cache/zos-toolchain/zig-x86_64-linux-0.15.2/zig"
export ZSHARP_SKIP_UPDATE_CHECK=1 ZSHARP_SKIP_DESKTOP_INTEGRATION=1 ZSHARP_SKIP_ASSOCIATION_INSTALL=1
"$ZOS_ZSHARP" --version
"$ZOS_ZSHARP" kernel-settings project.zsettings --json
stage=$(mktemp -d)
mkdir "$stage/source"
tar -cf - --exclude=./build --exclude=./.git --exclude=__pycache__ --exclude=.ztemp . | tar -xf - -C "$stage/source"
"$stage/source/tools/build-release" "$stage/output"
iso="$stage/output/core/$(./tools/iso-name)"
python3 ../ZombieOS-Tests/tools/test_release_tools.py
python3 ../ZombieOS-Tests/tools/test_optional_bundle.py
python3 ../ZombieOS-Tests/tools/test_preload_catalog.py
python3 ../ZombieOS-Tests/tools/test_idle_timer.py
python3 ../ZombieOS-Tests/tools/test_bt_assets.py --sanitize
python3 ../ZombieOS-Tests/tools/smoke.py "$iso" --low-memory --usb-input
python3 ../ZombieOS-Tests/tools/test_packages.py "$iso" --zsharp "$ZOS_ZSHARP"
python3 ../ZombieOS-Tests/tools/test_notes_store.py "$iso" "$stage/output/Programs/NotesOS.zapp"
python3 ../ZombieOS-Tests/tools/test_idle_memory.py "$iso" --bundle "$stage/output/optional-apps.zip"
python3 ../ZombieOS-Tests/tools/smoke.py "$iso" --firmware uefi --usb-input
python3 ../ZombieOS-Tests/tools/test_usb_nested.py "$iso" --firmware bios --multi-host
python3 ../ZombieOS-Tests/tools/test_usb_nested.py "$iso" --firmware uefi --multi-host
python3 ../ZombieOS-Tests/tools/test_lock_input.py "$iso" --stopped-host
python3 ../ZombieOS-Tests/tools/test_bt_firmware.py "$iso"
python3 ../ZombieOS-Tests/tools/test_settings_storage.py "$iso"
python3 ../ZombieOS-Tests/tools/smoke.py "$iso" --low-memory --usb-input
```

The earlier USB Check 4 artifact is `build/usb-check-4/ZombieOS-A27.0.0.0.iso` (8,505,344 bytes, SHA-256 `fdc76a653f793132d2864280dde2fddfc4ce1591d57af3a93a53eb62b85eb04f`). Its optional archive is byte-identical to `build/optional-apps.zip`. The earlier core image lives under `build/core/`. The tests use QEMU, OVMF for UEFI, and Python Pillow for checking the screen.

## ASUS B850 USB sign-in

The test machine is an ASUS B850M MAX GAMING WIFI. Windows device paths place the keyboard at root port 7 and the Razer Basilisk V3 at 14.3.1, both on AMD 1022:43FC at 09:00.0. The older USB Check 4 image selected the chipset as its sole host. The current driver starts up to four recognized controllers, giving the chipset first priority. Each controller owns its command and event rings, descriptor buffers and slot handles. The Realtek Bluetooth device sits on port 1 of CPU controller 1022:15B6. The SanDisk Cruzer is on another CPU host. Native code checks the AMD remapping units reported by ACPI before permitting direct DMA.

The Z# USB driver builds the root port, route string and transaction translator fields for devices behind nested USB 2 hubs, and retires descendants before their hub. The December 9 board photos show the desktop and readable contents of the 931.5 GiB Samsung PSSD T7. The images also show the earlier Bluetooth and Wi-Fi failure messages. The on-screen **USB CHECK 4** panel reports the stage and PCI address of the controller it is diagnosing. Stopping one controller retires its devices and preserves the other controllers' input and storage.

## ASUS wireless and internal storage

- The PCI Wi-Fi function is Realtek RTL8851BE, `10EC:B851`, subsystem `105B:E100`, revision 00. The kernel identifies it and can read its silicon cut from BAR2 when accessible. Settings and the network menu display its name. Scanning and association require an RTL8851BE MAC/PHY, firmware and packet transport. The existing RTL8821CE station driver uses a different device. For network access today the kernel supports USB CDC-ECM and CDC-NCM tethering.
- The USB Bluetooth function is Foxconn/Realtek `0489:E112`. Its observed full-speed HCI interface uses 16-byte interrupt input and 64-byte ACL endpoints. The driver recognizes the cold RTL8851BU ROM, streams its compatible Realtek firmware fragments directly from the kernel image, and checks the radio's answer before enabling Classic Bluetooth discovery. The source fixture uses the ASUS adapter's observed USB descriptors.
- The internal Lexar NQ7A1 is a `1D97:1015`, revision 01, behind AMD root port 00:01.2. Its namespace has 4,000,797,360 logical sectors of 512 bytes (2,048,408,248,320 bytes). The driver permits this board's direct-DMA path after verifying all AMD remapping units are inactive and installs its own NVMe admin queues before enabling bus mastering. Physical enumeration of this drive still needs confirmation on the Storage tab.

### December 9 follow-up on the physical ASUS

SettingsOS displayed **No discoverable devices found** after a Bluetooth Classic inquiry. The controller responded and the scan finished with zero results. Discovery of a known device in pairing mode and pairing itself still need a physical test.

The Wi-Fi tab displayed **Realtek RTL8851BE**, **PCI 10EC:B851** and **Wi-Fi driver unavailable**. This confirms PCI identification on the board. The photo shows no silicon revision. NotesOS also reached the **New text file** editor. The photo alone does not show a typing or save attempt.

## Verified build on December 9, 2026

`build/core/ZombieOS-A27.0.0.0.iso` is 8,501,248 bytes. Its SHA-256 is `809431b9739249d35f51e75c8bfe0a8aa900cde3e2d6f0f335af2611dfa20361`. The optional archive matched the size and digest embedded in this kernel.

- `Memory.zsharp` caps DMA at half of its selected usable range, rounded down to whole pages, up to 16 MiB. The boot self-test returns its scratch space before drivers start.
- `Preloads.zsharp` defers 12 KiB of live-session bookkeeping until the first package removal. Loading an installation clears the live removal state before reading that disk's records.
- `native/fat_write.c` uses temporary pages for FAT saves. This reduced the kernel's static RAM by 192 KiB. FAT12, FAT16 and FAT32 create, overwrite, cold reopen and host filesystem checks passed. FAT16 passed with 24 MiB assigned to the VM.
- BIOS and UEFI desktop smoke tests passed at 128 MiB. The 24 MiB BIOS run also passed with buffered graphics, USB storage hotplug and guest sign-in. Offline setup preserved both disposable NVMe disks.

With QEMU q35, BIOS, one USB drive and Task Manager open in a guest session, ZombieOS reported 13,739,552 bytes (13.10 MiB) used at 24, 32 and 128 MiB. At 24 MiB the compositor obtained its 4,100,096-byte backbuffer and general memory still had 3,493,888 bytes free. The previous image fell back to direct drawing and had 122,880 general bytes free. Firmware affects these figures. At startup the 128 MiB UEFI test reported 47,513,600 bytes of loader-held and reserved memory in the `boot` field.
