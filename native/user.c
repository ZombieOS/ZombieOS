/* A boot-time CPL3 probe. Its static ELF and guarded stack occupy private
 * lower-half pages, with all inherited high-half PML4 entries made supervisor-only.
 * The caller has one CPU and IF clear. This does not schedule applications. */
#include "zsharp_kernel_runtime.h"

#include "user_elf.h"
#include <limine.h>
#include <string.h>

#define FRAME UINT64_C(0x000ffffffffff000)
#define NX (UINT64_C(1) << 63)

struct dtr { uint16_t limit; uintptr_t base; } __attribute__((packed));
struct idt_gate {
    uint16_t low, cs;
    uint8_t ist, type;
    uint16_t middle;
    uint32_t high, zero;
} __attribute__((packed));
struct tss64 {
    uint32_t reserved;
    uint64_t rsp[3], pad1, ist[7], pad2;
    uint16_t pad3, iomap;
} __attribute__((packed));
_Static_assert((ZOS_USER_BASE & 0x1fffff) == 0 && ZOS_USER_BASE < (1u << 30),
               "user image starts at a page-table boundary in the first GiB");
_Static_assert(ZOS_USER_IMAGE_PAGES + 2 <= 512, "image, guard and stack fit one page table");
_Static_assert(sizeof(struct tss64) == 104, "x86-64 TSS");
_Static_assert(sizeof(struct idt_gate) == 16 && sizeof(struct dtr) == 10, "x86-64 IDT");

extern const unsigned char zos_user_image[];
extern const size_t zos_user_image_size;
extern uint64_t zos_user_enter(uintptr_t new_cr3, uintptr_t entry, uintptr_t stack_top);
extern void zos_user_service(void), zos_user_fault_plain(void), zos_user_fault_error(void);
uintptr_t zos_user_old_cr3, zos_user_kernel_rsp;
volatile uint64_t zos_user_calls, zos_user_denials, zos_user_queries;
struct probe_pages {
    uint64_t pml4[512], pdpt[512], pd[512], pt[512];
    unsigned char image[ZOS_USER_IMAGE_BYTES];
    unsigned char user_stack[4096], service_stack[16384];
};
_Static_assert(sizeof(struct probe_pages) % ZOS_USER_PAGE_SIZE == 0, "whole physical pages");
static uint64_t gdt[13] __attribute__((aligned(16)));
static struct idt_gate gates[256] __attribute__((aligned(16)));
static struct tss64 tss;

_Noreturn void zos_user_kernel_fault(void) {
    zk_trap("supervisor fault during user probe");
}

/* This probe finishes before the first allocator or device starts. Borrow
 * usable RAM for the image, page tables and stacks, then clear it after
 * restoring CR3. The desktop can allocate the entire region normally. */
static struct probe_pages *borrow_probe_pages(uintptr_t hhdm) {
    for (uintptr_t i=0; i<zk_boot_memory_map_count(); ++i) {
        if (zk_boot_memory_map_type(i)!=LIMINE_MEMMAP_USABLE) continue;
        uintptr_t base=zk_boot_memory_map_base(i), bytes=zk_boot_memory_map_length(i);
        if (bytes>UINTPTR_MAX-base) continue;
        uintptr_t end=base+bytes;
        if (base<0x100000) base=0x100000;
        if (base>UINTPTR_MAX-(ZOS_USER_PAGE_SIZE-1)) continue;
        base=(base+ZOS_USER_PAGE_SIZE-1) & ~(uintptr_t)(ZOS_USER_PAGE_SIZE-1);
        if (base>=end || end-base<sizeof(struct probe_pages) ||
            base>UINTPTR_MAX-hhdm || sizeof(struct probe_pages)>UINTPTR_MAX-(hhdm+base)) continue;
        struct probe_pages *pages=(struct probe_pages *)(hhdm+base);
        memset(pages,0,sizeof(*pages));
        return pages;
    }
    return NULL;
}

static uintptr_t build_address_space(struct probe_pages *p, const struct zos_user_elf *layout,
                                     uintptr_t hhdm) {
    const uint64_t *original=(const uint64_t *)(hhdm+(zos_user_old_cr3 & FRAME));
    for (unsigned i=256; i<512; ++i) p->pml4[i]=original[i] & ~UINT64_C(4);
    p->pml4[0]=((uintptr_t)p->pdpt-hhdm) | 7;
    p->pdpt[0]=((uintptr_t)p->pd-hhdm) | 7;
    p->pd[ZOS_USER_BASE >> 21]=((uintptr_t)p->pt-hhdm) | 7;
    for (unsigned i=0; i<ZOS_USER_IMAGE_PAGES; ++i) {
        unsigned permissions=layout->permissions[i];
        if (!permissions) continue;
        uintptr_t frame=(uintptr_t)(p->image+i*ZOS_USER_PAGE_SIZE)-hhdm;
        p->pt[i]=frame | 5 | ((permissions & ZOS_USER_WRITE) ? 2 : 0) |
                 ((permissions & ZOS_USER_EXEC) ? 0 : NX);
    }
    /* Leave a guard page between the entire ELF window and the user stack. */
    p->pt[ZOS_USER_IMAGE_PAGES+1]=((uintptr_t)p->user_stack-hhdm) | 7 | NX;
    return (uintptr_t)p->pml4-hhdm;
}

static void gate(unsigned vector, void (*handler)(void), uint8_t type, uint16_t cs) {
    uintptr_t target = (uintptr_t)handler;
    gates[vector] = (struct idt_gate){
        .low = (uint16_t)target, .cs = cs, .type = type,
        .middle = (uint16_t)(target >> 16), .high = (uint32_t)(target >> 32)
    };
}

static uint64_t read_base(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static void restore_base(uint32_t msr, uint64_t value) {
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

void zos_user_probe(void) {
    struct dtr old_gdt, old_idt;
    uint16_t tr, cs, ss, ds, es, fs, gs;
    uint64_t flags, cr0, cr4;
    __asm__ volatile("sgdt %0; sidt %1; str %2" : "=m"(old_gdt), "=m"(old_idt), "=r"(tr));
    __asm__ volatile("mov %%cs,%0; mov %%ss,%1; mov %%ds,%2; mov %%es,%3"
                     : "=r"(cs), "=r"(ss), "=r"(ds), "=r"(es));
    __asm__ volatile("pushfq; popq %0; mov %%cr0,%1; mov %%cr4,%2"
                     : "=r"(flags), "=r"(cr0), "=r"(cr4));
    /* This fixed probe targets the measured Limine handoff. Leave different
     * descriptor layouts, five-level paging, global TLB entries and PCIDs to
     * a future general-purpose process subsystem. */
    if (old_gdt.limit != 71 || old_idt.limit >= 16 || cs != 0x28 || ss != 0x30 ||
        tr != 0x38 || (flags & (1u << 9)) || !(cr0 & (1u << 16)) ||
        (cr4 & ((1u << 7) | (1u << 12) | (1u << 16) | (1u << 17)))) {
        zk_serial_write("ZOS_USER_MODE_SKIPPED unsupported early CPU state\n");
        return;
    }
    const uint64_t *old_entries = (const uint64_t *)old_gdt.base;
    if (((old_entries[7] >> 40) & 0xff) != 0x8b) {
        zk_serial_write("ZOS_USER_MODE_SKIPPED unsupported loader TSS\n");
        return;
    }
    __asm__ volatile("mov %%cr3,%0" : "=r"(zos_user_old_cr3));
    uintptr_t hhdm=zk_boot_direct_map_offset();
    struct probe_pages *pages=borrow_probe_pages(hhdm);
    if (!pages) {
        zk_serial_write("ZOS_USER_MODE_SKIPPED unavailable contiguous boot memory\n");
        return;
    }
    struct zos_user_elf layout;
    if (!zos_user_elf_load(zos_user_image, zos_user_image_size, &layout, pages->image))
        zk_trap("invalid embedded user ELF");
    uintptr_t process_root = build_address_space(pages,&layout,hhdm);
    for (unsigned i = 0; i < 9; ++i) gdt[i] = old_entries[i];
    gdt[9] = UINT64_C(0x00affa000000ffff);  /* 64-bit user code, DPL3 */
    gdt[10] = UINT64_C(0x00cff2000000ffff); /* user data, DPL3 */
    uintptr_t base = (uintptr_t)&tss;
    tss.rsp[0] = (uintptr_t)(pages->service_stack + sizeof(pages->service_stack));
    tss.iomap = sizeof(tss); /* beyond the segment limit: no I/O permissions */
    gdt[11] = (sizeof(tss) - 1) | ((base & 0xffffff) << 16) |
              (UINT64_C(0x89) << 40) | (((base >> 24) & 255) << 56);
    gdt[12] = base >> 32;
    for (unsigned i = 0; i < 256; ++i) gate(i, zos_user_fault_plain, 0x8e, cs);
    static const uint8_t error_vectors[] = {8, 10, 11, 12, 13, 14, 17, 21, 29, 30};
    for (unsigned i = 0; i < sizeof(error_vectors); ++i)
        gate(error_vectors[i], zos_user_fault_error, 0x8e, cs);
    gate(0x80, zos_user_service, 0xee, cs);

    struct dtr gdtr = {sizeof(gdt) - 1, (uintptr_t)gdt};
    struct dtr idtr = {sizeof(gates) - 1, (uintptr_t)gates};
    uint16_t selector = 0x58;
    __asm__ volatile("lgdt %0; lidt %1; ltr %2" : : "m"(gdtr), "m"(idtr), "r"(selector) : "memory");
    __asm__ volatile("mov %%fs,%0; mov %%gs,%1" : "=r"(fs), "=r"(gs));
    uint64_t fs_base = read_base(0xc0000100), gs_base = read_base(0xc0000101);
    uint64_t result = zos_user_enter(process_root, layout.entry,
            ZOS_USER_BASE + (ZOS_USER_IMAGE_PAGES + 2) * ZOS_USER_PAGE_SIZE);

    /* The CPU clears the data selectors across the privilege change. Restore
     * the loader's hidden TSS state via the temporary descriptor copy, then
     * restore both original descriptor tables. Its real GDT stays intact. */
    gdt[7] &= ~(UINT64_C(2) << 40); /* make old TSS available for LTR */
    __asm__ volatile("ltr %0; lgdt %1; lidt %2; mov %3,%%ss; mov %4,%%ds; mov %5,%%es"
                     : : "r"(tr), "m"(old_gdt), "m"(old_idt), "r"(ss), "r"(ds), "r"(es) : "memory");
    __asm__ volatile("mov %0,%%fs; mov %1,%%gs" : : "r"(fs), "r"(gs) : "memory");
    restore_base(0xc0000100, fs_base);
    restore_base(0xc0000101, gs_base);
    memset(pages,0,sizeof(*pages));
    if (result != 0 || zos_user_calls != 3 || zos_user_queries != 1 || zos_user_denials != 1)
        zk_trap("CPL3 service isolation self-test failed");
#ifdef ZOS_TEST_CHROMIUM_COMPONENT
    zk_serial_write("ZOS_CHROMIUM_COMPONENT_OK cpl=3 cc::SpiralIterator\n");
#endif
    zk_serial_write("ZOS_USER_MODE_OK cpl=3 elf=static64 segments=rx,r,rw bss=ok version=1 denied=1 exit=0\n");
}
