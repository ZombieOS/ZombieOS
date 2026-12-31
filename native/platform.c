/* Map PCI register windows for the Z# USB and NVMe drivers. The physical
 * NVMe path also checks whether the controller can use identity DMA. */
#include "zsharp_kernel_runtime.h"
#include <limine.h>
#include "rtl8821ce.h"
#include "rtl8821ce_fw.h"
#include "rtl8821ce_pcie.h"
#include "rtl8851be.h"
#include "rtl8851be_pci.h"
#include "rtl8851be_device.h"
#include "idle.h"

#define PAGE_BYTES 4096u
#define PAGE_ENTRIES 512u
#define PRESENT 1ull
#define WRITABLE 2ull
#define NO_EXECUTE (1ull << 63)
#define INTEL_600_XHCI_ID 0x7ae08086u
#define INTEL_600_XHCI_CONFIG 0x8000a000u /* segment 0, D20:F0 */
#define INTEL_600_XHCI_BAR_BYTES 65536u
#define PCI_COMMAND 0x04
#define BAR_LOW 0x10
#define BAR_HIGH 0x14
#define PCI_ADDRESS 0xcf8
#define PCI_DATA 0xcfc

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request image_address = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID
};

struct map_tables {
    uint64_t pdpt[PAGE_ENTRIES], pd[PAGE_ENTRIES], pt[PAGE_ENTRIES];
} __attribute__((aligned(PAGE_BYTES)));
static struct map_tables table_pool[8];
static unsigned used_tables;

static uint32_t pci_read(uint32_t address, unsigned reg) {
    zk_io_write32(PCI_ADDRESS, address | reg);
    return zk_io_read32(PCI_DATA);
}

static void pci_write(uint32_t address, unsigned reg, uint32_t value) {
    zk_io_write32(PCI_ADDRESS, address | reg);
    zk_io_write32(PCI_DATA, value);
}

/* Never echo a 32-bit PCI status register's write-one-to-clear flags. */
static void pci_command(uint32_t address, uint16_t flags) {
    zk_io_write32(PCI_ADDRESS, address | PCI_COMMAND);
    zk_io_write16(PCI_DATA, flags);
}

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static bool memory_map_allows(uint64_t start, uint64_t size, bool table) {
    uint64_t end = start + size;
    if (end < start) return false;
    uintptr_t count = zk_boot_memory_map_count();
    for (uintptr_t i = 0; i < count; i++) {
        uint64_t base = zk_boot_memory_map_base(i);
        uint64_t limit = base + zk_boot_memory_map_length(i);
        if (limit < base) return false;
        if (limit <= start || base >= end) continue;
        uint64_t type = zk_boot_memory_map_type(i);
        if (table) {
            if (type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE &&
                base <= start && end <= limit) return true;
        } else if (type != LIMINE_MEMMAP_RESERVED) {
            return false;
        }
    }
    return !table;
}

/* Validate CR3 and select an actually uncacheable PAT slot on this CPU. */
static volatile uint64_t *page_root(uint64_t *uc_flags, uint64_t *physical_mask) {
    uint64_t cr3, cr4;
    uint32_t a, b, c, d;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (cr4 & (1u << 12)) return 0; /* Five-level tables need another layer. */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u));
    if (!(d & (1u << 16))) return 0;   /* PAT */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
    if (a < 0x80000008u) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u));
    if (!(d & (1u << 20)) || !(read_msr(0xc0000080) & (1u << 11))) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008u));
    unsigned bits = a & 0xffu;
    if (bits < 32 || bits > 52) return 0;
    *physical_mask = (1ull << bits) - 1;
    uint64_t root = cr3 & *physical_mask & ~(uint64_t)(PAGE_BYTES - 1);
    if (!memory_map_allows(root, PAGE_BYTES, true)) return 0;
    uint64_t pat = read_msr(0x277);
    for (unsigned i = 0; i < 8; i++) {
        if (((pat >> (8 * i)) & 0xffu) == 0) {
            *uc_flags = ((i & 1) << 3) | ((i & 2) << 3) | ((i & 4) << 5);
            return (volatile uint64_t *)(zk_boot_direct_map_offset() + root);
        }
    }
    return 0;
}

static uintptr_t map_window(uint64_t base, uint64_t bytes, bool writable, bool require_mmio) {
    uint64_t uc_flags, physical_mask;
    volatile uint64_t *root = page_root(&uc_flags, &physical_mask);
    if (used_tables >= sizeof(table_pool) / sizeof(table_pool[0])) return 0;
    struct map_tables *tables = &table_pool[used_tables];
    if (!root || !image_address.response || bytes < PAGE_BYTES ||
        bytes > PAGE_ENTRIES * PAGE_BYTES ||
        (bytes & (bytes - 1)) || (base & (bytes - 1)) || !base ||
        base > physical_mask - (bytes - 1) || (require_mmio && !memory_map_allows(base, bytes, false)))
        return 0;
    uint64_t tables_phys = (uintptr_t)tables - image_address.response->virtual_base
                           + image_address.response->physical_base;
    if (tables_phys & (PAGE_BYTES - 1)) return 0;

    /* Take an entirely unoccupied upper-half PML4 slot. No identity alias,
     * existing mappings, large pages or global PTEs are replaced. Boot is
     * single-core, with interrupts disabled throughout this operation. */
    for (unsigned slot = 384; slot < 496; slot++) {
        if (root[slot] != 0) continue;
        uintptr_t virt = 0xffff000000000000ull | ((uintptr_t)slot << 39);
        size_t pages = bytes / PAGE_BYTES;
        for (size_t p = 0; p < pages; p++) {
            tables->pt[p] = (base + p * PAGE_BYTES) | PRESENT | (writable ? WRITABLE : 0) | uc_flags | NO_EXECUTE;
        }
        tables->pd[0] = (tables_phys + 2 * PAGE_BYTES) | PRESENT | WRITABLE | NO_EXECUTE;
        tables->pdpt[0] = (tables_phys + PAGE_BYTES) | PRESENT | WRITABLE | NO_EXECUTE;
        __asm__ volatile("" ::: "memory");
        root[slot] = tables_phys | PRESENT | WRITABLE | NO_EXECUTE;
        for (size_t p = 0; p < pages; p++) {
            uintptr_t page = virt + p * PAGE_BYTES;
            __asm__ volatile("invlpg (%0)" : : "r"(page) : "memory");
        }
        ++used_tables;
        return virt;
    }
    return 0;
}

static uintptr_t map_bar(uint64_t base, uint64_t bytes, bool writable) {
    return map_window(base, bytes, writable, true);
}

/* Only a writable mapping carries the ownership grant in bit zero. */
static bool dma_identity_available(uint32_t config, bool require_amd_ivrs);
static bool xhci_legacy_handoff(uint64_t base);
static uint64_t firmware_xhci_extent(uint32_t config, uint32_t id, uint64_t base);

/* Assigned BAR0 sizes on the B850M MAX GAMING WIFI. Match the measured
 * subsystem and revision before using its resource size, and always take
 * the assigned base from PCI. Firmware may still own an active controller. */
static uint32_t amd_xhci_span(uint32_t id, uint32_t subsystem, uint8_t revision) {
    switch (id) {
    case 0x43fc1022:
        return subsystem == 0x11421b21 && revision == 1 ? 32768 : 0;
    case 0x15b61022:
    case 0x15b71022:
    case 0x15b81022:
        return subsystem == 0x88771043 && revision == 0 ? 1048576 : 0;
    default:
        return 0;
    }
}

uintptr_t zos_map_xhci(uint32_t config, uintptr_t *span) {
    static uint32_t installed[4];
    static unsigned count;
    if (!span) return 0;
    *span = 0;
    if (count == sizeof(installed) / sizeof(installed[0])) return 0;
    for (unsigned i = 0; i < count; ++i)
        if (installed[i] == config) return 0;
    /* Read the PCI selectors and identity before considering any state change. */
    if ((config & 0xff0000ffu) != 0x80000000u ||
        (pci_read(config, 8) >> 8) != 0x0c0330 ||
        ((pci_read(config, 0xc) >> 16) & 0x7f) != 0) return 0;
    uint32_t id = pci_read(config, 0);
    uint32_t amd_bytes = amd_xhci_span(id, pci_read(config, 0x2c), (uint8_t)pci_read(config, 8));
    uint32_t low = pci_read(config, BAR_LOW);
    if ((low & 7) != 4 && (low & 7) != 0) return 0;
    uint32_t high = (low & 7) == 4 ? pci_read(config, BAR_HIGH) : 0;
    uint64_t base = ((uint64_t)high << 32) | (low & ~15u);
    uint16_t command = (uint16_t)pci_read(config, PCI_COMMAND);
    if (!base || (base & (PAGE_BYTES-1)) || !memory_map_allows(base,PAGE_BYTES,false)) return 0;
    uint64_t reported = firmware_xhci_extent(config,id,base);
    if (reported || amd_bytes || (id == INTEL_600_XHCI_ID && config == INTEL_600_XHCI_CONFIG)) {
        uint64_t bytes = reported ? reported : amd_bytes ? amd_bytes : INTEL_600_XHCI_BAR_BYTES;
        if (bytes > PAGE_ENTRIES * PAGE_BYTES) bytes = PAGE_ENTRIES * PAGE_BYTES;
        bool active = dma_identity_available(config, amd_bytes != 0);
        if (!(command & 2u) && (!active || (command & 4u))) return 0;
        uintptr_t mapping = map_bar(base, bytes, active);
        if (!mapping) return 0;
        if (!(command & 2u)) {
            pci_command(config, command | 2u);
            if (!(pci_read(config, PCI_COMMAND) & 2u)) return 0;
        }
        *span = bytes | (active ? 1u : 0u);
        installed[count++] = config;
        if (reported) {
            zk_serial_write("ZOS_XHCI_EFI_BAR config="); zk_serial_number(config);
            zk_serial_write(" bytes="); zk_serial_number(reported); zk_serial_write("\n");
        }
        if (!active) zk_serial_write("ZOS_XHCI_DMA_UNAVAILABLE\n");
        else if (reported && !amd_bytes && id != INTEL_600_XHCI_ID)
            zk_serial_write("ZOS_XHCI_MMIO_FIRMWARE\n");
        else zk_serial_write(amd_bytes ? "ZOS_AMD_XHCI_MMIO\n" : "ZOS_INTEL_XHCI_MMIO\n");
        return mapping;
    }
    /* Class 0C:03:30 defines the register interface on every PCI vendor.
     * Size the assigned BAR using PCI's mask protocol. If firmware has a
     * live decoder, take its legacy semaphore before interrupting MMIO.
     * Never change the bus-master bit while firmware rings may be active. */
    if (!dma_identity_available(config,false)) {
        zk_serial_write("ZOS_XHCI_DMA_UNAVAILABLE\n");
        return 0;
    }
    if ((command & 2u) ? !xhci_legacy_handoff(base) : (command & 4u) != 0) return 0;
    pci_command(config, command & ~(uint16_t)2);
    if (pci_read(config, PCI_COMMAND) & 2u) return 0;
    bool wide = (low & 7u) == 4u;
    pci_write(config, BAR_LOW, UINT32_MAX);
    if (wide) pci_write(config, BAR_HIGH, UINT32_MAX);
    uint32_t mask_low = pci_read(config, BAR_LOW);
    uint32_t mask_high = wide ? pci_read(config, BAR_HIGH) : UINT32_MAX;
    if (wide) pci_write(config, BAR_HIGH, high);
    pci_write(config, BAR_LOW, low);
    if (pci_read(config,BAR_LOW) != low || (wide && pci_read(config,BAR_HIGH) != high)) {
        pci_command(config,command & ~(uint16_t)6);
        zk_serial_write("ZOS_XHCI_BAR_RESTORE_FAILED\n");
        return 0;
    }
    pci_command(config, command);
    uint64_t size_mask = ((uint64_t)mask_high << 32) | (mask_low & ~15u);
    uint64_t size = ~size_mask + 1;
    if (!(mask_low & ~15u) && (!wide || !mask_high)) return 0;
    if (size < PAGE_BYTES || (size & (size-1)) || (base & (size-1))) return 0;
    /* The current page-table window covers two MiB. Keep offset checks in
     * the Z# driver even when a larger hardware aperture is assigned. */
    if (size > PAGE_ENTRIES * PAGE_BYTES) size = PAGE_ENTRIES * PAGE_BYTES;
    uintptr_t mapping = map_bar(base,size,true);
    if (!mapping) {
        zk_serial_write("ZOS_XHCI_MAP_REJECTED\n");
        return 0;
    }
    /* The controller's known BAR now has a bounded, supervisor-only mapping.
     * The Z# driver allocates trusted DMA structures before starting rings. */
    pci_command(config, command | 2);
    if (!(pci_read(config, PCI_COMMAND) & 2u)) return 0;
    *span = size | 1u;
    installed[count++] = config;
    zk_serial_write("ZOS_XHCI_MMIO bytes=");
    zk_serial_number(size);
    zk_serial_write("\n");
    return mapping;
}

/* The base-revision-3 Limine RSDP points to physical memory. A one-page
 * supervisor-only window lets us read firmware tables outside the direct
 * map. Never disable a platform's DMA isolation to initialize a device. */
struct firmware_window {
    uintptr_t va;
    uint64_t *pte;
    uint64_t phys, flags, phys_mask;
};

/* Boot-time firmware reads run serially on the bootstrap processor. */
static struct firmware_window firmware;

static const uint8_t *firmware_byte(struct firmware_window *w, uint64_t address) {
    uint64_t page = address & ~UINT64_C(4095);
    if (!address || (w->va && (address & ~w->phys_mask))) return 0;
    if (!w->va) {
        uint64_t flags;
        if (!page_root(&flags, &w->phys_mask) || (address & ~w->phys_mask)) return 0;
        /* Firmware and remapper register reads are uncached. */
        w->va = map_window(page, PAGE_BYTES, false, false);
        if (!w->va) return 0;
        w->pte = table_pool[used_tables - 1].pt;
        w->flags = PRESENT | NO_EXECUTE | flags;
        w->phys = page;
    }
    if (page != w->phys) {
        *w->pte = page | w->flags;
        __asm__ volatile("invlpg (%0)" :: "r"(w->va) : "memory");
        w->phys = page;
    }
    return (const uint8_t *)(w->va + (address & 4095));
}

/* Before sizing a live BAR, use only its guaranteed prefix: PORTSC1 is at
 * CAPLENGTH + 0x400, so a compliant power-of-two aperture occupies at least
 * 2 KiB. Base alignment alone cannot establish the actual PCI allocation.
 * This transient mapping is shared with ACPI; restore its read-only PTE
 * after writing the OS-owned byte (xHCI 1.2, section 7.1). */
static bool xhci_legacy_handoff(uint64_t base) {
    const uint8_t *p = firmware_byte(&firmware,base);
    if (!p) return false;
    uint32_t header = *(const volatile uint32_t *)p;
    if ((header & 255u) < 0x20 || (header & 3u) ||
        (header >> 16) < 0x90 || (header >> 16) >= 0x200) return false;
    p = firmware_byte(&firmware,base + 0x10);
    if (!p) return false;
    unsigned offset = (*(const volatile uint32_t *)p >> 16) * 4;
    for (unsigned seen = 0; offset; ++seen) {
        if (seen == 256 || offset < 0x20 || offset > 2048 - 4) return false;
        p = firmware_byte(&firmware,base + offset);
        if (!p) return false;
        uint32_t cap = *(const volatile uint32_t *)p;
        if (!cap || cap == UINT32_MAX) return false;
        if ((uint8_t)cap == 1) {
            if (!(cap & (1u << 16))) return true;
            *firmware.pte |= WRITABLE;
            __asm__ volatile("invlpg (%0)" :: "r"(p) : "memory");
            ((volatile uint8_t *)p)[3] |= 1;
            *firmware.pte &= ~(uint64_t)WRITABLE;
            __asm__ volatile("invlpg (%0)" :: "r"(p) : "memory");
            for (unsigned ms = 0; ms <= 2000; ++ms) {
                p = firmware_byte(&firmware,base + offset);
                if (!p) return false;
                if ((*(const volatile uint32_t *)p & 0x01010000u) == 0x01000000u) return true;
                if (ms != 2000) zk_time_sleep_ms(1);
            }
            return false;
        }
        unsigned next = (cap >> 8) & 255u;
        if (!next) break;
        offset += next * 4;
    }
    return true;
}

static bool fw_read(struct firmware_window *w, uint64_t where, unsigned n, uint64_t *value) {
    if (n > 8 || where > UINT64_MAX - n) return false;
    *value = 0;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *p = firmware_byte(w, where + i);
        if (!p) return false;
        *value |= (uint64_t)*p << (i * 8);
    }
    return true;
}
static bool checksum(struct firmware_window *w, uint64_t a, uint64_t n) {
    if (n > 65536 || a > UINT64_MAX - n) return false;
    uint8_t sum = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint8_t *p = firmware_byte(w, a + i);
        if (!p) return false;
        sum += *p;
    }
    return sum == 0;
}

/* x64 EFI_SYSTEM_TABLE supplies physical configuration-table pointers with
 * the requested Limine base revision 3. Read these through the same bounded
 * read-only firmware window as SMBIOS and ACPI. See native/uefi/display.zig. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_efi_system_table_request efi_system = {.id = LIMINE_EFI_SYSTEM_TABLE_REQUEST_ID};

static uint64_t boot_report_address(void) {
    if (!efi_system.response || !efi_system.response->address) return 0;
    uintptr_t table = (uintptr_t)efi_system.response->address;
    uint64_t signature, entries, config;
    if (table > UINTPTR_MAX - 120 || !fw_read(&firmware, table, 8, &signature) ||
        signature != UINT64_C(0x5453595320494249) || !fw_read(&firmware, table + 104, 8, &entries) ||
        entries > 1024 || !fw_read(&firmware, table + 112, 8, &config) ||
        !config || config > UINTPTR_MAX - entries * 24) return 0;
    for (uint64_t i = 0; i < entries; ++i) {
        uint64_t guid_lo, guid_hi, address;
        uint64_t at = config + i * 24;
        if (!fw_read(&firmware, at, 8, &guid_lo) || guid_lo != UINT64_C(0x446639c14277c21e) ||
            !fw_read(&firmware, at + 8, 8, &guid_hi) || guid_hi != UINT64_C(0x526e73d7991cb4a2)) continue;
        if (fw_read(&firmware, at + 16, 8, &address) && address <= UINTPTR_MAX - 16) return address;
        return 0;
    }
    return 0;
}

static bool read_display_report(uint32_t result[3]) {
    uint64_t address = boot_report_address(), version, values[3];
    if (!address || !fw_read(&firmware,address,4,&version) || (version != 1 && version != 2)) return false;
    for (unsigned k = 0; k < 3; ++k)
        if (!fw_read(&firmware,address + 4 + k * 4,4,&values[k]) || values[k] > 65535) return false;
    for (unsigned k = 0; k < 3; ++k) result[k] = (uint32_t)values[k];
    return true;
}

static uint64_t report_xhci_extent(struct firmware_window *w, uint64_t report,
                                   uint32_t config, uint32_t id, uint64_t base) {
    uint64_t version, bytes, count, result = 0;
    if (!report || report > UINT64_MAX - 120 || !fw_read(w,report,4,&version) || version != 2 ||
        !fw_read(w,report+16,4,&bytes) || bytes != 120 ||
        !fw_read(w,report+20,4,&count) || count > 4) return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t at = report + 24 + i * 24, address, device, original, size;
        if (!fw_read(w,at,4,&address)) return 0;
        if (address != config) continue;
        if (result || !fw_read(w,at+4,4,&device) || device != id ||
            !fw_read(w,at+8,8,&original) || original != base ||
            !fw_read(w,at+16,8,&size) || size < PAGE_BYTES || (size & (size-1)) ||
            !base || (base & (size-1)) || base > UINT64_MAX - (size-1)) return 0;
        result = size;
    }
    return result;
}

static uint64_t firmware_xhci_extent(uint32_t config, uint32_t id, uint64_t base) {
    return report_xhci_extent(&firmware,boot_report_address(),config,id,base);
}

uint32_t zos_firmware_display_info(unsigned field) {
    static bool checked, found;
    static uint32_t values[3];
    if (!checked) {
        found = read_display_report(values);
        checked = true;
    }
    return found && field < 3 ? values[field] : UINT32_MAX;
}

/* SMBIOS Type 22 is a static inventory record. Its design capacity is
 * unrelated to the current state of charge. Base revision 3 supplies
 * physical entry points, so use the same read-only firmware mapping as ACPI. */
enum { POWER_UNKNOWN, POWER_BATTERY_LISTED, POWER_DESKTOP };

static uint32_t power_in_table(struct firmware_window *w, uint64_t table, uint64_t bytes) {
    if (!table || bytes < 6 || table > UINT64_MAX - bytes) return POWER_UNKNOWN;
    /* SMBIOS 3 provides an upper bound, not the actual used length. */
    if (bytes > 1024 * 1024) bytes = 1024 * 1024;
    uint32_t inventory = POWER_UNKNOWN;
    for (uint64_t pos = 0; bytes - pos >= 6;) {
        uint64_t type, length, value;
        if (!fw_read(w, table + pos, 1, &type) || !fw_read(w, table + pos + 1, 1, &length) ||
            length < 4 || length > bytes - pos - 2) return POWER_UNKNOWN;
        uint64_t chassis = 0;
        if (type == 3 && length >= 9 && !fw_read(w, table + pos + 5, 1, &chassis))
            return POWER_UNKNOWN;
        pos += length;
        bool previous_nul = false;
        for (;;) {
            if (pos == bytes || !fw_read(w, table + pos, 1, &value)) return POWER_UNKNOWN;
            pos++;
            if (!value && previous_nul) break;
            previous_nul = !value;
        }
        /* Version 2.1's original portable battery record was 16 bytes. */
        if (type == 22 && length >= 0x10) inventory |= POWER_BATTERY_LISTED;
        chassis &= 0x7f;  /* Bit 7 indicates a chassis lock. */
        if ((chassis >= 3 && chassis <= 7) || chassis == 13) inventory |= POWER_DESKTOP;
        if (type == 127) return inventory;
    }
    return POWER_UNKNOWN;
}

static uint32_t power_at_entry(struct firmware_window *w, uint64_t entry, bool wide) {
    uint64_t signature, length, table, bytes;
    if (!entry || entry > UINT64_MAX - 64 ||
        !fw_read(w, entry, wide ? 5 : 4, &signature) ||
        signature != (wide ? UINT64_C(0x5f334d535f) : UINT64_C(0x5f4d535f)) ||
        !fw_read(w, entry + (wide ? 6 : 5), 1, &length) ||
        length < (wide ? 24u : 31u) || length > 64 || !checksum(w, entry, length)) return POWER_UNKNOWN;
    if (!wide && (!fw_read(w, entry + 16, 5, &signature) ||
                  signature != UINT64_C(0x5f494d445f) || !checksum(w, entry + 16, 15))) return POWER_UNKNOWN;
    if (!fw_read(w, entry + (wide ? 12 : 22), wide ? 4 : 2, &bytes) ||
        !fw_read(w, entry + (wide ? 16 : 24), wide ? 8 : 4, &table)) return POWER_UNKNOWN;
    return power_in_table(w, table, bytes);
}

uint32_t zos_firmware_power(void) {
    static bool checked;
    static uint32_t result;
    if (!checked) {
        checked = true;
        result = power_at_entry(&firmware, zk_boot_smbios64_address(), true);
        if (!result) result = power_at_entry(&firmware, zk_boot_smbios32_address(), false);
        if (result & POWER_BATTERY_LISTED) zk_serial_write("ZOS_FIRMWARE_BATTERY_LISTED\n");
    }
    return result;
}

/* Match an endpoint on bus zero or directly behind a verified root port.
 * Explicit scopes for either the endpoint or its upstream PCI subhierarchy
 * take precedence over the segment's INCLUDE_ALL unit. */
static bool select_device_drhd(struct firmware_window *w, uint64_t table,
                               uint64_t length, uint32_t config, uint32_t parent,
                               uint64_t *selected) {
    uint64_t explicit_reg = 0, default_reg = 0;
    unsigned dev = (config >> 11) & 31, fn = (config >> 8) & 7;
    for (uint64_t pos = 48; pos < length;) {
        uint64_t kind, size;
        const uint64_t entry = table + pos;
        if (length - pos < 4 || !fw_read(w,entry,2,&kind) ||
            !fw_read(w,entry+2,2,&size) || size < 4 || size > length-pos)
            return false;
        if (kind == 0) {
            uint64_t flags, segment, reg;
            if (size < 16 || !fw_read(w,entry+4,1,&flags) ||
                !fw_read(w,entry+6,2,&segment) || !fw_read(w,entry+8,8,&reg) ||
                !reg || (reg & 4095) || (!(flags & 1) && size == 16)) return false;
            if (segment == 0) {
                if (flags & 1) {
                    if (default_reg) return false;
                    default_reg = reg;
                }
                for (uint64_t i = 16; i < size;) {
                    uint64_t type, bytes, bus;
                    uint64_t scope = entry+i;
                    if (size-i < 6 || !fw_read(w,scope,1,&type) ||
                        !fw_read(w,scope+1,1,&bytes) || bytes < 6 ||
                        bytes > size-i || (bytes & 1) || type < 1 || type > 5 ||
                        !fw_read(w,scope+5,1,&bus)) return false;
                    if (type == 1 || type == 2) {
                        if (bytes == 6) return false;
                        bool match = false, behind_port = false;
                        for (uint64_t j=6; j<bytes; j+=2) {
                            uint64_t pathdev, pathfn;
                            if (!fw_read(w,scope+j,1,&pathdev) ||
                                !fw_read(w,scope+j+1,1,&pathfn) ||
                                pathdev>31 || pathfn>7) return false;
                            if (j == 6 && parent && bus == 0 &&
                                pathdev == ((parent >> 11) & 31u) && pathfn == ((parent >> 8) & 7u)) {
                                behind_port = true;
                                if (bytes == 8) {
                                    if (type != 2) return false;
                                    match = true;
                                }
                            } else if (((j == 6 && bus == ((config >> 16) & 255u)) ||
                                        (j == 8 && behind_port)) && pathdev == dev && pathfn == fn) {
                                if (type != 1 || bytes != j + 2) return false;
                                match = true;
                            }
                        }
                        if (match) {
                            if (explicit_reg && explicit_reg != reg) return false;
                            explicit_reg = reg;
                        }
                    }
                    i += bytes;
                }
            }
        }
        pos += size;
    }
    *selected = explicit_reg ? explicit_reg : default_reg;
    return *selected != 0;
}

static bool translation_off(struct firmware_window *w, uint64_t reg) {
    if (!reg || (reg & 4095) || !memory_map_allows(reg,PAGE_BYTES,false)) return false;
    const uint8_t *gsts = firmware_byte(w,reg+0x1c);
    return gsts && !(*(const volatile uint32_t *)gsts & (1u<<31));
}

/* AMD IOMMU Specification 48882, sections 3.2, 3.4 and 5.2. Read the
 * IommuEn bit only after matching the firmware address to an enabled PCI
 * capability aperture. Never change the remapper or DMA mappings. */
static bool amd_unit_off(struct firmware_window *w, uint16_t device, uint16_t cap,
                         uint64_t base, uint32_t (*read)(uint32_t,unsigned)) {
    uint32_t config = UINT32_C(0x80000000) | ((uint32_t)device << 8);
    if (!base || (base & 0x3fff) || cap < 0x40 || cap > 0xf4 || (cap & 3) ||
        (read(config,0) & 0xffff) != 0x1022 || (read(config,8) >> 8) != 0x080600 ||
        (read(config,cap) & 0x000700ffu) != 0x0003000fu) return false;
    uint32_t low = read(config,cap+4), high = read(config,cap+8);
    if (!(low & 1) || (((uint64_t)high << 32) | (low & ~UINT32_C(0x3fff))) != base ||
        !memory_map_allows(base,PAGE_BYTES,false)) return false;
    const uint8_t *control = firmware_byte(w,base+0x18);
    return control && !(*(const volatile uint64_t *)control & 1);
}

/* Check every advertised IOMMU rather than infer endpoint ownership across
 * PCI bridges. A unit can appear in both the legacy and extended formats. */
static bool ivrs_all_off(struct firmware_window *w, uint64_t table,
                         uint32_t (*read)(uint32_t,unsigned)) {
    uint64_t length, revision;
    if (!fw_read(w,table+4,4,&length) || length < 48 || !checksum(w,table,length) ||
        !fw_read(w,table+8,1,&revision) || (revision != 1 && revision != 2)) return false;
    bool saw_unit = false;
    for (uint64_t offset=48; offset<length;) {
        uint64_t entry = table+offset, kind, bytes, device, cap, base, segment;
        if (length-offset < 4 || !fw_read(w,entry,1,&kind) || !fw_read(w,entry+2,2,&bytes) ||
            bytes > length-offset) return false;
        /* Other block types, including reserved-memory requirements, need a
         * separate policy. Do not grant direct DMA on an unknown layout. */
        if (kind != 0x10 && kind != 0x11 && kind != 0x40) return false;
        unsigned header = kind == 0x10 ? 24 : 40;
        if (bytes < header || !fw_read(w,entry+4,2,&device) || !fw_read(w,entry+6,2,&cap) ||
            !fw_read(w,entry+8,8,&base) || !fw_read(w,entry+16,2,&segment) || segment ||
            !amd_unit_off(w,device,cap,base,read)) return false;
        for (uint64_t pos=header; pos<bytes;) {
            uint64_t type;
            if (!fw_read(w,entry+pos,1,&type) || type >= 0xc0) return false;
            unsigned size = 4u << (type >> 6);
            if (size > bytes-pos) return false;
            pos += size;
        }
        saw_unit = true;
        offset += bytes;
    }
    return saw_unit;
}

/* Realtek's rtw8821ce PCI table maps both IDs to rtw8821c_hw_spec. */
static bool rtl8821ce_pci_id(uint32_t id) {
    return id == 0xc82110ecu || id == 0xb82110ecu;
}

/* Both Victus adapters sit on dedicated 600-series root ports. Confirm
 * the upstream identity, bridge class and actual bus routing at runtime.
 * An unrecognized path still requires every DRHD to have translation off. */
static uint32_t victus_dma_parent(uint32_t config, uint32_t (*read)(uint32_t,unsigned)) {
    if ((config & 0xff0000ffu) != 0x80000000u) return 0;
    uint32_t endpoint = read(config, 0), port, expected;
    if (endpoint == 0x816810ecu) {
        port = 0x8000e000u; expected = 0x7abe8086u; /* 00:1c.0 Ethernet */
    } else if (rtl8821ce_pci_id(endpoint)) {
        port = 0x8000e700u; expected = 0x7abf8086u; /* 00:1c.7 Wi-Fi */
    } else return 0;
    uint8_t bus = (uint8_t)(config >> 16);
    uint32_t route = read(port, 0x18);
    if (!bus || read(port, 0) != expected || (read(port, 8) >> 16) != 0x0604u ||
        (uint8_t)route != 0 || (uint8_t)(route >> 8) != bus ||
        (uint8_t)(route >> 16) != bus) return 0;
    return port;
}

/* DMAR scopes can name an endpoint directly or via a root port. Extend that
 * resolution to any single-hop PCI route by checking the actual bridge
 * registers. A deeper or ambiguous route requires every unit to be off. */
static uint32_t direct_dma_parent(uint32_t config, uint32_t (*read)(uint32_t,unsigned)) {
    unsigned bus = (config >> 16) & 255;
    if (!bus || (config & 0xff0000ffu) != 0x80000000u) return 0;
    uint32_t owner = 0;
    for (unsigned slot = 0; slot < 32; ++slot) {
        uint32_t first = 0x80000000u | slot << 11;
        if ((uint16_t)read(first,0) == UINT16_MAX) continue;
        unsigned functions = read(first,12) & 0x00800000u ? 8 : 1;
        for (unsigned fn = 0; fn < functions; ++fn) {
            uint32_t port = first | fn << 8;
            if ((read(port,8) >> 16) != 0x0604 || ((read(port,12) >> 16) & 127) != 1) continue;
            uint32_t route = read(port,0x18);
            unsigned sec = (route >> 8) & 255, sub = (route >> 16) & 255;
            if (!sec || bus < sec || bus > sub) continue;
            if ((uint8_t)route || sec != bus || owner) return 0;
            owner = port;
        }
    }
    return owner;
}

static bool dma_identity_available(uint32_t config, bool require_amd_ivrs) {
    struct firmware_window *w = &firmware;
    uint32_t parent = victus_dma_parent(config,pci_read);
    bool root_endpoint = (config & 0xffff00ffu) == 0x80000000u;
    bool saw_dmar = false, saw_ivrs = false;
    uint64_t a = zk_boot_rsdp_address(), revision, root, word, size;
    if (!a) return false;
    if (!fw_read(w, a, 8, &word) || word != UINT64_C(0x2052545020445352) ||
        !checksum(w,a,20) || !fw_read(w,a+15,1,&revision)) return false;
    bool xsdt = false;
    if (revision >= 2) {
        if (!fw_read(w,a+20,4,&size) || size < 36 || size > 4096 ||
            !checksum(w,a,size) || !fw_read(w,a+24,8,&root)) return false;
        xsdt = root != 0;
    }
    if (!xsdt && !fw_read(w,a+16,4,&root)) return false;
    unsigned width = xsdt ? 8 : 4;
    if (!root || !fw_read(w,root,4,&word) || word != (xsdt ? 0x54445358u : 0x54445352u) ||
        !fw_read(w,root+4,4,&size) || size < 36 || (size-36)%width || !checksum(w,root,size))
        return false;
    for (unsigned offset = 36; offset < size; offset += width) {
        uint64_t t, signature, len;
        if (!fw_read(w,root+offset,width,&t) || !t || !fw_read(w,t,4,&signature)) return false;
        if (signature == 0x53525649) { /* IVRS */
            if (saw_dmar || saw_ivrs || !ivrs_all_off(w,t,pci_read)) return false;
            saw_ivrs = true;
            continue;
        }
        if (signature == 0x54524f49 || signature == 0x544f4956)
            return false; /* IORT or VIOT remapping not handled. */
        if (signature != 0x52414d44) continue; /* DMAR */
        if (require_amd_ivrs || saw_ivrs || saw_dmar || !fw_read(w,t+4,4,&len) || len < 48 || !checksum(w,t,len)) return false;
        saw_dmar = true;
        if (!parent && !root_endpoint) parent = direct_dma_parent(config,pci_read);
        if (root_endpoint || parent) {
            uint64_t selected;
            if (!select_device_drhd(w,t,len,config,parent,&selected) || !translation_off(w,selected))
                return false;
            continue;
        }
        bool found_unit = false;
        for (uint64_t j=48; j<len;) {
            uint64_t kind, bytes, reg;
            if (len-j < 4 || !fw_read(w,t+j,2,&kind) || !fw_read(w,t+j+2,2,&bytes) ||
                bytes < 4 || bytes > len-j) return false;
            if (kind == 0) {
                if (bytes < 16 || !fw_read(w,t+j+8,8,&reg) || !translation_off(w,reg)) return false;
                found_unit = true;
            }
            j += bytes;
        }
        if (!found_unit) return false;
    }
    return !require_amd_ivrs || saw_ivrs;
}

/* The B850M's Lexar NQ7A1 is directly on root port 00:01.2. Firmware
 * assigns the secondary bus number. The port identity and routing select
 * the AMD remapper check; only the IVRS inspection can grant DMA. */
static bool b850_lexar_path(uint32_t config, uint32_t (*read)(uint32_t,unsigned)) {
    const uint32_t root_port = 0x80000a00u;
    if ((config & 0xff00ffffu) != 0x80000000u || !(config & 0x00ff0000u) ||
        read(config,0) != 0x10151d97u || read(config,0x2c) != 0x10151d97u ||
        (uint8_t)read(config,8) != 1 || read(root_port,0) != 0x14db1022u ||
        (read(root_port,8) >> 16) != 0x0604u || ((read(root_port,12) >> 16) & 0x7f) != 1) return false;
    uint32_t route = read(root_port,0x18);
    uint8_t bus = (uint8_t)(config >> 16);
    return (uint8_t)route == 0 && (uint8_t)(route >> 8) == bus && (uint8_t)(route >> 16) >= bus;
}

/* Only a local PCI NVM Express controller with a firmware-assigned memory
 * BAR and a usable direct-DMA environment can become an installation target. */
uintptr_t zos_map_nvme(uint32_t config, uintptr_t *unused) {
    (void)unused;
    if ((config & 0xff0000ffu) != 0x80000000u ||
        pci_read(config,8) >> 8 != 0x010802 ||
        ((pci_read(config,12)>>16)&0x7f) != 0) return 0;
    if (!dma_identity_available(0,b850_lexar_path(config,pci_read))) {
        zk_serial_write("ZOS_NVME_DMA_UNAVAILABLE\n");
        return 0;
    }
    uint32_t low = pci_read(config,BAR_LOW);
    if ((low & 7) != 4 && (low & 7) != 0) return 0;
    uint64_t base = low & ~15u;
    if ((low & 7) == 4) base |= (uint64_t)pci_read(config,BAR_HIGH) << 32;
    /* Registers plus the admin and first I/O queue doorbells. The bootstrap
     * only uses single 4-KiB aligned BAR pages in this 8-KiB window. */
    uintptr_t mmio = map_bar(base,8192,true);
    /* Register access is enough to stop an inherited controller. The driver
     * enables bus mastering after installing its own admin queues. */
    if (mmio) pci_command(config,(uint16_t)pci_read(config,PCI_COMMAND) | 2u);
    return mmio;
}

/* RTL8168H registers are in BAR2, RTL8139C+ in BAR1. Neither is an I/O
 * port here. Keep bus mastering off until the driver owns both DMA rings. */
uintptr_t zos_map_rtl_net(uint32_t config, uintptr_t *unused) {
    (void)unused;
    if ((config & 0xff0000ffu) != 0x80000000u ||
        (pci_read(config, 12) >> 16 & 0x7f) ||
        (pci_read(config, 8) >> 8) != 0x020000u) return 0;
    uint32_t id = pci_read(config, 0);
    unsigned bar;
    if (id == 0x816810ecu && (uint8_t)pci_read(config, 8) == 0x16) bar = 0x18;
    else if (id == 0x813910ecu && (uint8_t)pci_read(config, 8) == 0x20) bar = 0x14;
    else return 0;
    uint32_t low = pci_read(config, bar);
    uint64_t base = low & ~15u;
    if ((low & 7u) == 4u) base |= (uint64_t)pci_read(config, bar + 4) << 32;
    else if (low & 7u) return 0;
    if (!base || (base & 255u)) return 0;
    if (!dma_identity_available(config,false)) {
        zk_serial_write("ZOS_RTL_NET_DMA_UNAVAILABLE\n");
        return 0;
    }
    uintptr_t va = map_bar(base & ~UINT64_C(4095), PAGE_BYTES, true);
    if (!va) return 0;
    uint16_t command = (uint16_t)pci_read(config, PCI_COMMAND);
    pci_command(config, (command | 0x402u) & ~4u);
    return va + (base & 4095);
}

static uint8_t wlan_read8(void *base, unsigned offset) {
    return *(volatile uint8_t *)((uintptr_t)base + offset);
}
static uint32_t wlan_read32(void *base, unsigned offset) {
    return *(volatile uint32_t *)((uintptr_t)base + offset);
}
static void wlan_write8(void *base, unsigned offset, uint8_t value) {
    *(volatile uint8_t *)((uintptr_t)base + offset) = value;
}
static void wlan_write16(void *base, unsigned offset, uint16_t value) {
    *(volatile uint16_t *)((uintptr_t)base + offset) = value;
}
static void wlan_write32(void *base, unsigned offset, uint32_t value) {
    *(volatile uint32_t *)((uintptr_t)base + offset) = value;
}
static uint8_t wlan_cap(uint32_t config, uint8_t id) {
    if (!(pci_read(config, PCI_COMMAND) & (1u << 20))) return 0;
    uint8_t at = (uint8_t)pci_read(config, 0x34);
    for (unsigned n = 0; at >= 0x40 && at <= 0xf8 && !(at & 3) && n < 48; ++n) {
        uint32_t cap = pci_read(config, at);
        if ((uint8_t)cap == id) return at;
        at = (uint8_t)(cap >> 8);
    }
    return 0;
}
static uint8_t wlan_pm_cap(uint32_t config) { return wlan_cap(config, 1); }
static void wlan_set_pm(uint32_t config, uint8_t cap, uint16_t state) {
    zk_io_write32(PCI_ADDRESS, config | (cap + 4u));
    zk_io_write16(PCI_DATA, state & 0x7fff); /* PME status is W1C */
    zk_time_sleep_ms(10);
}

/* Field zero takes a fresh factory snapshot. The remaining fields never
 * touch PCI or MMIO, so painting Settings cannot switch power or OTP banks. */
uint32_t zos_rtl88_factory(uint32_t config, uint32_t field) {
    static uintptr_t mapping;
    static uint64_t mapped_bar;
    static uint32_t valid_config;
    static struct rtl88_factory factory_data;
    if (field) {
        if (valid_config != config || !config) return 0;
        if (field <= 6) return factory_data.mac[field - 1];
        if (field == 7) return factory_data.cut;
        if (field == 8) return factory_data.rfe;
        if (field == 9) return factory_data.channel_plan;
        return 0;
    }
    valid_config = 0;
    if ((config & 0xff0000ffu) != 0x80000000u ||
        (pci_read(config, 8) >> 8) != 0x028000u ||
        ((pci_read(config, 12) >> 16) & 0x7fu)) return 2;
    uint32_t id = pci_read(config, 0);
    if (id != 0xb82210ecu && id != 0xc82210ecu && id != 0xc82f10ecu &&
        id != 0xd72310ecu) return 2;
    uint16_t command = (uint16_t)pci_read(config, PCI_COMMAND);
    if (command & 4u) return 3; /* Do not touch an inherited active DMA engine. */
    uint8_t cap = wlan_pm_cap(config);
    if (!cap) return 2;
    uint16_t pm = (uint16_t)pci_read(config, cap + 4u);
    if (pm & 3u) wlan_set_pm(config, cap, pm & ~3u);
    uint32_t result = 2;
    if (pci_read(config, cap + 4u) & 3u) goto done;
    uint32_t low = pci_read(config, 0x18);
    uint64_t base = low & ~15u;
    if ((low & 7u) == 4u) base |= (uint64_t)pci_read(config, 0x1c) << 32;
    else if (low & 7u) goto done;
    if (!base || (base & 4095u)) goto done;
    if (!mapping || mapped_bar != base) {
        uintptr_t va = map_bar(base, PAGE_BYTES, true);
        if (!va) goto done;
        mapped_bar = base;
        mapping = va;
    }
    if (!(command & 2u)) pci_command(config, command | 2u);
    if ((pci_read(config, PCI_COMMAND) & 6u) == 2u) {
        struct rtl8821ce_io io = {(void *)mapping, wlan_read8, wlan_read32,
                                  wlan_write8, wlan_write32, zk_time_sleep_ms, wlan_write16};
        enum rtl8821ce_result status = rtl88_read_factory(&io, (uint16_t)(id >> 16),
                                                         &factory_data);
        if (status == RTL8821CE_OK) {
            valid_config = config;
            result = 1;
        } else if (status == RTL8821CE_POWER_TIMEOUT) result = 4;
        else if (status == RTL8821CE_EFUSE_BUSY) result = 5;
        else if (status == RTL8821CE_EFUSE_TIMEOUT) result = 6;
        else if (status == RTL8821CE_BAD_MAP || status == RTL8821CE_BAD_BOARD) result = 7;
    }
    if (!(command & 2u)) pci_command(config, command);
done:
    if (pm & 3u) wlan_set_pm(config, cap, pm);
    return result;
}

/* The Foxconn E100 module on the B850M has a 1-MiB BAR2. Realtek rtw89
 * reads R_AX_SYS_CFG1[15:12] to select silicon-specific firmware. Read
 * the register only if firmware already left memory decoding on in D0.
 * The shared read-only UC window needs no additional persistent mapping. */
static uint64_t rtl8851be_bar(uint32_t config) {
    if ((config & 0xff0000ffu) != 0x80000000u ||
        pci_read(config, 0) != 0xb85110ecu || (pci_read(config, 8) >> 8) != 0x028000u ||
        ((pci_read(config, 12) >> 16) & 0x7fu)) return 0;
    uint32_t low = pci_read(config, 0x18);
    uint64_t base = low & ~15u;
    if ((low & 7u) == 4) base |= (uint64_t)pci_read(config, 0x1c) << 32;
    else if (low & 7u) return 0;
    return base && !(base & 0x1ffffu) ? base : 0;
}

uint32_t zos_rtl8851be_cut(uint32_t config) {
    uint64_t base = rtl8851be_bar(config);
    if (!base || !memory_map_allows(base, PAGE_BYTES, false) ||
        !(pci_read(config, PCI_COMMAND) & 2u)) return 0;
    uint8_t pm = wlan_pm_cap(config);
    if (!pm || (pci_read(config, pm + 4u) & 3u)) return 0;
    const void *reg = firmware_byte(&firmware, base + 0xf0);
    if (!reg) return 0;
    uint32_t value = *(const volatile uint32_t *)reg;
    if (value == UINT32_MAX || value == 0xdeadbeefu || value == 0xeaeaeaeau) return 0;
    return 1u + ((value >> 12) & 15u);
}

static uint16_t wlan_read16(void *base, unsigned offset) {
    return *(volatile uint16_t *)((uintptr_t)base + offset);
}
/* RTL8851B can gate CMAC clocks between accesses. The AX PCI protocol
 * signals that condition with a whole-dword sentinel, even for narrow
 * reads. Re-enable clocks only on the owned adapter and retry the read. */
static bool rtl8851be_cmac_offset(unsigned offset) { return offset >= 0xc000 && offset <= 0xffff; }
static uint32_t rtl8851be_read32(void *base, unsigned offset) {
    uint32_t value = wlan_read32(base, offset);
    if (rtl8851be_cmac_offset(offset)) {
        for (unsigned retry = 0; value == 0xdeadbeefu && retry < 10; ++retry) {
            wlan_write32(base, 0xc004, UINT32_MAX);
            value = wlan_read32(base, offset);
        }
    }
    return value;
}
static uint16_t rtl8851be_read16(void *base, unsigned offset) {
    if (!rtl8851be_cmac_offset(offset)) return wlan_read16(base, offset);
    return (uint16_t)(rtl8851be_read32(base, offset & ~3u) >> (8*(offset & 3)));
}
static uint8_t rtl8851be_read8(void *base, unsigned offset) {
    if (!rtl8851be_cmac_offset(offset)) return wlan_read8(base, offset);
    return (uint8_t)(rtl8851be_read32(base, offset & ~3u) >> (8*(offset & 3)));
}
static void wlan_delay_us(unsigned us) {
    if (us >= 1000) { zk_time_sleep_ms((us + 999) / 1000); return; }
    uint64_t start = zos_frame_now_us();
    for (unsigned i = 0; i < 2048 * (us + 1); ++i) {
        if (zos_frame_now_us() - start >= us) return;
        __asm__ volatile("pause");
    }
}

static struct rtl8851be_board rtl8851be_board;
static unsigned rtl8851be_stage;
static unsigned rtl8851be_config;
static bool rtl8851be_dma_uncertain;
static struct rtl8851be_io rtl8851be_mmio;
enum { RTL8851BE_BAR_BYTES = 0x80000 }; /* indirect MAC table aperture extends through 0x4001c */

/* Wait for the PCIe endpoint to finish previously issued requests. A failed
 * drain keeps its arena pinned and prevents later attempts from reusing it. */
static bool rtl8851be_master(bool on) {
    uint32_t cfg = rtl8851be_config;
    uint8_t pcie = wlan_cap(cfg, 0x10);
    uint16_t command = (uint16_t)pci_read(cfg, PCI_COMMAND);
    if (!pcie || pcie > 0xf4 || command == UINT16_MAX) return false;
    pci_command(cfg, on ? command | 4u : command & ~4u);
    if ((pci_read(cfg, PCI_COMMAND) & 4u) != (on ? 4u : 0u)) return false;
    if (on) return true;
    for (unsigned i = 0; i < 1000; ++i) {
        uint32_t control = pci_read(cfg, pcie + 8);
        if (control == UINT32_MAX) break;
        if (!(control & (1u << 21))) return true;
        wlan_delay_us(100);
    }
    return false;
}

/* Standard PCI BAR sizing, with memory decode and bus mastering disabled.
 * Other OEM boards can use this driver when they expose the required BAR2. */
static bool rtl8851be_window(uint32_t cfg) {
    uint32_t low = pci_read(cfg, 0x18), high = pci_read(cfg, 0x1c);
    bool wide = (low & 7) == 4;
    uint16_t command = (uint16_t)pci_read(cfg, PCI_COMMAND);
    if (command & 4u) return false;
    pci_command(cfg, command & ~2u);
    if (pci_read(cfg, PCI_COMMAND) & 6u) return false;
    pci_write(cfg, 0x18, UINT32_MAX);
    if (wide) pci_write(cfg, 0x1c, UINT32_MAX);
    uint64_t mask = pci_read(cfg, 0x18) & ~15u;
    mask |= (uint64_t)(wide ? pci_read(cfg, 0x1c) : UINT32_MAX) << 32;
    if (wide) pci_write(cfg, 0x1c, high);
    pci_write(cfg, 0x18, low);
    bool restored = pci_read(cfg, 0x18) == low && (!wide || pci_read(cfg, 0x1c) == high);
    if (restored) pci_command(cfg, command);
    uint64_t bytes = ~mask + 1u;
    return restored && bytes >= RTL8851BE_BAR_BYTES && !(bytes & (bytes - 1u));
}
static bool rtl8851be_mask_interrupts(uint32_t cfg) {
    const uint8_t ids[] = {5, 0x11};
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t cap = wlan_cap(cfg, ids[i]);
        if (!cap) continue;
        uint16_t control = (uint16_t)(pci_read(cfg, cap) >> 16);
        uint16_t mask = i ? (1u << 15) : 1u;
        if (!(control & mask)) continue;
        zk_io_write32(PCI_ADDRESS, cfg | cap);
        zk_io_write16(PCI_DATA + 2, (control & ~mask) | (i ? (1u << 14) : 0u));
        if ((pci_read(cfg, cap) >> 16) & mask) return false;
    }
    return true;
}
uint32_t zos_rtl8851be_field(uint32_t n) {
    const struct rtl8851be_board *b = &rtl8851be_board;
    if (n == 12) return rtl8851be_progress();
    if (n == 13) return rtl8851be_detail();
    if (n == 14) return RTL8851BE_DMA_BYTES;
    if (rtl8851be_stage != RTL8851BE_BOARD) return UINT32_MAX;
    if (n < 6) return b->mac[n];
    switch (n) {
    case 6: return b->rfe;
    case 7: return b->crystal;
    case 8: return b->channel_plan;
    case 9: return b->cut + 1;
    case 10: return b->rom;
    case 11: return b->packet_memory;
    default: return UINT32_MAX;
    }
}
uint32_t zos_rtl8851be_probe(uint32_t config, uintptr_t physical, uintptr_t virtual) {
    static uint64_t mapped_base;
    static uintptr_t mapped;
    if (rtl8851be_listening()) return rtl8851be_stage;
    if (rtl8851be_dma_uncertain) return RTL8851BE_STOP;
    rtl8851be_stage = RTL8851BE_NO_BAR;
    uint64_t base = rtl8851be_bar(config);
    if (!base || !memory_map_allows(base, RTL8851BE_BAR_BYTES, false)) return rtl8851be_stage;
    uint8_t cap = wlan_pm_cap(config);
    if (!cap) return rtl8851be_stage;
    uint16_t pm = (uint16_t)pci_read(config, cap + 4u);
    uint16_t command = (uint16_t)pci_read(config, PCI_COMMAND);
    if (pm == UINT16_MAX || command == UINT16_MAX) return rtl8851be_stage;
    if (!mapped) {
        mapped = map_bar(base, RTL8851BE_BAR_BYTES, true);
        if (!mapped) return rtl8851be_stage;
        mapped_base = base;
    }
    if (mapped_base != base) return rtl8851be_stage;
    rtl8851be_config = config;
    rtl8851be_mmio = (struct rtl8851be_io){(void *)mapped, rtl8851be_read8, rtl8851be_read16, rtl8851be_read32,
                                           wlan_write8, wlan_write16, wlan_write32, wlan_delay_us};
    if (!zos_frame_now_us()) {
        zk_time_sleep_ms(1);
        if (!zos_frame_now_us()) return RTL8851BE_POWER;
    }
    uint16_t probe_command = (command | 0x402u) & ~4u;
    /* Only the requested device is taken over, after firmware boot services
     * have returned. An inherited, actively bus-mastering radio must stop. */
    if ((command & 4u) && ((pm & 3u) || !(command & 2u) ||
        !rtl8851be_pci_quiesce(&rtl8851be_mmio))) return RTL8851BE_POWER;
    if (!rtl8851be_master(false)) { rtl8851be_dma_uncertain = true; return RTL8851BE_STOP; }
    if (pm & 3u) wlan_set_pm(config, cap, pm & ~3u);
    if ((pci_read(config, cap + 4u) & 3u) || rtl8851be_bar(config) != base) goto restore;
    if (!rtl8851be_window(config)) goto restore;
    pci_command(config, probe_command);
    if ((pci_read(config, PCI_COMMAND) & 6u) != 2u) goto restore;
    if (!rtl8851be_mask_interrupts(config)) goto restore;
    uintptr_t offset = zk_boot_direct_map_offset();
    bool amd = (uint16_t)pci_read(0x80000000u, 0) == 0x1022;
    bool dma = physical && physical <= UINT32_MAX - (RTL8851BE_DMA_BYTES - 1u) &&
               physical <= UINTPTR_MAX - offset && virtual == offset + physical &&
               dma_identity_available(config, amd);
    if (!dma) {
        rtl8851be_no_dma();
        rtl8851be_stage = rtl8851be_read_board(&rtl8851be_mmio, &rtl8851be_board, false);
    } else {
        rtl8851be_stage = rtl8851be_device_start(&rtl8851be_mmio, &rtl8851be_board,
                                                physical, (void *)virtual, rtl8851be_master);
        if (rtl8851be_listening()) return rtl8851be_stage;
        if (!rtl8851be_master(false) || !rtl8851be_reusable()) rtl8851be_dma_uncertain = true;
    }
restore:
    pci_command(config, rtl8851be_bar(config) == base ? command & ~4u : command & ~6u);
    if (pm & 3u) wlan_set_pm(config, cap, pm);
    return rtl8851be_stage;
}

uint32_t zos_rtl8821ce_probe(uint32_t config, uintptr_t physical, uintptr_t virtual) {
    if ((config & 0xff0000ffu) != 0x80000000u ||
        !rtl8821ce_pci_id(pci_read(config, 0)) ||
        (pci_read(config, 8) >> 8) != 0x028000u ||
        ((pci_read(config, 12) >> 16) & 0x7fu)) return 0;

    extern const uint8_t zos_rtl_wlan_fw[], zos_rtl_wlan_fw_end[];
    struct rtl8821ce_fw_info fw;
    size_t length = (uintptr_t)zos_rtl_wlan_fw_end - (uintptr_t)zos_rtl_wlan_fw;
    if (rtl8821ce_fw_stage(zos_rtl_wlan_fw, length, &fw, NULL) == RTL8821CE_FW_INVALID) {
        zk_serial_write("ZOS_RTL8821CE_FIRMWARE_INVALID\n");
        return 3;
    }
    zk_serial_write("ZOS_RTL8821CE_FIRMWARE_VERIFIED ");
    zk_serial_number(fw.version);
    zk_serial_write(".");
    zk_serial_number(fw.subversion);
    zk_serial_write("\n");

    uint8_t cap = wlan_pm_cap(config);
    uint16_t pm = cap ? (uint16_t)pci_read(config, cap + 4u) : 0;
    uint32_t stage = 2;
    if (pm & 3) wlan_set_pm(config, cap, pm & ~3u);
    if (cap && (pci_read(config, cap + 4u) & 3)) goto restore_power;

    uint32_t bar = pci_read(config, 0x18);
    uint64_t base = bar & ~UINT32_C(15);
    if ((bar & 7) == 4) base |= (uint64_t)pci_read(config, 0x1c) << 32;
    else if (bar & 7) goto restore_power;
    /* BAR2 on this PCI ID contains 64 KiB. The RF path's direct reads reach
     * 0x2bfc. Only map the pages actually needed by the radio. */
    if (!base || (base & 0xffffu)) goto restore_power;
    uintptr_t va = map_bar(base, 0x4000u, true);
    if (!va) goto restore_power;

    uint16_t command = (uint16_t)pci_read(config, PCI_COMMAND);
    /* Keep bus mastering off until every hardware-visible descriptor ring
     * points into the single boot-owned, below-4-GiB allocation. */
    pci_command(config, (command | 0x402u) & ~4u);
    struct rtl8821ce_io io = {(void *)va, wlan_read8, wlan_read32,
                              wlan_write8, wlan_write32, zk_time_sleep_ms, wlan_write16};
    if ((pci_read(config, PCI_COMMAND) & 6u) == 2u) {
        uint8_t board[512];
        enum rtl8821ce_result result = rtl8821ce_read_board(&io, board);
        stage = result == RTL8821CE_OK ? 4 : 3;
        if (result) {
            zk_serial_write("ZOS_RTL8821CE_PROBE_ERROR ");
            zk_serial_number(result);
            zk_serial_write("\n");
        } else {
            zk_serial_write("ZOS_RTL8821CE_BOARD channel-plan=");
            zk_serial_number(board[0xb8]); zk_serial_write(" rfe=");
            zk_serial_number(board[0xca] & 31u); zk_serial_write("\n");
            uintptr_t offset = zk_boot_direct_map_offset();
            if (physical && physical <= UINTPTR_MAX - offset && virtual == offset + physical &&
                dma_identity_available(config,false) && rtl8821ce_power_on(&io)) {
                if (rtl8821ce_pcie_prepare(&io, wlan_write16, physical, (void *)virtual)) {
                    pci_command(config, command | 0x406u);
                    if ((pci_read(config, PCI_COMMAND) & 6u) == 6u) {
                        stage = 5;
                        if (rtl8821ce_pcie_firmware(zos_rtl_wlan_fw, length)) {
                            stage = 6;
                            if (rtl8821ce_pcie_start(board)) {
                                zk_serial_write("ZOS_RTL8821CE_STATION_READY\n");
                                return 7;
                            }
                        }
                    }
                }
                pci_command(config, (command | 0x402u) & ~4u);
                rtl8821ce_pcie_stop();
                rtl8821ce_power_off(&io);
                zk_serial_write("ZOS_RTL8821CE_TRANSPORT_ERROR ");
                zk_serial_number(rtl8821ce_pcie_error());
                zk_serial_write("\n");
            }
        }
    }
    pci_command(config, command & ~4u);
restore_power:
    if (pm & 3) wlan_set_pm(config, cap, pm);
    return stage;
}
