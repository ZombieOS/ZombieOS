/* Decode relative and absolute pointer fields from USB HID reports. The USB
 * driver owns a single mouse endpoint and selects the protocol at attach. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { MAX_PACKET = 64, MAX_IDS = 8, BUTTONS = 3, MAX_USAGES = 32 };

struct field { uint16_t bit; uint8_t width; };
struct axis {
    struct field field;
    bool absolute;
    int64_t minimum, maximum;
};
struct report {
    uint8_t id;
    uint16_t bytes;
    struct axis x, y;
    struct field button[BUTTONS];
};
struct mouse {
    struct report reports[MAX_IDS];
    uint8_t count, held;
    bool numbered;
};
static struct mouse active;

struct globals {
    uint32_t page, size, count;
    int32_t minimum;
    uint32_t maximum;
    uint8_t id;
};
struct range { uint32_t first, last; };
struct locals {
    struct range usage[MAX_USAGES];
    unsigned count;
    bool pending;
};

/* A key array selects a usage by value. A bitmap assigns consecutive bits
 * to consecutive usages. Keep per-report state for split modifier reports. */
struct key_span {
    uint16_t bit, count;
    uint8_t report, width, first, last, logical_min;
    bool array;
};
struct key_report { uint8_t id, bytes, down[32]; };
struct keyboard {
    struct key_span spans[48];
    struct key_report reports[MAX_IDS];
    unsigned spans_used, reports_used;
    bool numbered, letter, enter;
};
static struct keyboard keys;

static int32_t signed_value(uint32_t raw, unsigned bits) {
    if (bits && (raw & (UINT32_C(1) << (bits - 1))))
        return (int32_t)((int64_t)raw - (INT64_C(1) << bits));
    return (int32_t)raw;
}

static uint32_t usage_at(const struct locals *local, uint32_t index) {
    for (unsigned n = 0; n < local->count; ++n) {
        uint32_t span = local->usage[n].last - local->usage[n].first;
        if (index <= span) return local->usage[n].first + index;
        index -= span + 1;
    }
    /* A variable item repeats its last usage if it declares more fields. */
    return local->count ? local->usage[local->count - 1].last : 0;
}

static struct report *layout(struct mouse *m, uint8_t id) {
    for (unsigned i = 0; i < m->count; ++i)
        if (m->reports[i].id == id) return &m->reports[i];
    if (m->count == MAX_IDS) return NULL;
    struct report *r = &m->reports[m->count++];
    r->id = id;
    return r;
}

static bool add_input(struct mouse *m, const struct globals *g,
                      const struct locals *local, uint32_t flags, uint16_t start) {
    if ((flags & 3) != 2 || g->size > 32) return true;
    for (uint32_t i = 0; i < g->count; ++i) {
        uint32_t usage = usage_at(local,i);
        bool axis = usage == 0x10030 || usage == 0x10031;
        if (!axis && (usage < 0x90001 || usage > 0x90000 + BUTTONS)) continue;
        struct report *r = layout(m,g->id);
        if (!r) return false;
        struct field field = {start + i * g->size, g->size};
        if (axis) {
            struct axis *a = usage == 0x10030 ? &r->x : &r->y;
            bool absolute = !(flags & 4);
            int64_t maximum = g->minimum < 0 ? (int64_t)(int32_t)g->maximum : (int64_t)g->maximum;
            if (absolute ? maximum <= g->minimum : g->minimum >= 0) continue;
            if (!a->field.width) *a = (struct axis){field, absolute, g->minimum, maximum};
        } else if (!r->button[usage - 0x90001].width) r->button[usage - 0x90001] = field;
    }
    return true;
}

static bool add_keys(struct keyboard *k, const struct globals *g, const struct locals *local,
                     uint32_t flags, uint16_t start) {
    if ((flags & 5) || g->size > 8 || g->minimum < 0 || g->minimum > 255) return true;
    bool array = !(flags & 2);
    if (array && local->count != 1) return true;
    unsigned offset = 0;
    for (unsigned n = 0; n < local->count && offset < g->count; ++n) {
        struct range range = local->usage[n];
        unsigned count = range.last - range.first + 1;
        if (array || count > g->count - offset) count = g->count - offset;
        if (range.first >= 0x70000 && range.last <= 0x700ff && (array || g->size == 1)) {
            unsigned rep = 0;
            while (rep < k->reports_used && k->reports[rep].id != g->id) ++rep;
            if (rep == MAX_IDS || k->spans_used == sizeof(k->spans)/sizeof(k->spans[0])) return false;
            if (rep == k->reports_used) k->reports[k->reports_used++].id = g->id;
            unsigned first = range.first & 255, last = array ? (range.last & 255) : first + count - 1;
            k->spans[k->spans_used++] = (struct key_span){start + offset*g->size,count,rep,
                g->size,first,last,g->minimum,array};
            k->letter |= first <= 4 && last >= 4;
            k->enter |= first <= 0x28 && last >= 0x28;
        }
        offset += count;
    }
    return true;
}

static bool parse_descriptor(const uint8_t *data, size_t bytes, struct mouse *m, struct keyboard *k) {
    struct globals g = {0}, saved[8];
    struct locals local = {0};
    uint16_t input_bits[256] = {0};
    bool collection[16], interested = false, numbered = false;
    unsigned depth = 0, saves = 0;
    size_t pos = 0;
    while (pos < bytes) {
        uint8_t prefix = data[pos++];
        if (prefix == 0xfe) return false;
        unsigned size = prefix & 3;
        if (size == 3) size = 4;
        if (size > bytes - pos) return false;
        uint32_t value = 0;
        for (unsigned n = 0; n < size; ++n) value |= (uint32_t)data[pos++] << (n * 8);
        unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (type == 1) {
            switch (tag) {
            case 0: if (value > 0xffff) return false; g.page = value; break;
            case 1: g.minimum = signed_value(value, size * 8); break;
            case 2: g.maximum = g.minimum < 0 ? (uint32_t)signed_value(value, size * 8) : value; break;
            case 7: g.size = value; break;
            case 8:
                if (!value || value > 255 || input_bits[0]) return false;
                g.id = (uint8_t)value; numbered = true; break;
            case 9: g.count = value; break;
            case 10: if (saves == 8) return false; saved[saves++] = g; break;
            case 11: if (!saves) return false; g = saved[--saves]; break;
            default: break; /* Physical units and logical maximum do not affect offsets. */
            }
        } else if (type == 2) {
            uint32_t usage = size == 4 ? value : (g.page << 16) | value;
            if (tag == 0 || tag == 1) {
                if (local.count == MAX_USAGES || local.pending) return false;
                local.usage[local.count++] = (struct range){usage, usage};
                local.pending = tag == 1;
            } else if (tag == 2) {
                if (!local.pending) return false;
                struct range *r = &local.usage[local.count - 1];
                if ((usage >> 16) != (r->first >> 16) || usage < r->first) return false;
                r->last = usage; local.pending = false;
            } else if (tag == 10) return false; /* Alternative usage sets. */
        } else if (type == 0) {
            if (local.pending) return false;
            if (tag == 10) {
                if (depth == 16) return false;
                collection[depth++] = interested;
                if (value == 1) interested = usage_at(&local,0) == (m ? 0x10002u : 0x10006u);
            } else if (tag == 12) {
                if (!depth) return false;
                interested = collection[--depth];
            } else if (tag == 8) {
                if (!depth || !g.size || !g.count || (numbered && !g.id)) return false;
                uint32_t start = input_bits[g.id];
                if (g.count > (65535u - start) / g.size) return false;
                input_bits[g.id] = (uint16_t)(start + g.count * g.size);
                if (interested) {
                    if (input_bits[g.id] > MAX_PACKET * 8) return false;
                    if (m ? !add_input(m,&g,&local,value,start) : !add_keys(k,&g,&local,value,start)) return false;
                }
            } else if (tag != 9 && tag != 11) return false;
            local.count = 0;
            local.pending = false;
        } else return false;
    }
    if (depth || saves || local.pending) return false;
    if (k) {
        k->numbered = numbered;
        for (unsigned i = 0; i < k->reports_used; ++i) {
            unsigned length = (input_bits[k->reports[i].id] + 7) / 8 + numbered;
            if (length > MAX_PACKET) return false;
            k->reports[i].bytes = length;
        }
        return k->letter && k->enter;
    }
    m->numbered = numbered;
    bool x = false, y = false;
    for (unsigned i = 0; i < m->count; ++i) {
        struct report *r = &m->reports[i];
        r->bytes = (input_bits[r->id] + 7) / 8 + m->numbered;
        if (r->bytes > MAX_PACKET) return false;
        x |= r->x.field.width != 0;
        y |= r->y.field.width != 0;
    }
    return x && y;
}

static uint32_t read_bits(const uint8_t *data, struct field f) {
    uint32_t raw = 0;
    for (unsigned i = 0; i < f.width; ++i) {
        unsigned bit = f.bit + i;
        raw |= (uint32_t)((data[bit / 8] >> (bit % 8)) & 1) << i;
    }
    return raw;
}

static uint32_t read_axis(const uint8_t *data, const struct axis *axis) {
    uint32_t raw = read_bits(data,axis->field);
    if (!axis->absolute) return (uint32_t)signed_value(raw,axis->field.width);
    int64_t value = axis->minimum < 0 ? (int64_t)signed_value(raw,axis->field.width) : (int64_t)raw;
    if (value <= axis->minimum) return 0;
    if (value >= axis->maximum) return 65535;
    return (uint32_t)((value - axis->minimum) * 65535 / (axis->maximum - axis->minimum));
}

static bool decode(struct mouse *m, const uint8_t *data, size_t bytes, uint32_t out[3]) {
    if (!bytes || bytes > MAX_PACKET) return false;
    for (unsigned i = 0; i < m->count; ++i) {
        const struct report *r = &m->reports[i];
        if (m->numbered && r->id != data[0]) continue;
        if (bytes < r->bytes) return false;
        data += m->numbered;
        for (unsigned b = 0; b < BUTTONS; ++b) {
            if (!r->button[b].width) continue;
            if (read_bits(data,r->button[b])) m->held |= 1u << b;
            else m->held &= ~(1u << b);
        }
        out[0] = read_axis(data,&r->x);
        out[1] = read_axis(data,&r->y);
        out[2] = m->held | (r->x.absolute ? 256u : 0u) | (r->y.absolute ? 512u : 0u);
        return true;
    }
    return false;
}

/* ABI shared with Drivers.Hid. Bind a native layout (0) or boot mouse (1),
 * decode a report (2), or discard button state after a lost report (3). */
uint32_t zos_hid_mouse(uint32_t op, uintptr_t data, uint32_t bytes, uintptr_t out) {
    if (op == 0) {
        struct mouse candidate = {0};
        if (!data || !bytes || bytes > 4096 || !parse_descriptor((const uint8_t *)data,bytes,&candidate,NULL))
            return 0;
        if (out < 3 || out > MAX_PACKET) return 0; /* Interrupt endpoint's maximum packet length. */
        for (unsigned i = 0; i < candidate.count; ++i)
            if (candidate.reports[i].bytes > out) return 0;
        active = candidate;
        return 1;
    }
    if (op == 1) {
        active = (struct mouse){.count = 1, .reports = {{.bytes = 3, .x.field = {8,8}, .y.field = {16,8},
              .button = {{0,1}, {1,1}, {2,1}}}}};
        return 1;
    }
    if (op == 2 && data && out) return decode(&active,(const uint8_t *)data,bytes,(uint32_t *)out);
    if (op == 3) {
        active.held = 0;
        return 1;
    }
    return 0;
}

/* Bind, decode, query a usage or clear all reports after a lost transfer. */
uint32_t zos_hid_keyboard(uint32_t op, uintptr_t data, uint32_t bytes, uintptr_t packet) {
    if (op == 0) {
        struct keyboard candidate = {0};
        if (!data || !bytes || bytes > 4096 || !packet || packet > MAX_PACKET ||
            !parse_descriptor((const uint8_t *)data,bytes,NULL,&candidate)) return 0;
        for (unsigned i = 0; i < candidate.reports_used; ++i)
            if (candidate.reports[i].bytes > packet) return 0;
        keys = candidate;
        return 1;
    }
    for (unsigned i = 0; i < keys.reports_used; ++i) {
        struct key_report *r = &keys.reports[i];
        if (op == 3) { memset(r->down,0,sizeof r->down); continue; }
        if (op == 2) {
            if (bytes < 256 && (r->down[bytes/8] & (1u << (bytes%8)))) return 1;
            continue;
        }
        const uint8_t *report = (const uint8_t *)data;
        if (op != 1 || !report || bytes < r->bytes || bytes > MAX_PACKET ||
            (keys.numbered && r->id != *report)) continue;
        uint8_t down[32] = {0};
        for (unsigned j = 0; j < keys.spans_used; ++j) {
            const struct key_span *s = &keys.spans[j];
            if (s->report != i) continue;
            for (unsigned n = 0; n < s->count; ++n) {
                struct field f = {s->bit+n*s->width,s->width};
                unsigned val = read_bits(report + keys.numbered,f);
                unsigned usage = s->first + n;
                if (s->array) {
                    if (val < s->logical_min) continue;
                    usage = s->first + val - s->logical_min;
                    if (usage > s->last) continue;
                    if (usage >= 1 && usage <= 3) return 0; /* Array rollover. */
                } else if (!val) continue;
                if (usage >= 4) down[usage/8] |= 1u << (usage%8);
            }
        }
        if (!memcmp(down,r->down,sizeof down)) return 0;
        memcpy(r->down,down,sizeof down);
        return 1;
    }
    return 0;
}
