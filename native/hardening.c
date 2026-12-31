/* x86-64 operations missing from the Z# 1.5 kernel profile. Audit the
 * canonical kernel image mappings before a driver or desktop can run. */
#include "zsharp_kernel_runtime.h"

extern char __zos_text_begin[], __zos_text_end[], __zos_ro_begin[], __zos_ro_end[];
extern char __zos_data_begin[], __zos_data_end[];
extern void __real_zsharp_kernel_main(void);
extern void zos_user_probe(void);
extern bool zos_desktop_assets_init(void);

static uint64_t efer(void) {
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0xc0000080u));
    return ((uint64_t)high << 32) | low;
}

static bool page_permissions(uintptr_t address, bool want_write, bool want_exec) {
    const uint64_t frame = UINT64_C(0x000ffffffffff000);
    uintptr_t cr3, cr4;
    __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    uintptr_t table = cr3 & frame;
    const uintptr_t offset = zk_boot_direct_map_offset();
    bool writable = true, executable = true, user = true;
    for (unsigned level = (cr4 & (1u << 12)) ? 5 : 4; level; --level) {
        size_t index = (address >> (12 + 9 * (level - 1))) & 511;
        uint64_t entry = ((const volatile uint64_t *)(offset + table))[index];
        if (!(entry & 1)) return false;
        writable = writable && (entry & 2);
        user = user && (entry & 4);
        executable = executable && !(entry & (UINT64_C(1) << 63));
        if (level == 1 || ((level == 2 || level == 3) && (entry & 128)))
            return !user && writable == want_write && executable == want_exec;
        table = entry & frame;
    }
    return false;
}

static void check_range(uintptr_t start, uintptr_t end, bool write, bool exec, const char *failure) {
    if (start >= end) zk_trap(failure);
    for (uintptr_t page = start & ~(uintptr_t)4095; page < end; page += 4096)
        if (!page_permissions(page, write, exec)) zk_trap(failure);
}

/* The bootloader stack's execute permissions vary by firmware. Switch to
 * our own non-executable kernel data pages before running any Z# code.
 * Execution is single-CPU until the kernel gains a per-CPU scheduler. */
__attribute__((used, aligned(4096), visibility("hidden")))
unsigned char zos_boot_stack[65536];

__attribute__((naked, noreturn)) void __wrap_zsharp_kernel_main(void) {
    __asm__ volatile("lea zos_boot_stack+65536(%rip), %rsp\n"
                     "xor %ebp,%ebp\n"
                     "call zos_protected_start\n"
                     "ud2");
}

__attribute__((used, noreturn)) void zos_protected_start(void) {
    uintptr_t cr0;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 |= (uintptr_t)1 << 16;
    __asm__ volatile("mov %0,%%cr0" :: "r"(cr0) : "memory");
    if (!(efer() & (1u << 11))) zk_trap("CPU execute-disable protection unavailable");
    check_range((uintptr_t)__zos_text_begin, (uintptr_t)__zos_text_end, false, true, "kernel text permissions");
    check_range((uintptr_t)__zos_ro_begin, (uintptr_t)__zos_ro_end, false, false, "kernel rodata permissions");
    check_range((uintptr_t)__zos_data_begin, (uintptr_t)__zos_data_end, true, false, "kernel data permissions");
    if (!page_permissions((uintptr_t)&cr0, true, false)) zk_trap("kernel stack permissions");
    zk_serial_write("ZOS_KERNEL_PERMISSIONS_OK wp=1 text=rx rodata=r data=rw stack=nx\n");
    if (!zos_desktop_assets_init()) zk_trap("Invalid desktop assets");
    zos_user_probe();
    /* Zig's x86-64 ABI uses SSE2 for the TLS client. The early user-mode
     * probe has exited and the kernel interrupt handlers use integer registers. */
    uintptr_t cr4;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    cr0 = (cr0 & ~(uintptr_t)12) | 2;
    cr4 |= (uintptr_t)3 << 9;
    __asm__ volatile("mov %0,%%cr0" :: "r"(cr0) : "memory");
    __asm__ volatile("mov %0,%%cr4" :: "r"(cr4) : "memory");
    __real_zsharp_kernel_main();
    zk_cpu_halt();
}
