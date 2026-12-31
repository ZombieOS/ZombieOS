/* Entropy and UTC time used by the guest TLS client. */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

int zos_tls_entropy(uint8_t *out, size_t size) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 30))) return 0;
    for (size_t pos = 0; pos < size;) {
        uint64_t value;
        unsigned char ok;
        unsigned attempt = 0;
        do {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));
        } while (!ok && ++attempt < 32);
        if (!ok) {
            volatile uint8_t *p = out;
            while (pos) p[--pos] = 0;
            return 0;
        }
        for (unsigned j = 0; j < 8 && pos < size; j++, pos++) {
            out[pos] = (uint8_t)value;
            value >>= 8;
        }
    }
    return 1;
}

static uint8_t cmos(uint8_t reg) {
    uint8_t value;
    __asm__ volatile("outb %0,$0x70" :: "a"(reg));
    __asm__ volatile("inb $0x71,%0" : "=a"(value));
    return value;
}

struct rtc { uint8_t second, minute, hour, day, month, year, control; };

static bool snapshot(struct rtc *s) {
    if (cmos(10) & 0x80) return false;
    s->control = cmos(11);
    s->second = cmos(0); s->minute = cmos(2); s->hour = cmos(4);
    s->day = cmos(7); s->month = cmos(8); s->year = cmos(9);
    return !(cmos(10) & 0x80) && s->control == cmos(11);
}

static int decode(uint8_t v, bool binary) {
    if (binary) return v;
    if ((v & 15) > 9 || (v >> 4) > 9) return -1;
    return 10 * (v >> 4) + (v & 15);
}

/* Share one validated RTC sample between TLS and the desktop clock. */
static int64_t read_utc(uint32_t *display) {
    struct rtc one, two;
    bool stable = false;
    /* The desktop already retries next second. Don't spin on an absent RTC. */
    unsigned attempts = display ? 4 : 8192;
    for (unsigned i = 0; i < attempts && !stable; i++) {
        if (!snapshot(&one) || !snapshot(&two)) continue;
        stable = one.second == two.second && one.minute == two.minute &&
                 one.hour == two.hour && one.day == two.day && one.month == two.month &&
                 one.year == two.year && one.control == two.control;
    }
    if (!stable || !(cmos(13) & 0x80)) return -1;
    bool binary = (one.control & 4) != 0, h24 = (one.control & 2) != 0;
    int year = decode(one.year,binary), month = decode(one.month,binary), day = decode(one.day,binary);
    int h = decode(one.hour & (h24 ? 255 : 127),binary), m = decode(one.minute,binary), s = decode(one.second,binary);
    if (year < 20 || year > 99 || month < 1 || month > 12 || h < 0 || h > 23 ||
        m < 0 || m > 59 || s < 0 || s > 59) return -1;
    if (!h24) {
        if (h < 1 || h > 12) return -1;
        h = h % 12 + ((one.hour & 128) ? 12 : 0);
    }
    const unsigned days_in_month[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    unsigned leap = year % 4 == 0;
    if (day < 1 || (unsigned)day > days_in_month[month-1] + (month == 2 && leap)) return -1;
    if (display) {
        *display = ((((uint32_t)year * 16 + month) * 32 + day) * 32 + h) * 64 + m;
    }
    /* Between 2000 and 2099, the ordinary four-year leap cycle is exact. */
    int64_t days = 10957 + 365 * year + (year+3)/4;
    for (int i = 1; i < month; i++) days += days_in_month[i-1] + (i == 2 && leap);
    return ((days + day-1) * 24 + h) * 3600 + m * 60 + s;
}

int64_t zos_tls_time(void) {
    return read_utc(NULL);
}

uint32_t zos_taskbar_clock(void) {
    static uint32_t last;
    static unsigned missed;
    uint32_t display = 0;
    if (read_utc(&display) >= 0) {
        last = display;
        missed = 0;
    } else if (++missed >= 3) {
        last = 0;
        missed = 3;
    }
    return last;
}
