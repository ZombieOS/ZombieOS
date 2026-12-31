# ZombieOS A27.0.0.0 preflight

Checked December 31, 2026 for the January 1 alpha. **The core image passed the VM checks.** Physical ASUS validation and public optional-app delivery remain open. The owner has put publication on hold. Nothing was pushed or uploaded.

Use the [December 31 ISO](../build/alpha-2027-01-01/ZombieOS-A27.0.0.0.iso) (8,206,336 bytes). Older builds have the same filename. The [SHA-256 manifest](../build/alpha-2027-01-01/SHA256SUMS) verified the ISO, standalone NotesOS, optional archive and [Apache 2.0 license](../LICENSE) with Copyright 2027 ZombieOS. The build uses Z# Gen 2 Beta 4 with the 1.5 freestanding backend. See the [handoff](HANDOFF.md) for build details.

## Idle RAM

| Desktop with Task Manager | December 17 | December 31 | Saved |
| --- | ---: | ---: | ---: |
| Installed on NVMe, offline, ISO removed | 13.32 MiB | 9.95 MiB | 25.3% |
| Live ISO with USB storage | 12.79 MiB | 10.93 MiB | 14.5% |

Both builds ran under QEMU q35 with BIOS, 24 MiB RAM and a 1280 × 800 desktop. The guest counts kernel, boot, DMA and allocated pages. Hardware, resolution and connected devices change these figures. They do not establish a minimum RAM requirement.

The kernel now reuses the retained wallpaper and font, allocates the TLS stack only during use, reads storage metadata in smaller buffers and releases package staging memory. The full-color desktop buffer remains enabled. FileOS and Start retained 54,720 bytes together after first use on the installed desktop. After closing NotesOS, Color Lab, Lime Catch and BrowserOS, allocated pages returned to their starting value. Total use settled at 10.01 MiB.

Compare the [baseline](../build/alpha-qa/baseline-memory.log), [new measurements](../build/alpha-qa/idle-memory.log) and [installed desktop](../build/alpha-qa/installed.png). To repeat from the project root in the build environment, run

```sh
release=build/alpha-2027-01-01
(cd "$release" && sha256sum -c SHA256SUMS)
python3 ../ZombieOS-Tests/tools/test_idle_memory.py "$release/ZombieOS-A27.0.0.0.iso" --bundle "$release/optional-apps.zip"
```

## What passed

- **Boot and installation.** BIOS and UEFI installed to disposable NVMe disks with a second disk preserved, then booted offline into Guest with the ISO removed. Missing network access and an untrusted server stopped setup before writes. The diskless live desktop works offline. Installation requires internet access.
- **Desktop and apps.** Sign-in, locking, multiple windows, dual displays, mouse input, NotesOS editing and Save As, conflicting edits, and external Z# 1.5 and Gen 2 packages passed targeted checks. BrowserOS opened HTTPS pages. It has limited script support. The package runtime implements a subset of Z# APIs.
- **Storage and USB.** Tested FAT12/16/32, exFAT and ext2/3/4, including reopening files, cross-volume copying and malformed metadata. Tested multiple xHCI controllers, nested hubs, unplugging and reconnecting devices, keyboard, mouse, audio and camera paths.
- **Device models.** Selected Realtek PCI and USB Wi-Fi models and Broadcom BCM4320 passed network tests. RTL8851BE and RTL8821CE used instrumented PCI test builds. RTL8822CE was checked for identification only. Bluetooth tests included Classic and LE discovery, approved pairing, saved headset reconnect, a busy headset, SBC audio and input devices. LE-only audio remains unsupported.
- **Optional apps.** An isolated test server and test trust configuration exercised the matching ZIP, cancellation, corruption, retry, offline launches and deletion. Holding Esc during transfer worked. A brief tap during the TLS handshake can be missed.

See the [core check list](../build/alpha-qa/results.txt), [setup logs](../build/alpha-qa/setup/), [radio logs](../build/alpha-qa/radio/) and [other test logs](../build/alpha-qa/checks/). The [fresh component exports](../build/alpha-components/) passed export checks and package builds. Existing edits in the sibling Memory and Storage folders were preserved.

## Before announcing support

1. **Public optional apps.** The [download URL](https://www.zombieos.com/downloads/optional-apps.zip) returned HTTP 404 on December 31. Setup defaults to **Core apps only**. Once publication is authorized and the matching ZIP is hosted, check the manifest hash, confirm a request for byte 0 returns HTTP 206 and the correct Content-Range, then retry with F2 from an installed system's lock screen using the unmodified release image.
2. **ASUS hardware.** Boot the live ISO without installing. Check USB keyboard and mouse at Guest sign-in, the Lexar NVMe capacity in SettingsOS, a 2.4 GHz WPA2-Personal connection and an IPv4 address on the RTL8851BE. Pair Classic headphones in ZombieOS, play audio, power-cycle the headset and check reconnect while it is free. Live pairings last until reboot. Test persistence separately on a disposable installed disk. Installing erases the selected disk.
