// Host adapter for the Z# image encoders. Stage regular files, supply the
// boot manifest, invoke Limine and publish the finished files as a group.
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include "../native/sha256.h"
// Gen 2 kernel-emit exports. These helpers only run on the build host.
uint32_t zos_partition_tables(uintptr_t, uintptr_t);
uint32_t zos_display_image(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
uint32_t zos_fat_entry(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint8_t, uint32_t, uint32_t);
uint32_t zos_volume_start(uintptr_t, uintptr_t);
uint32_t zos_volume_allocate(uintptr_t, uintptr_t);
uint32_t zos_volume_finish(void);
uintptr_t zos_pack_install(uintptr_t, uintptr_t, uint32_t, uint32_t, uintptr_t, uint32_t);
[[noreturn]] void zk_trap(const char *reason) {
    std::cerr << "Z# image builder: " << reason << '\n';
    std::abort();
}
}
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using std::string;
constexpr uint32_t sector = 512, esp_start = 4096;
constexpr uint32_t esp_sectors = 71680;
constexpr uint32_t disk_sectors = 81920, fat_sectors = 552, reserved = 32;
constexpr uint32_t data_start = reserved + 2 * fat_sectors;
static_assert(fat_sectors * 128 >= esp_sectors - data_start + 2);
static_assert(esp_sectors - data_start + 2 >= 65527);

static void require(bool ok, const string &why) {
    if (!ok) throw std::runtime_error(why);
}

static Bytes read_file(const fs::path &path, size_t maximum = size_t(esp_sectors) * sector) {
    require(fs::is_regular_file(fs::symlink_status(path)), "expected a regular file: " + path.string());
    auto size = fs::file_size(path);
    require(size <= maximum, "file exceeds install image capacity: " + path.string());
    Bytes result(size);
    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char *>(result.data()), result.size());
    require(bool(input), "cannot read " + path.string());
    return result;
}

static void write_file(const fs::path &path, const Bytes &data) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char *>(data.data()), data.size());
    output.close();
    require(bool(output), "cannot write " + path.string());
}

static void append(Bytes &b, const Bytes &tail) {
    b.insert(b.end(), tail.begin(), tail.end());
}
static Bytes text_bytes(const string &s) { return Bytes(s.begin(), s.end()); }

static Bytes named_entry(std::string_view name, std::string_view alias, uint8_t flags,
                         uint32_t first, uint32_t size = 0) {
    require(alias.size() == 11, "invalid FAT short name");
    Bytes entry(sector);
    auto length = zos_fat_entry(uintptr_t(entry.data()), uintptr_t(name.data()), name.size(),
                                uintptr_t(alias.data()), flags, first, size);
    require(length && length <= entry.size(), "invalid FAT directory entry");
    entry.resize(length);
    return entry;
}

static Bytes display_boot_image(Bytes image, const Bytes &shim, const Bytes &loader) {
    require(zos_display_image(uintptr_t(image.data()), image.size(), uintptr_t(shim.data()), shim.size(),
                              uintptr_t(loader.data()), loader.size()), "invalid or full Limine EFI boot image");
    return image;
}

class SystemVolume {
public:
    Bytes volume = Bytes(esp_sectors * sector);
    uint32_t identity_offset = 0, kernel_lba = 0, kernel_size = 0;
    std::array<uint8_t, 32> kernel_digest{};

    SystemVolume() {
        require(zos_volume_start(uintptr_t(volume.data()), volume.size()), "invalid system volume");
    }
    static size_t offset(uint32_t cluster) { return (data_start + cluster - 2) * sector; }
    uint32_t allocate(size_t size, const uint8_t *content = nullptr) {
        auto first = zos_volume_allocate(size, uintptr_t(content));
        require(first != 0, "boot assets exceed the installed system partition capacity");
        return first;
    }
    void finish() {
        require(zos_volume_finish(), "invalid system volume metadata");
    }
};

static SystemVolume make_volume(const fs::path &stage, const Bytes &inter_license,
                                const Bytes &zig_license, const Bytes &rtw_license,
                                const Bytes &rtl_firmware_license, const Bytes &loader, const Bytes &bootstrap,
                                const Bytes &kernel) {
    SystemVolume disk;
    enum Id { root, zapps, efi, efi_boot, boot, limine, total };
    struct Directory { Id parent; string name, alias; uint32_t cluster; Bytes entries; };
    Directory dirs[total] = {
        {root, "", "", 0, {}}, {root, "zapps", "ZAPPS      ", 0, {}},
        {root, "efi", "EFI        ", 0, {}}, {efi, "boot", "BOOT       ", 0, {}},
        {root, "boot", "BOOT       ", 0, {}}, {boot, "limine", "LIMINE     ", 0, {}}
    };
    // Preserve the directory layout the installed store expects on existing disks.
    dirs[root].cluster = disk.allocate(0);
    dirs[zapps].cluster = disk.allocate(9 * sector);
    for (int i = efi; i < total; ++i) dirs[i].cluster = disk.allocate(0);
    append(dirs[root].entries, named_entry("", "ZOMBIEOS   ", 8, 0));
    for (int i = zapps; i < total; ++i) {
        auto &dir = dirs[i];
        auto &parent = dirs[dir.parent];
        append(parent.entries, named_entry(dir.name, dir.alias, 16, dir.cluster));
        append(dir.entries, named_entry("", ".          ", 16, dir.cluster));
        append(dir.entries, named_entry("", "..         ", 16, dir.parent == root ? 0 : parent.cluster));
    }
    auto file = [&](Id parent, const string &name, const string &alias, const Bytes &data) {
        const uint32_t cluster = disk.allocate(data.size(), data.data());
        append(dirs[parent].entries, named_entry(name, alias, 32, cluster, data.size()));
        return cluster;
    };
    file(efi_boot, "BOOTX64.EFI", "BOOTX64 EFI", bootstrap.empty() ? loader : bootstrap);
    if (!bootstrap.empty()) file(efi_boot, "LIMINE.EFI", "LIMINE  EFI", loader);
    file(boot, "inter.txt", "INTER   TXT", inter_license);
    file(boot, "zig.txt", "ZIG     TXT", zig_license);
    file(boot, "rtw88.txt", "RTW88   TXT", rtw_license);
    file(boot, "rtlfw.txt", "RTLFW   TXT", rtl_firmware_license);
    require(kernel.size() >= sector, "invalid staged kernel size");
    const uint32_t kernel_cluster = file(boot, "kernel.elf", "KERNEL  ELF", kernel);
    disk.kernel_lba = esp_start + disk.offset(kernel_cluster) / sector;
    disk.kernel_size = kernel.size();
    sha256 hash;
    zos_sha256_init(&hash);
    zos_sha256_update(&hash, kernel.data(), kernel.size());
    zos_sha256_finish(&hash, disk.kernel_digest.data());
    const string prefix = "timeout: 0\n\n/ZombieOS\n    protocol: limine\n"
                          "    path: boot():/boot/kernel.elf\n    cmdline: zos-installed-v1=";
    const uint32_t identity_cluster = file(limine, "limine.conf", "LIMINE~1CON",
                                            text_bytes(prefix + string(32, '0') + "\n"));
    disk.identity_offset = disk.offset(identity_cluster) + prefix.size();
    const fs::path assets = stage / "boot/limine";
    file(limine, "limine-bios.sys", "LIMINE~1SYS", read_file(assets / "limine-bios.sys"));
    file(limine, "LICENSE", "LICENSE    ", read_file(assets / "LICENSE"));
    file(limine, "3RDPARTY.MD", "3RDPARTYMD ", read_file(assets / "3RDPARTY.md"));
    file(limine, "PROTOCOL-LICENSE", "PROTOC~1   ", read_file(assets / "PROTOCOL-LICENSE"));
    file(limine, "ZSHARP-LICENSE", "ZSHARP~1   ", read_file(assets / "ZSHARP-LICENSE"));
    for (const auto &dir : dirs) {
        require(dir.entries.size() <= (dir.cluster == dirs[zapps].cluster ? 9u : 1u) * sector,
                "installed directory is full: " + dir.name);
        std::copy(dir.entries.begin(), dir.entries.end(), disk.volume.begin() + disk.offset(dir.cluster));
    }
    disk.finish();
    return disk;
}

class TempDirectory {
public:
    fs::path path;
    explicit TempDirectory(const fs::path &parent) {
        string pattern = (parent / ".zos-layout-XXXXXXXX").string();
        require(mkdtemp(pattern.data()) != nullptr, "cannot create temporary install staging directory");
        path = pattern;
    }
    ~TempDirectory() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

static void install_bios(const fs::path &stage, const fs::path &image) {
    const fs::path program = stage.parent_path() / "limine";
    require(fs::is_regular_file(fs::symlink_status(program)), "expected staged limine host executable");
    const pid_t child = fork();
    require(child >= 0, "cannot start limine");
    if (child == 0) {
        execl(program.c_str(), program.c_str(), "bios-install", image.c_str(), "1", static_cast<char *>(nullptr));
        _exit(127);
    }
    int status;
    pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "limine bios-install failed");
}

static Bytes make_payload(const fs::path &stage, const fs::path &work, SystemVolume &system) {
    Bytes raw(disk_sectors * sector);
    require(zos_partition_tables(uintptr_t(raw.data()), raw.size()), "invalid disk template");
    std::copy(system.volume.begin(), system.volume.end(), raw.begin() + esp_start * sector);
    Bytes().swap(system.volume);
    const fs::path image = work / "install-template.img";
    write_file(image, raw);
    install_bios(stage, image);
    std::ifstream source(image, std::ios::binary);
    source.read(reinterpret_cast<char *>(raw.data()), esp_start * sector);
    require(bool(source), "limine returned a truncated template");
    // Compact the template in place once Limine has updated its boot sectors.
    const auto used = zos_pack_install(uintptr_t(raw.data()), raw.size(), system.kernel_lba,
                                       system.kernel_size, uintptr_t(system.kernel_digest.data()),
                                       system.identity_offset);
    require(used && used <= raw.size(), "invalid install payload");
    raw.resize(used);
    return raw;
}

static void stage_layout(const fs::path &given_stage, const fs::path &native, const Bytes &bootstrap,
                         const Bytes &kernel) {
    const fs::path stage = fs::canonical(given_stage);
    for (auto subdir : {"boot", "boot/limine", "EFI", "EFI/BOOT"})
        require(fs::is_directory(fs::symlink_status(stage / subdir)), "expected staged directory: " + string(subdir));
    struct Output { const char *filename; const char *destination; bool remove = false; };
    std::vector<Output> outputs = {
        {"inter.txt", "boot/inter.txt"}, {"zig.txt", "boot/zig.txt"},
        {"rtw88.txt", "boot/rtw88.txt"},
        {"rtlfw.txt", "boot/rtlfw.txt"}, {"kernel.elf", "boot/kernel.elf"},
        {"install.bin", "boot/install.bin"}, {"limine.conf", "boot/limine/limine.conf"},
        {"preload.bin", "boot/preload.bin", true}
    };
    if (!bootstrap.empty()) {
        outputs.push_back({"bootstrap", "EFI/BOOT/BOOTX64.EFI"});
        outputs.push_back({"limine.efi", "EFI/BOOT/LIMINE.EFI"});
        outputs.push_back({"uefi-cd", "boot/limine/limine-uefi-cd.bin"});
    }
    for (const auto &output : outputs) {
        auto status = fs::symlink_status(stage / output.destination);
        require(!fs::exists(status) || fs::is_regular_file(status),
                "expected regular staged output: " + string(output.destination));
    }
    Bytes live = read_file(stage / "boot/limine/limine.conf");
    const Bytes old_preload = text_bytes("    module_path: boot():/boot/preload.bin\n");
    const Bytes installer = text_bytes("    module_path: boot():/boot/install.bin\n");
    if (live.size() >= old_preload.size() && std::equal(old_preload.rbegin(), old_preload.rend(), live.rbegin()))
        live.resize(live.size() - old_preload.size());
    if (live.size() < installer.size() || !std::equal(installer.rbegin(), installer.rend(), live.rbegin()))
        append(live, installer);
    const Bytes inter = read_file(native / "font/LICENSE-Inter"), zig = read_file(native / "tls/LICENSE-Zig");
    const Bytes rtw = read_file(native / "licenses/rtw88.txt");
    Bytes rtl_firmware = read_file(native / "firmware/realtek/LICENCE.rtl_bt");
    append(rtl_firmware, text_bytes("\nRTL8851B WLAN firmware\n"));
    append(rtl_firmware, read_file(native / "firmware/realtek/LICENCE.rtlwifi_firmware.txt"));
    const auto efi = stage / "EFI/BOOT";
    const Bytes loader = read_file(efi / (fs::exists(efi / "LIMINE.EFI") ? "LIMINE.EFI" : "BOOTX64.EFI"));
    SystemVolume system = make_volume(stage, inter, zig, rtw, rtl_firmware, loader, bootstrap, kernel);
    TempDirectory work(stage.parent_path());
    if (!bootstrap.empty()) {
        write_file(work.path / "uefi-cd", display_boot_image(read_file(stage / "boot/limine/limine-uefi-cd.bin"),
                                                            bootstrap, loader));
        write_file(work.path / "limine.efi", loader);
        write_file(work.path / "bootstrap", bootstrap);
    }
    write_file(work.path / "inter.txt", inter);
    write_file(work.path / "zig.txt", zig);
    write_file(work.path / "rtw88.txt", rtw);
    write_file(work.path / "rtlfw.txt", rtl_firmware);
    write_file(work.path / "kernel.elf", kernel);
    write_file(work.path / "install.bin", make_payload(stage, work.path, system));
    write_file(work.path / "limine.conf", live);
    // A second build can reuse an existing stage. Retain each original until
    // publication succeeds, including the configuration that activates the modules.
    for (const auto &output : outputs) {
        const fs::path destination = stage / output.destination;
        if (!fs::exists(destination)) continue;
        const fs::path backup = work.path / (string(output.filename) + ".old");
        std::error_code ec;
        fs::create_hard_link(destination, backup, ec);
        if (ec) fs::copy_file(destination, backup);
    }
    size_t published = 0;
    try {
        for (const auto &output : outputs) {
            if (output.remove) fs::remove(stage / output.destination);
            else fs::rename(work.path / output.filename, stage / output.destination);
            ++published;
        }
    } catch (...) {
        while (published > 0) {
            const auto &output = outputs[--published];
            const fs::path backup = work.path / (string(output.filename) + ".old");
            if (fs::exists(backup)) fs::rename(backup, stage / output.destination);
            else fs::remove(stage / output.destination);
        }
        throw;
    }
}

int main(int argc, char **argv) {
    try {
        require(argc == 5, "usage: install-image STAGE NATIVE DISPLAY-BOOTSTRAP KERNEL-WITH-ASSETS");
        stage_layout(argv[1], argv[2], read_file(argv[3]), read_file(argv[4]));
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "ZombieOS: " << error.what() << '\n';
        return 1;
    }
}
