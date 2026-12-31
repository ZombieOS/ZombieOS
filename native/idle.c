/* Optional PC timer for the single-CPU QEMU TCG target. Drivers/Timer.zsharp
 * owns the IDT, PIC and PIT channel 0. Keep the interrupt entry stubs, CPU
 * state transitions and fallback to the polled SDK clock here. */
#include <stdbool.h>
#include <stdint.h>
#include "idle.h"

extern void __real_zk_time_sleep_ms(uint32_t milliseconds);
extern void zk_serial_write(const char *text);
extern void zos_irq_timer(void);
extern void zos_irq_fault(void);
extern void zos_irq_spurious7(void);
extern void zos_irq_spurious15(void);
extern void zos_irq_prepare(void *idtr, uint16_t cs, uintptr_t fault, uintptr_t timer,
                            uintptr_t spurious7, uintptr_t spurious15);
extern void zos_irq_configure(bool enable);
extern void zos_irq_arm(uint32_t milliseconds);

static volatile uint64_t irq_ticks __attribute__((used));
static bool checked_timer;
static bool timer_ready;

/* IRQ0 saves its only scratch register and lets IRETQ restore the flags.
 * There are no C calls, stack-alignment assumptions, or SIMD side effects.
 * The exception stub never returns, including from exceptions with error
 * codes. Give it a correctly aligned C call frame for its diagnostic. */
__asm__(
    ".text\n"
    "zos_irq_timer:\n"
    "pushq %rax\n"
    "incq irq_ticks(%rip)\n"
    "movb $0x20,%al\n"
    "outb %al,$0x20\n"
    "popq %rax\n"
    "iretq\n"
    "zos_irq_spurious7:\n"
    "iretq\n"
    "zos_irq_spurious15:\n"
    "pushq %rax\n"
    "movb $0x20,%al\n"
    "outb %al,$0x20\n"
    "popq %rax\n"
    "iretq\n"
    "zos_irq_fault:\n"
    "cli\n"
    "cld\n"
    "andq $-16,%rsp\n"
    "call zos_idle_fault_stop\n"
    "1: hlt\n"
    "jmp 1b\n");

__attribute__((used, noreturn)) static void zos_idle_fault_stop(void) {
    zk_serial_write("ZOS_IRQ_FAULT halted\n");
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

struct idtr {
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed));
_Static_assert(sizeof(struct idtr) == 10, "x86-64 SIDT/LIDT operand");

static bool is_tcg(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 31))) return false;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000u), "c"(0));
    /* Hypervisor vendor string "TCGTCGTCGTCG". */
    return b == 0x54474354u && c == 0x43544743u && d == 0x47435447u;
}

static bool initialize_timer(void) {
    if (!is_tcg()) return false;
    uint64_t flags;
    uint16_t cs;
    struct idtr previous;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags));
    __asm__ volatile("sidt %0" : "=m"(previous));
    /* Refuse to replace any IDT large enough for even one x86-64 gate. */
    if ((flags & (1u << 9)) || previous.limit >= 16) return false;
    __asm__ volatile("mov %%cs,%0" : "=r"(cs));
    struct idtr active;
    zos_irq_prepare(&active, cs, (uintptr_t)zos_irq_fault, (uintptr_t)zos_irq_timer,
                    (uintptr_t)zos_irq_spurious7, (uintptr_t)zos_irq_spurious15);
    __asm__ volatile("lidt %0" : : "m"(active) : "memory");
    zos_irq_configure(true);

    /* Confirm delivery twice before the first HLT. Channel 2 bounds each
     * probe independently. This also drains stale firmware timer requests. */
    for (unsigned probe = 0; probe < 2; ++probe) {
        uint64_t before = irq_ticks;
        zos_irq_arm(2);
        __asm__ volatile("sti" ::: "memory");
        __real_zk_time_sleep_ms(10);
        __asm__ volatile("cli" ::: "memory");
        if (irq_ticks == before) {
            zos_irq_configure(false);
            __asm__ volatile("lidt %0" : : "m"(previous) : "memory");
            return false;
        }
    }
    zk_serial_write("ZOS_IRQ_IDLE timer=pit mode=oneshot target=qemu-tcg\n");
    return true;
}

/* CPUID.15H describes the CPU clock on the Victus. Measuring USB reset
 * and address recovery with it also works when firmware leaves no legacy PIT. */
static uint64_t tsc_khz(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0), "2"(0));
    if (a < 0x15) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0x80000000u), "2"(0));
    if (a < 0x80000007u) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0x80000007u), "2"(0));
    if (!(d & (1u << 8))) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0x15u), "2"(0));
    if (!a || !b || !c) return 0;
    uint64_t hz = (uint64_t)c * b / a;
    if (hz < 1000000 || hz > UINT64_C(20000000000)) return 0;
    return (hz + 999) / 1000;
}

static uint64_t read_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return ((uint64_t)high << 32) | low;
}

/* Application quanta need a clock that advances inside a guest call. The
 * network clock is advanced by the desktop poller and stands still there. */
uint64_t zos_frame_now_us(void) {
    static bool initialized;
    static uint64_t origin, khz;
    if (!initialized) {
        initialized = true;
        khz = tsc_khz();
        if (!khz) {
            /* Some x86 CPUs and QEMU omit the CPUID frequency. Use the same
             * PIT reference as the runtime. Take the shorter measurement to
             * reduce distortion if a VM is descheduled during calibration. */
            uint64_t best = UINT64_MAX;
            for (unsigned i = 0; i < 2; ++i) {
                uint64_t start = read_tsc();
                __real_zk_time_sleep_ms(4);
                uint64_t sample = (read_tsc() - start) / 4;
                if (sample < best) best = sample;
            }
            if (best >= 1000 && best <= 20000000) khz = best;
        }
        origin = read_tsc();
    }
    if (!khz) return 0;
    uint64_t ticks = read_tsc() - origin;
    return 1 + (ticks / khz) * 1000 + ((ticks % khz) * 1000) / khz;
}

static void polled_sleep(uint32_t ms) {
    static bool checked;
    static uint64_t khz;
    if (!checked) { khz = tsc_khz(); checked = true; }
    if (!ms || !khz) { __real_zk_time_sleep_ms(ms); return; }
    __real_zk_time_sleep_ms(0); /* drain pending keyboard input */
    uint64_t start = read_tsc(), ticks = khz * ms;
    while (read_tsc() - start < ticks) __asm__ volatile("pause");
    __real_zk_time_sleep_ms(0);
}

void __wrap_zk_time_sleep_ms(uint32_t milliseconds) {
    /* The interrupt-backed desktop idle path uses a 16 ms frame. */
    if (milliseconds != 16) {
        polled_sleep(milliseconds);
        return;
    }
    if (!checked_timer) {
        checked_timer = true;
        timer_ready = initialize_timer();
    }
    if (!timer_ready) {
        polled_sleep(milliseconds);
        return;
    }

    __real_zk_time_sleep_ms(0); /* drain polled keyboard bytes before sleeping */
    uint64_t before = irq_ticks;
    zos_irq_arm(milliseconds);
    while (irq_ticks == before) {
        /* STI suppresses maskable interrupts until after HLT executes. */
        __asm__ volatile("sti; hlt; cli" ::: "memory");
    }
    __real_zk_time_sleep_ms(0);
}
