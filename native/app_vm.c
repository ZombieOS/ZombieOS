/* An interpreter for the portable ZSBC desktop subset. All bytecode
 * operands are decoded into bounded records before execution. Interpreted
 * code can only manipulate its own state, drawing model and input snapshot. */
#include "app_vm.h"
#include "zss.h"
#include "desktop_pages.h"
#include <stdbool.h>
#include <limits.h>
#include <string.h>

extern uint32_t zos_ui_glyph_width(uint8_t ch, uint32_t size);
extern uint32_t zos_ui_glyph(uint8_t, uintptr_t, uintptr_t, uint32_t, uint32_t, uintptr_t);
extern void zk_graphics_rectangle(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t);
extern void zk_graphics_text(uintptr_t, uintptr_t, const char *, uint32_t, uintptr_t);
extern void zk_serial_write(const char *);

enum {
    ELEMENTS = 32,
    MODULES = 4,
    FUNCTIONS = 48,
    GLOBALS = 64,
    OPS = 2048,
    LOCALS = 24,
    STACK = 32,
    TEXT = 160,
    LINES = 16,
    SLICE = 4096
};
enum { NUMBER = 1, STRING = 2, STATUS = 4, NIL = 8 };
enum { DESIGN = 1, LABEL = 2, BUTTON = 3, TEXT_INPUT = 5, CONTAINER = 7 };
enum opcode {
    NUMBER_LITERAL = 1,
    STR_LITERAL,
    LOAD,
    ASSIGN_NUM,
    LOCAL_NUM,
    ADD,
    GE,
    PRINT = 9,
    JUMP_FALSE = 13,
    JUMP,
    BOOLEAN,
    GT,
    AND,
    ASSIGN = 21,
    EQ = 23,
    LT,
    LE,
    OR,
    RETURN,
    RETURN_FALSE,
    LOAD_PATH,
    SUB = 33,
    MUL,
    DIV,
    MOD,
    NE,
    NOT,
    NEG,
    LOCAL_STR = 41,
    NULL_LITERAL = 46,
    UI_SET,
    WAIT,
    UI_VALUE = 50,
    LOCAL_VALUE = 53,
    FILE_READ = 54, FILE_EXISTS = 55, FILE_WRITE = 56,
    PRINT_UPDATE = 59,
    QUIT,
    QUIT_MODE = 71,
    LOCAL_BOOL
};

typedef struct {
    const uint8_t *p;
    unsigned n;
} Text;
typedef struct {
    const uint8_t *p;
    size_t n;
    bool ok;
} Reader;
enum { DOCUMENT_LIMIT = 1024 * 1024, STRING_BUDGET = 4 * DOCUMENT_LIMIT };
struct shared_text { unsigned refs, n; char bytes[]; };
typedef struct {
    uint8_t type;
    int32_t number;
    char text[TEXT];
    struct shared_text *large;
} Value;
typedef struct {
    Text name;
    unsigned room;
    Value value;
} Slot;
typedef struct {
    unsigned code, count, flags, module, room;
    Text name, room_name;
} Function;
typedef struct {
    unsigned op;
    Text a, b;
    int32_t num;
    unsigned param;
} Ins;
typedef struct {
    Text name, callback;
    char label[TEXT];
    int x, y, w, h;
    struct zos_zss_style style;
    uint32_t hover_bg, hover_fg;
    struct {
        uint8_t *data;
        unsigned n, capacity, max_chars, characters, caret, anchor, top, left;
        unsigned lines, metric_at, line, column;
        bool multiline, wrap, crlf, changed;
    } edit;
    bool visible, header, menu, overlay, track_metrics, has_hover_bg, has_hover_fg;
    unsigned kind, parent;
    int anchor_x, anchor_y;
} Element;
typedef struct {
    Text file;
} Module;
struct vm_state {
    struct zos_package pkg;
    Module modules[MODULES];
    unsigned nmodules, rooms;
    Function funcs[FUNCTIONS];
    unsigned nfuncs;
    Ins code[OPS];
    unsigned ncode;
    Slot globals[GLOBALS], locals[LOCALS];
    unsigned nglobals, nlocals;
    Value stack[STACK];
    unsigned sp;
    Element ui[ELEMENTS];
    unsigned nels;
    unsigned input_bytes;
    bool has_inputs, confirm_close, scalable;
    bool metrics_pending, check_baseline;
    unsigned drag_input, hover;
    Text dismiss, on_change, baseline_module, baseline_room, baseline_name;
    unsigned design_element;
    Text window;
    uint32_t bg, keys, prevkeys, delay, width, height;
    unsigned pc, ticks, lines, selected;
    uint8_t console_phase, console_next;
    int fn;
    bool active, dirty;
    char console[LINES][TEXT];
    char modified_title[TEXT+2];
    const char *error;
    const char *io_error;
    unsigned string_bytes, session;
    size_t string_pages;
    bool document_grant, document_read, user_event;
};

/* The desktop dispatches one callback at a time on the boot CPU. Each
 * window owns a separate allocation which remains live across selections. */
static struct vm_state *selected_vm;
#define vm (*selected_vm)

size_t zos_app_vm_state_bytes(void) { return sizeof(struct vm_state); }
void zos_app_vm_select(void *state) { selected_vm = state; }

static bool fail(const char *message) {
    if (!vm.error)
        vm.error = message;
    return false;
}
extern uint32_t zos_document_io(uint32_t op, uint32_t session, uint32_t index,
                                uintptr_t name, uint32_t name_len, uintptr_t data, uint32_t size);
static uint32_t document_io(unsigned op, Text name, void *data, unsigned size) {
    return zos_document_io(op,vm.session,UINT32_MAX,(uintptr_t)name.p,name.n,(uintptr_t)data,size);
}
static void release_value(Value *v) {
    if (v->large && !--v->large->refs) {
        vm.string_bytes -= v->large->n;
        vm.string_pages -= zos_desktop_allocation_bytes(v->large);
        zos_desktop_free(v->large);
    }
    v->large = NULL;
}
static void assign_value(Value *to, const Value *from) {
    if (from->large) ++from->large->refs;
    release_value(to);
    *to = *from;
}
static char *reserve_text(Value *v, unsigned n) {
    if (n > DOCUMENT_LIMIT || n > STRING_BUDGET - vm.string_bytes) return NULL;
    if (n >= TEXT) {
        v->large = zos_desktop_alloc(sizeof(*v->large) + n + 1);
        if (!v->large) return NULL;
        v->large->refs=1; v->large->n=n; vm.string_bytes+=n;
        vm.string_pages+=zos_desktop_allocation_bytes(v->large);
    }
    v->type = STRING;
    char *dst = v->large ? v->large->bytes : v->text;
    dst[n] = 0;
    return dst;
}
static bool set_text(Value *v, Text t) {
    Value next = {0};
    char *dst = reserve_text(&next,t.n);
    if (!dst) return fail("Not enough memory for this Z# text value.");
    if (t.n) memcpy(dst,t.p,t.n);
    release_value(v);
    *v=next;
    return true;
}
static void drop(void) { release_value(&vm.stack[--vm.sp]); }
static void clear_frame(void) {
    while (vm.sp) drop();
    while (vm.nlocals) release_value(&vm.locals[--vm.nlocals].value);
}
static size_t length(const char *s) {
    size_t n = 0;
    while (s[n])
        ++n;
    return n;
}
static bool equal(Text a, Text b) {
    if (a.n != b.n)
        return false;
    for (unsigned i = 0; i < a.n; i++)
        if (a.p[i] != b.p[i])
            return false;
    return true;
}
static Text lit(const char *s) {
    return (Text){(const uint8_t *)s, (unsigned)length(s)};
}
static Text value_text(const Value *v) {
    return v->large ? (Text){(const uint8_t *)v->large->bytes,v->large->n} : lit(v->text);
}
static bool is(Text a, const char *s) {
    return equal(a, lit(s));
}
static bool copy_text(char dst[TEXT], Text src) {
    if (src.n >= TEXT)
        return fail("Text exceeds the guest runtime limit.");
    for (unsigned i = 0; i < src.n; i++)
        dst[i] = (char)src.p[i];
    dst[src.n] = 0;
    return true;
}
static Text take(Reader *r, unsigned n) {
    if (!r->ok || n > r->n) {
        r->ok = false;
        return (Text){0};
    }
    Text t = {r->p, n};
    r->p += n;
    r->n -= n;
    return t;
}
static unsigned u8(Reader *r) {
    Text t = take(r, 1);
    return t.n ? t.p[0] : 0;
}
static unsigned flag(Reader *r) {
    unsigned value = u8(r);
    if (value > 1)
        r->ok = false;
    return value;
}
static uint32_t u32(Reader *r) {
    Text t = take(r, 4);
    if (!t.n)
        return 0;
    return t.p[0] | ((uint32_t)t.p[1] << 8) | ((uint32_t)t.p[2] << 16) | ((uint32_t)t.p[3] << 24);
}
static Text string(Reader *r) {
    uint32_t len = u32(r);
    if (len > 1024) {
        r->ok = false;
        return (Text){0};
    }
    Text t = take(r, len);
    for (unsigned i = 0; i < t.n; i++)
        if (!t.p[i]) {
            r->ok = false;
            return (Text){0};
        }
    return t;
}
static unsigned count(Reader *r, unsigned max) {
    unsigned n = u32(r);
    if (n > max) {
        r->ok = false;
        return 0;
    }
    return n;
}
static bool integer(Text t, int32_t *out) {
    unsigned i = 0;
    bool negative = t.n && t.p[0] == '-';
    if (negative)
        i++;
    if (i == t.n)
        return false;
    int64_t n = 0;
    for (; i < t.n; i++) {
        unsigned c = t.p[i];
        if (c < '0' || c > '9')
            return false;
        n = n * 10 + c - '0';
        if (n > (int64_t)INT32_MAX + negative)
            return false;
    }
    *out = (int32_t)(negative ? -n : n);
    return true;
}
static bool color(Text t, uint32_t *rgb) {
    if (t.n != 7 || t.p[0] != '#')
        return false;
    uint32_t v = 0;
    for (unsigned i = 1; i < 7; i++) {
        unsigned c = t.p[i], d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return false;
        v = (v << 4) | d;
    }
    *rgb = v;
    return true;
}
static bool imports(Reader *r) {
    unsigned n = count(r, 128);
    for (unsigned i = 0; i < n; i++) {
        string(r);
        u32(r);
    }
    return r->ok;
}
static bool measure(Text t, unsigned unit, int *result) {
    int32_t n;
    if (!integer(t, &n) || n < -8192 || n > 8192 || (unit != 1 && unit != 2 && unit != 0))
        return false;
    *result = n * (unit == 1 ? 4 : 1);
    return true;
}
#include "app_vm_text.inc"
static bool property(Element *e, Text name, unsigned type, Text v, unsigned unit) {
    if (is(name,"scalable") && e->kind==DESIGN) { vm.scalable=is(v,"alive"); return true; }
    if (is(name,"anchorX")) { e->anchor_x=is(v,"left") ? -1 : is(v,"right") ? 1 : 0; return true; }
    if (is(name,"anchorY")) { e->anchor_y=is(v,"top") ? -1 : is(v,"bottom") ? 1 : 0; return true; }
    if (is(name,"textAlign")) {
        if (!is(v,"left") && !is(v,"center") && !is(v,"right")) return false;
        e->style.align = is(v,"left") ? -1 : is(v,"right") ? 1 : 0;
        return true;
    }
    if (is(name, "__parent")) {
        int32_t parent;
        if (!integer(v,&parent) || parent<1 || (unsigned)parent>(unsigned)(e-vm.ui) ||
            vm.ui[parent-1].kind != CONTAINER) return false;
        e->parent=(unsigned)parent;
        return true;
    }
    if (e->kind == TEXT_INPUT) {
        if (is(name, "type")) return is(v, "text");
        if (is(name, "submit") && type == 7) { e->callback = v; return true; }
        if (is(name, "contents")) return type == 8 || input_set_text(e, v);
        if (is(name, "display")) return copy_text(e->label, v);
        if (is(name, "focus")) { input_focus(e, is(v, "alive")); return true; }
        if (is(name, "multiline")) { e->edit.multiline = is(v, "alive"); return true; }
        if (is(name, "wrap")) { e->edit.wrap = is(v, "alive"); return true; }
        if (is(name, "maxLength")) {
            int32_t count;
            if (!integer(v, &count) || count < 1) return false;
            e->edit.max_chars = (unsigned)count;
            return true;
        }
    }
    if (is(name, "background") || is(name, "buttonColor") || is(name, "backgroundColor")) {
        if (!color(v, &e->style.bg))
            return false;
        if (e->kind == DESIGN)
            vm.bg = e->style.bg;
    } else if (is(name, "fontSize") || is(name, "borderRadius") || is(name, "borderWidth") || is(name, "padding")) {
        int px = 0;
        if (!measure(v, unit, &px) || px < 0) return false;
        if (is(name, "fontSize")) e->style.font_px = (unsigned)px;
        else if (is(name, "borderRadius")) e->style.radius = (unsigned)px;
        else if (is(name, "borderWidth")) e->style.border_px = (unsigned)px;
        else e->style.padding = (unsigned)px;
    } else if (is(name, "borderColor")) {
        return color(v, &e->style.border);
    } else if (is(name, "textColor") || is(name, "color")) {
        if (!color(v, &e->style.fg))
            return false;
    } else if (is(name, "content") || is(name, "text") || is(name, "title")) {
        if (is(name,"title") && v.n >= sizeof e->label) v.n = sizeof e->label-1;
        return copy_text(e->label, v);
    } else if (is(name, "left") && type == 7)
        e->callback = v;
    else if (is(name, "width"))
        return measure(v, unit, &e->w) && e->w > 0;
    else if (is(name, "height"))
        return measure(v, unit, &e->h) && e->h > 0;
    else if (is(name, "locationX"))
        return measure(v, unit, &e->x);
    else if (is(name, "locationY"))
        return measure(v, unit, &e->y);
    else if (is(name, "visible"))
        e->visible = is(v, "alive");
    /* Optional design/appearance hints have no host side effects. A model
     * requesting another element class is rejected by parse_window. */
    return true;
}
static bool parse_window(Reader *r) {
    flag(r);
    vm.window = string(r);
    imports(r);
    unsigned n = count(r, ELEMENTS);
    vm.nels = n;
    for (unsigned i = 0; i < n; i++) {
        Element *e = &vm.ui[i];
        flag(r);
        e->kind = u8(r);
        if (e->kind == DESIGN) vm.design_element=i;
        Text variant = string(r);
        e->name = string(r);
        if ((e->kind < DESIGN || e->kind > BUTTON) && e->kind != TEXT_INPUT && e->kind != CONTAINER)
            return fail("Unsupported Z# window element.");
        e->header = is(variant, "header") || is(variant, "Header");
        e->visible = true;
        e->w = e->kind == DESIGN ? 0 : 220;
        e->h = e->kind == DESIGN ? 0 : 40;
        e->style.bg = (e->kind == LABEL || e->kind == CONTAINER) ? 0xff000000u : e->kind == DESIGN ? vm.bg : 0x30653d;
        e->style.fg = 0xe4f3e6;
        e->style.caret = 0xa9ee83;
        if (e->kind == TEXT_INPUT) {
            vm.has_inputs = true;
            e->edit.max_chars = DOCUMENT_LIMIT;
            e->edit.wrap = true;
            e->style.bg = 0xffffff;
            e->style.fg = 0x172b20;
            e->style.font_px = 15;
            e->style.caret = 0x2d6747;
            e->style.selection_bg = 0xc4ddc9;
            e->style.selection_fg = 0x172b20;
            e->style.align = -1;
            e->edit.lines = e->edit.line = e->edit.column = 1;
        }
        unsigned nprops = count(r, 128);
        for (unsigned j = 0; j < nprops; j++) {
            Text name = string(r), v = {0};
            unsigned type = u8(r), unit = 0;
            switch (type) {
            case 1:
            case 3:
            case 5:
            case 7:
                v = string(r);
                break;
            case 2:
                v = flag(r) ? lit("alive") : lit("dead");
                break;
            case 4:
                v = string(r);
                unit = u8(r);
                break;
            case 6:
            case 9: {
                unsigned items = count(r, 128);
                for (unsigned k = 0; k < items; k++)
                    string(r);
                break;
            }
            case 8:
                break;
            default:
                return fail("Invalid Z# window property.");
            }
            if (!r->ok || !property(e, name, type, v, unit))
                return fail("Unsupported Z# window property value.");
        }
    }
    return r->ok;
}
/* Z# applies project styles in path order after the script's inline window
 * properties. Resolve these once per window so frames and clicks stay cheap. */
struct stylesheet { struct zos_span path, body; };
static int path_compare(struct zos_span a, struct zos_span b) {
    size_t n = a.size < b.size ? a.size : b.size;
    for (size_t i = 0; i < n; ++i)
        if (a.data[i] != b.data[i]) return (int)a.data[i] - (int)b.data[i];
    return (a.size > b.size) - (a.size < b.size);
}
static bool apply_styles(void) {
    enum { MAX_SHEETS = 32 };
    struct stylesheet sheets[MAX_SHEETS];
    unsigned count = 0;
    size_t total = 0;
    struct zos_span entries = vm.pkg.entries;
    while (entries.size) {
        struct stylesheet sheet;
        if (zos_package_next(&entries, &sheet.path, &sheet.body) != ZOS_PKG_OK)
            return fail("Invalid style resource.");
        if (sheet.path.size < 4 ||
            !is((Text){sheet.path.data + sheet.path.size - 4, 4}, ".zss")) continue;
        if (count == MAX_SHEETS || sheet.body.size > ZOS_ZSS_MAX_BYTES - total)
            return fail("ZSS exceeds the guest style budget.");
        total += sheet.body.size;
        unsigned j = count++;
        while (j && path_compare(sheets[j-1].path, sheet.path) > 0) {
            sheets[j] = sheets[j-1];
            --j;
        }
        sheets[j] = sheet;
    }
    if (!count) return true;
    char window[1025], name[1025]; /* string() limits identifiers to 1024 bytes. */
    for (unsigned i = 0; i < vm.window.n; ++i) window[i] = (char)vm.window.p[i];
    window[vm.window.n] = 0;
    for (unsigned i = 0; i < vm.nels; ++i) {
        Element *e = &vm.ui[i];
        for (unsigned k = 0; k < e->name.n; ++k) name[k] = (char)e->name.p[k];
        name[e->name.n] = 0;
        struct zos_zss_style hover=e->style;
        for (unsigned j = 0; j < count; ++j) {
            zos_zss_apply(sheets[j].body, window, name, NULL, &e->style);
            if (e->kind==BUTTON) zos_zss_apply(sheets[j].body,window,name,"hover",&hover);
        }
        e->has_hover_bg=e->kind==BUTTON && hover.bg!=e->style.bg;
        e->has_hover_fg=e->kind==BUTTON && hover.fg!=e->style.fg;
        e->hover_bg=hover.bg;
        e->hover_fg=hover.fg;
        if (e->style.width) e->w = (int)e->style.width;
        if (e->style.height) e->h = (int)e->style.height;
        if (e->kind == DESIGN) vm.bg = e->style.bg;
    }
    return true;
}
static bool scalar(Reader *r, unsigned type, Value *v) {
    v->type = type;
    if (type == NUMBER)
        return integer(string(r), &v->number);
    if (type == STRING)
        return set_text(v, string(r));
    if (type == STATUS) {
        unsigned x = u8(r);
        v->number = (int32_t)x;
        return x <= 1;
    }
    return false;
}
static bool instruction(Reader *r, Ins *s) {
    s->op = u8(r);
    switch (s->op) {
    case NUMBER_LITERAL:
        if (!integer(string(r), &s->num))
            return fail("Guest arithmetic supports signed 32-bit integers.");
        break;
    case STR_LITERAL:
    case LOAD:
    case ASSIGN_NUM:
    case LOCAL_NUM:
    case LOCAL_STR:
    case ASSIGN:
    case LOCAL_BOOL:
    case LOCAL_VALUE:
    case UI_VALUE:
        s->a = string(r);
        break;
    case BOOLEAN:
        s->num = (int32_t)u32(r);
        if (s->num != 0 && s->num != 1)
            return false;
        break;
    case LOAD_PATH:
        s->a = string(r);
        s->param = u32(r);
        break;
    case UI_SET:
        s->a = string(r);
        s->num = (int32_t)u32(r);
        s->param = u32(r);
        s->b = string(r);
        break;
    case JUMP:
    case JUMP_FALSE:
        s->param = u32(r);
        break;
    case WAIT:
        if (!integer(string(r), &s->num) || s->num < 0)
            return fail("Unsupported Z# wait duration.");
        break;
    case ADD:
    case GE:
    case PRINT:
    case GT:
    case AND:
    case EQ:
    case LT:
    case LE:
    case OR:
    case RETURN:
    case RETURN_FALSE:
    case SUB:
    case MUL:
    case DIV:
    case MOD:
    case NE:
    case NOT:
    case NEG:
    case FILE_READ:
    case FILE_EXISTS:
    case FILE_WRITE:
    case NULL_LITERAL:
    case PRINT_UPDATE:
    case QUIT:
    case QUIT_MODE:
        break;
    default:
        return fail("This Z# instruction needs a newer guest runtime.");
    }
    return r->ok;
}
/* Gen 2 can append ZSL1 locations in function order. Validate them in place
 * without retaining debug records in each open window. */
static bool source_map(Reader *r, unsigned first_function) {
    if (!is(take(r, 4), "ZSL1"))
        return false;
    string(r); /* Project-relative source path. */
    for (unsigned i = first_function; i < vm.nfuncs; ++i) {
        u32(r); /* Function body line, zero when unknown. */
        unsigned instructions = vm.funcs[i].count;
        unsigned locations = count(r, instructions);
        unsigned previous = 0;
        for (unsigned j = 0; j < locations; ++j) {
            unsigned offset = u32(r);
            unsigned line = u32(r);
            unsigned column = u32(r);
            if (offset >= instructions || (j && offset <= previous) || !line || !column)
                return false;
            previous = offset;
        }
    }
    return r->ok && !r->n;
}
static bool parse_module(struct zos_span bc, Text file, unsigned kind) {
    if (vm.nmodules >= MODULES)
        return fail("Too many bytecode modules.");
    Reader r = {bc.data, bc.size, true};
    if (!is(take(&r, 4), "ZSBC"))
        return fail("Invalid Z# bytecode header.");
    uint32_t version = u32(&r);
    if (!zos_supported_bytecode(version))
        return fail("Unsupported Z# bytecode version.");
    if (!equal(string(&r), (Text){vm.pkg.pid.data, (unsigned)vm.pkg.pid.size}))
        return fail("Bytecode project ID mismatch.");
    take(&r, 64);
    Text source = string(&r);
    if (file.n && version == (34u << 16) && !equal(source, file))
        return fail("Z# callback module name mismatch.");
    unsigned type = u8(&r), has_window = u8(&r);
    if (type != kind || has_window != (kind == 1))
        return fail("Wrong Z# startup or callback module type.");
    unsigned module = vm.nmodules++;
    vm.modules[module].file = file.n ? file : source;
    if (has_window && !parse_window(&r))
        return false;
    unsigned first_function = vm.nfuncs;
    unsigned nr = count(&r, 32);
    for (unsigned i = 0; i < nr; i++) {
        unsigned room = vm.rooms++;
        unsigned visibility = u8(&r);
        if (visibility > 2)
            return fail("Invalid Z# room visibility.");
        if (u8(&r) > 1)
            return fail("Unsupported Z# room flags.");
        string(&r);
        string(&r);
        Text rn = string(&r);
        imports(&r);
        if (u32(&r) != 0)
            return fail("Z# JSON schemas need an extended runtime.");
        unsigned nv = count(&r, GLOBALS - vm.nglobals);
        for (unsigned j = 0; j < nv; j++) {
            Slot *v = &vm.globals[vm.nglobals++];
            flag(&r);
            flag(&r);
            unsigned ty = u8(&r);
            v->room = room;
            v->name = string(&r);
            if (!scalar(&r, ty, &v->value))
                return fail("Unsupported Z# variable type or value.");
        }
        unsigned nf = count(&r, FUNCTIONS - vm.nfuncs);
        for (unsigned j = 0; j < nf; j++) {
            Function *f = &vm.funcs[vm.nfuncs++];
            unsigned public_ = flag(&r);
            flag(&r);
            unsigned disabled = flag(&r), ret = u8(&r);
            f->flags = (public_ && visibility == 1) | (disabled << 1);
            f->name = string(&r);
            f->room_name = rn;
            f->room = room;
            f->module = module;
            if (ret || u32(&r) != 0 || u32(&r) != 0)
                return fail("Unsupported Z# function signature.");
            f->count = count(&r, OPS - vm.ncode);
            f->code = vm.ncode;
            for (unsigned k = 0; k < f->count; k++) {
                Ins *ins = &vm.code[vm.ncode++];
                if (!instruction(&r, ins))
                    return false;
                if ((ins->op == JUMP || ins->op == JUMP_FALSE) && ins->param > f->count)
                    return fail("Invalid Z# branch.");
            }
        }
    }
    if (r.ok && r.n && version == (34u << 16) && !source_map(&r, first_function))
        return fail("Invalid Z# source map.");
    if (!r.ok || r.n)
        return fail("Malformed or oversized Z# bytecode.");
    return true;
}
static unsigned format_int(int32_t n, char out[16]) {
    char reversed[10];
    unsigned count = 0, used = 0;
    uint32_t v = n < 0 ? (uint32_t)(-(int64_t)n) : (uint32_t)n;
    do {
        reversed[count++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    if (n < 0)
        out[used++] = '-';
    while (count)
        out[used++] = reversed[--count];
    out[used] = 0;
    return used;
}
static Text display_value(const Value *v, char number[16]) {
    if (v->type == NUMBER) {
        unsigned n = format_int(v->number, number);
        return (Text){(const uint8_t *)number, n};
    }
    if (v->type == STRING)
        return value_text(v);
    if (v->type == STATUS)
        return lit(v->number ? "alive" : "dead");
    return lit("null");
}
static void print_value(const Value *v, bool update) {
    char number[16];
    Text line = display_value(v, number);
    if (line.n >= TEXT) line.n=TEXT-1;
    if (!update || !vm.lines) {
        if (vm.lines == LINES) {
            for (unsigned i = 1; i < LINES; i++)
                copy_text(vm.console[i - 1], lit(vm.console[i]));
        } else
            vm.lines++;
    }
    copy_text(vm.console[vm.lines - 1], line);
    vm.dirty = true;
}
static Slot *variable(const Function *f, Text name, bool local_only) {
    for (unsigned i = vm.nlocals; i; i--)
        if (equal(vm.locals[i - 1].name, name))
            return &vm.locals[i - 1];
    if (!local_only)
        for (unsigned i = 0; i < vm.nglobals; i++)
            if (vm.globals[i].room == f->room && equal(vm.globals[i].name, name))
                return &vm.globals[i];
    return 0;
}
static bool store_value(const Function *f, Text name, unsigned declared, const Value *value) {
    Slot *v = variable(f, name, declared != 0);
    if (declared && !v) {
        if (vm.nlocals == LOCALS)
            return fail("Too many Z# local variables.");
        v = &vm.locals[vm.nlocals++];
        v->name = name;
        v->value.type = 0;
    }
    if (!v || (v->value.type && v->value.type != value->type) ||
        (declared != 0 && declared != 255 && value->type != declared))
        return fail("Invalid Z# variable assignment.");
    assign_value(&v->value, value);
    return true;
}
static bool split(Text *s, uint8_t sep, Text *first) {
    for (unsigned i = 0; i < s->n; i++)
        if (s->p[i] == sep) {
            *first = (Text){s->p, i};
            s->p += i + 1;
            s->n -= i + 1;
            return true;
        }
    return false;
}
static bool input(Text path, Value *v) {
    Text api, device;
    if (!split(&path, '.', &api) || !split(&path, '.', &device))
        return fail("Invalid Z# property path.");
    if (equal(api,vm.window)) {
        for (unsigned i=0;i<vm.nels;i++) {
            Element *e=&vm.ui[i];
            if (e->kind!=TEXT_INPUT || !equal(e->name,device)) continue;
            if (is(path,"contents")) return set_text(v,input_get_text(e));
            v->type=NUMBER;
            if (is(path,"totalcharacters")) v->number=(int32_t)e->edit.characters;
            else if (is(path,"totallines")) v->number=(int32_t)e->edit.lines;
            else if (is(path,"currentline") || is(path,"currentcolumn")) {
                input_metrics_to(e,e->edit.caret);
                v->number=(int32_t)(is(path,"currentline") ? e->edit.line : e->edit.column);
            } else break;
            return true;
        }
        return fail("Unknown Z# window input property.");
    }
    if (!is(api, "input") || !is(device, "key"))
        return fail("Unsupported Z# game input or scene property.");
    unsigned bit;
    if (is(path, "larrow") || is(path, "a"))
        bit = 0;
    else if (is(path, "rarrow") || is(path, "d"))
        bit = 1;
    else if (is(path, "uarrow") || is(path, "w"))
        bit = 2;
    else if (is(path, "darrow") || is(path, "s"))
        bit = 3;
    else if (is(path, "space"))
        bit = 4;
    else if (is(path, "enter"))
        bit = 5;
    else
        return fail("This key is outside the guest input profile.");
    v->type = STATUS;
    v->number = (vm.keys >> bit) & 1;
    return true;
}
static bool set_ui(Text path, unsigned type, Text value, unsigned unit) {
    Text win, element;
    if (!split(&path, '.', &win) || !split(&path, '.', &element) || !equal(win, vm.window))
        return fail("Invalid Z# window property path.");
    for (unsigned i = 0; i < vm.nels; i++) {
        Element *e = &vm.ui[i];
        if (equal(e->name, element)) {
            if (!(is(path, "background") || is(path, "title") || is(path, "content") || is(path, "contents") || is(path, "focus") || is(path, "text") ||
                  is(path, "visible") || is(path, "color") || is(path, "buttonColor") || is(path,"textAlign") ||
                  is(path, "textColor") || is(path, "width") || is(path, "height") ||
                  is(path, "locationX") || is(path, "locationY")))
                return fail("Unsupported live window property.");
            vm.dirty = true;
            return property(e, path, type, value, unit) || fail("Unsupported live window value.");
        }
    }
    return fail("Window element missing.");
}
static bool binary(unsigned op, Value *a, const Value *b) {
    if (op == ADD && (a->type == STRING || b->type == STRING)) {
        char lhs[16], rhs[16];
        Text x = display_value(a, lhs), y = display_value(b, rhs);
        Value result={0};
        char *dst=reserve_text(&result,x.n+y.n);
        if (!dst) return fail("Result text exceeds the guest memory limit.");
        if (x.n) memcpy(dst,x.p,x.n);
        if (y.n) memcpy(dst+x.n,y.p,y.n);
        release_value(a);
        *a=result;
        return true;
    }
    if (op == EQ || op == NE) {
        if (a->type != b->type && a->type != NIL && b->type != NIL)
            return fail("Z# equality type mismatch.");
        bool same = a->type == b->type;
        if (same && a->type == STRING)
            same = equal(value_text(a), value_text(b));
        else if (same && a->type != NIL)
            same = a->number == b->number;
        release_value(a);
        a->number = op == EQ ? same : !same;
        a->type = STATUS;
        return true;
    }
    if (op == OR || op == AND) {
        if (a->type != STATUS || b->type != STATUS)
            return fail("Boolean operands required.");
        a->number = op == AND ? a->number && b->number : a->number || b->number;
        return true;
    }
    if (a->type != NUMBER || b->type != NUMBER)
        return fail("Integer operands required.");
    int64_t x = a->number, y = b->number, n;
    switch (op) {
    case ADD:
        n = x + y;
        break;
    case SUB:
        n = x - y;
        break;
    case MUL:
        n = x * y;
        break;
    case DIV:
    case MOD:
        if (!y)
            return fail("Z# division by zero.");
        if (op == DIV && x % y)
            return fail("Fractional arithmetic requires an extended runtime.");
        n = op == DIV ? x / y : x % y;
        break;
    case GE:
    case GT:
    case LT:
    case LE:
        a->number = op == GE ? x >= y : op == GT ? x > y : op == LT ? x < y : x <= y;
        a->type = STATUS;
        return true;
    default:
        return false;
    }
    if (n < INT32_MIN || n > INT32_MAX)
        return fail("Z# integer exceeds the guest runtime limit.");
    a->number = (int32_t)n;
    return true;
}
static void start(unsigned index) {
    vm.fn = (int)index;
    vm.pc = 0;
    clear_frame();
    vm.delay = 0;
    vm.ticks = 0;
}
// Text documents may contain CRLF, LF, TAB and UTF-8. Reject binary data
// before it can reach a text control or appear as a truncated C string.
static bool valid_text(const uint8_t *p, unsigned n) {
    for (unsigned i=0;i<n;) {
        unsigned c=p[i++];
        if (c<128) {
            if ((c<32 && c!=9 && c!=10 && c!=13) || c==127) return false;
            continue;
        }
        unsigned rest=c<224 ? 1 : c<240 ? 2 : 3;
        if (c<194 || c>244 || rest>n-i) return false;
        if ((c==224 && p[i]<160) || (c==237 && p[i]>=160) ||
            (c==240 && p[i]<144) || (c==244 && p[i]>=144)) return false;
        while (rest--) if ((p[i++]&192)!=128) return false;
    }
    return true;
}
static bool file_error(const char *message) {
    vm.io_error=message;
    vm.fn=-1;
    vm.dirty=true;
    clear_frame();
    zk_serial_write("ZOS_APP_DOCUMENT_ERROR\n");
    return true;
}
static void log_document(const char *event, unsigned bytes) {
    char digits[16];
    format_int((int32_t)bytes,digits);
    zk_serial_write(event); zk_serial_write(digits); zk_serial_write("\n");
}
static bool file_operation(unsigned op) {
    unsigned arguments=op==FILE_WRITE ? 2 : 1;
    if (vm.sp<arguments) return fail("Missing Z# file operands.");
    Value *path=&vm.stack[vm.sp-arguments], *body=&vm.stack[vm.sp-1];
    if (path->type!=STRING || (op==FILE_WRITE && body->type!=STRING))
        return fail("File operations require text operands.");
    if (!vm.document_grant || !vm.user_event) return fail("File operation requires an interactive document window.");
    Text name=value_text(path);
    if (!name.n || name.n>255) return file_error("Enter a file name in this folder.");
    if (op==FILE_WRITE) {
        Text data=value_text(body);
        if (document_io(5,name,(void *)data.p,data.n)!=1)
            return file_error("Could not save. Check the filename, folder and writable disk.");
        input_saved(data);
        log_document("ZOS_APP_DOCUMENT_SAVED bytes=",data.n);
        drop(); drop();
    } else {
        uint32_t n=document_io(2,name,NULL,0);
        if (op==FILE_EXISTS) {
            release_value(path); path->type=STATUS; path->number=n!=UINT32_MAX;
        } else {
            if (n>DOCUMENT_LIMIT) return file_error("Cannot open this file. Choose a text file up to 1 MiB.");
            Value result={0};
            char *dst=reserve_text(&result,n);
            if (!dst || document_io(4,name,dst,n)!=n || !valid_text((const uint8_t *)dst,n) ||
                document_io(6,name,dst,n)!=1) {
                release_value(&result);
                return file_error("Cannot read this file as UTF-8 text.");
            }
            release_value(path); *path=result;
            vm.document_read=true;
            log_document("ZOS_APP_DOCUMENT_READ bytes=",n);
        }
    }
    vm.io_error=NULL;
    return true;
}
static bool run_slice(void) {
    for (unsigned step = 0; step < SLICE && vm.fn >= 0; step++) {
        const Function *f = &vm.funcs[vm.fn];
        if (vm.pc >= f->count) {
            vm.fn = -1;
            break;
        }
        const Ins *s = &vm.code[f->code + vm.pc++];
        unsigned op = s->op;
        Value *a = vm.sp ? &vm.stack[vm.sp - 1] : 0;
        switch (op) {
        case NUMBER_LITERAL:
        case STR_LITERAL:
        case BOOLEAN:
        case NULL_LITERAL:
        case LOAD:
        case LOAD_PATH:
            if (vm.sp == STACK)
                return fail("Z# value stack full.");
            a = &vm.stack[vm.sp++];
            if (op == LOAD) {
                Slot *v = variable(f, s->a, false);
                if (!v)
                    return fail("Z# variable missing.");
                assign_value(a,&v->value);
            } else if (op == LOAD_PATH) {
                if (!input(s->a, a))
                    return false;
            } else if (op == STR_LITERAL) {
                if (!set_text(a,s->a))
                    return false;
            } else {
                a->type = op == BOOLEAN ? STATUS : op == NUMBER_LITERAL ? NUMBER : NIL;
                a->number = s->num;
            }
            break;
        case ASSIGN_NUM:
        case ASSIGN:
        case LOCAL_NUM:
        case LOCAL_STR:
        case LOCAL_VALUE:
        case LOCAL_BOOL: {
            unsigned ty = op == LOCAL_NUM     ? NUMBER
                          : op == LOCAL_STR   ? STRING
                          : op == LOCAL_BOOL  ? STATUS
                          : op == LOCAL_VALUE ? 255
                                              : 0;
            if (!a || !store_value(f, s->a, ty, a))
                return false;
            drop();
            break;
        }
        case ADD:
        case SUB:
        case MUL:
        case DIV:
        case MOD:
        case NE:
        case EQ:
        case GE:
        case GT:
        case LT:
        case LE:
        case OR:
        case AND:
            if (vm.sp < 2 || !binary(op, &vm.stack[vm.sp - 2], a))
                return false;
            drop();
            break;
        case NOT:
        case NEG:
            if (!a)
                return false;
            if (op == NOT) {
                if (a->type != STATUS)
                    return false;
                a->number = !a->number;
            } else {
                if (a->type != NUMBER || a->number == INT32_MIN)
                    return false;
                a->number = -a->number;
            }
            break;
        case PRINT:
        case PRINT_UPDATE:
            if (!a)
                return false;
            print_value(a, op == PRINT_UPDATE);
            drop();
            break;
        case JUMP:
            vm.pc = s->param;
            break;
        case JUMP_FALSE:
        case RETURN_FALSE:
            if (!a || (a->type != NUMBER && a->type != STATUS))
                return false;
            if (!a->number) {
                if (op == JUMP_FALSE)
                    vm.pc = s->param;
                else
                    vm.fn = -1;
            }
            drop();
            break;
        case RETURN:
            vm.fn = -1;
            break;
        case WAIT:
            vm.delay = (uint32_t)s->num;
            vm.ticks = 0;
            return true;
        case QUIT_MODE:
            if (!a || a->type != STRING || !is(value_text(a), "regular"))
                return fail("Unsupported quit mode.");
            /* fall through */
        case QUIT:
            vm.fn = -1;
            vm.active = false;
            return true;
        case UI_SET:
            if (!set_ui(s->a, (unsigned)s->num, s->b, s->param))
                return false;
            break;
        case UI_VALUE: {
            char digits[16];
            if (!a || !set_ui(s->a,
                              a->type == STRING   ? 1
                              : a->type == STATUS ? 2
                                                  : 4,
                              display_value(a, digits), 0))
                return false;
            drop();
            break;
        }
        case FILE_READ:
        case FILE_EXISTS:
        case FILE_WRITE:
            if (!file_operation(op)) return false;
            break;
        default:
            return false;
        }
    }
    if (vm.fn >= 0 && ++vm.ticks >= 8)
        return fail("Z# program exceeded its instruction budget.");
    return true;
}
/* The packager preserves the source directories. Z# callbacks name a unique
 * file stem inside the current project, even when the source is nested. */
static bool matches_module(Text path, Text file) {
    Text part;
    if (!split(&path, '/', &part) || !is(part, ".zsharp-bytecode") ||
        !split(&path, '/', &part) || !is(part, "modules"))
        return false;
    while (split(&path, '/', &part)) {
        if (is(part, "Dependencies") || is(part, ".zpip") || is(part, "node_modules"))
            return false;
    }
    return split(&path, '.', &part) && equal(part, file) && is(path, "zsharp.zbc");
}
static int module_bytes(Text file, struct zos_span *bc) {
    struct zos_span entries = vm.pkg.entries;
    struct zos_span path, content;
    *bc = (struct zos_span){0};
    while (entries.size) {
        int result = zos_package_next(&entries, &path, &content);
        if (result != ZOS_PKG_OK)
            return result;
        if (!matches_module((Text){path.data, (unsigned)path.size}, file))
            continue;
        if (bc->data)
            return ZOS_PKG_INVALID;
        *bc = content;
    }
    if (bc->data)
        return ZOS_PKG_OK;
    /* Legacy ZOS packages carried a separately compiled callback. */
    char legacy[128] = "Bytecode/";
    size_t start = sizeof("Bytecode/") - 1;
    if (start + file.n + sizeof(".zbc.bin") > sizeof legacy)
        return ZOS_PKG_LIMIT;
    memcpy(legacy + start, file.p, file.n);
    memcpy(legacy + start + file.n, ".zbc.bin", sizeof(".zbc.bin"));
    return zos_package_find(&vm.pkg, legacy, bc);
}
static int find_module(Text file) {
    for (unsigned i = 0; i < vm.nmodules; i++)
        if (equal(vm.modules[i].file, file))
            return (int)i;
    if (!file.n || file.n > 80)
        return -1;
    for (unsigned i = 0; i < file.n; i++) {
        uint8_t c = file.p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return -1;
    }
    struct zos_span bc;
    if (module_bytes(file, &bc) != ZOS_PKG_OK) {
        fail("Callback requires a packaged compiled Z# module.");
        return -1;
    }
    if (zos_package_verify_bytecode(&vm.pkg, bc) != ZOS_PKG_OK) {
        fail("Callback bytecode integrity check failed.");
        return -1;
    }
    int m = (int)vm.nmodules;
    return parse_module(bc, file, 0) ? m : -1;
}
static bool callback(Text path) {
    if (!path.n)
        return true;
    Text file, room, qualified_room;
    if (!split(&path, ':', &file) || !split(&path, ':', &room))
        return fail("Unsupported callback target.");
    if (split(&path, ':', &qualified_room)) {
        if (!equal(file, (Text){vm.pkg.pid.data, (unsigned)vm.pkg.pid.size}))
            return fail("External project callbacks are unsupported.");
        file = room;
        room = qualified_room;
    }
    int m = find_module(file);
    if (m < 0)
        return fail("Cannot load this Z# callback.");
    for (unsigned i = 0; i < vm.nfuncs; i++) {
        Function *f = &vm.funcs[i];
        if (f->module == (unsigned)m && equal(f->room_name, room) && equal(f->name, path) &&
            (f->flags & 1)) {
            start(i);
            vm.user_event=true;
            return true;
        }
    }
    return fail("Public Z# callback missing.");
}
// Optional package association. The paths name ordinary controls and public
// callbacks in the authenticated package, never kernel symbols.
static Text document_setting(const char *key) {
    struct zos_span resource;
    if (zos_package_find(&vm.pkg,"Document.settings",&resource)!=ZOS_PKG_OK || resource.size>4096)
        return (Text){0};
    Text wanted=lit(key);
    size_t at=0;
    while (at<resource.size) {
        size_t start=at;
        while (at<resource.size && resource.data[at]!='\n') ++at;
        Text line={resource.data+start,(unsigned)(at-start)}, field;
        if (line.n && line.p[line.n-1]=='\r') --line.n;
        if (split(&line,'=',&field) && equal(field,wanted)) return line;
        if (at<resource.size) ++at;
    }
    return (Text){0};
}
static Element *named_control(Text path) {
    Text window, name;
    if (!split(&path,'.',&window) || !equal(window,vm.window)) return NULL;
    if (!split(&path,'.',&name)) name=path;
    for (unsigned i=0;i<vm.nels;++i)
        if (equal(vm.ui[i].name,name)) return &vm.ui[i];
    return NULL;
}
static void configure_controls(void) {
    Text menus=document_setting("menus"), name;
    while (menus.n) {
        if (!split(&menus,',',&name)) { name=menus; menus.n=0; }
        Element *e=named_control(name);
        if (e && e->kind==CONTAINER) e->menu=true;
    }
    for (unsigned i=0;i<vm.nels;++i) {
        Element *e=&vm.ui[i];
        e->overlay=e->menu || (e->parent && vm.ui[e->parent-1].overlay);
    }
    vm.dismiss=document_setting("dismiss");
    Element *tracked=named_control(document_setting("metrics"));
    if (!tracked || tracked->kind!=TEXT_INPUT) return;
    tracked->track_metrics=true;
    vm.on_change=document_setting("change");
    Text baseline=document_setting("baseline");
    if (split(&baseline,':',&vm.baseline_module) && split(&baseline,':',&vm.baseline_room))
        vm.baseline_name=baseline;
}
static void compare_saved(Element *e) {
    if (!vm.baseline_name.n || !e->track_metrics) return;
    for (unsigned i=0;i<vm.nfuncs;++i) {
        Function *f=&vm.funcs[i];
        if (!equal(vm.modules[f->module].file,vm.baseline_module) || !equal(f->room_name,vm.baseline_room))
            continue;
        for (unsigned j=0;j<vm.nglobals;++j) {
            Slot *s=&vm.globals[j];
            if (s->room==f->room && equal(s->name,vm.baseline_name) && s->value.type==STRING) {
                e->edit.changed=!equal(input_get_text(e),value_text(&s->value));
                return;
            }
        }
        break;
    }
}
static bool finish_events(void) {
    if (vm.fn>=0 || vm.error) return !vm.error;
    if (vm.check_baseline) {
        vm.check_baseline=false;
        for (unsigned i=0;i<vm.nels;++i)
            if (vm.ui[i].track_metrics) compare_saved(&vm.ui[i]);
    }
    if (vm.metrics_pending && !vm.io_error) {
        vm.metrics_pending=false;
        if (!callback(vm.on_change)) return false;
        vm.user_event=false; /* A passive status notification grants no file access. */
        if (!run_slice()) return false;
        vm.metrics_pending=false;
    }
    return true;
}
bool zos_app_vm_grant(unsigned session, unsigned index) {
    if (!vm.window.n) return index==UINT32_MAX;
    Text filename=document_setting("filename"), open=document_setting("open");
    if (!filename.n || !open.n) return index==UINT32_MAX;
    vm.session=session;
    vm.document_grant=true;
    if (!zos_document_io(1,session,index,0,0,0,0)) return false;
    if (index==UINT32_MAX) return true;
    uint8_t name[256];
    unsigned n=document_io(3,(Text){0},name,sizeof name);
    if (!n || n>=sizeof name || !set_ui(filename,1,(Text){name,n},0) || !callback(open)) return false;
    return run_slice() && finish_events() && vm.document_read && !vm.io_error;
}
size_t zos_app_vm_text_bytes(void *state) {
    struct vm_state *s=state;
    if (!s) return 0;
    size_t bytes=s->string_pages;
    for (unsigned i=0;i<s->nels;i++) bytes+=input_bytes(&s->ui[i]);
    return bytes;
}
struct rect {
    int x, y, w, h;
};
static struct rect box(const Element *e) {
    struct rect area={0,0,(int)vm.width,(int)vm.height};
    if (e->parent) area=box(&vm.ui[e->parent-1]);
    int w=e->w, h=e->h;
    if (vm.scalable && e->edit.multiline && !e->parent && area.w>0 && area.h>0) {
        const Element *design=&vm.ui[vm.design_element];
        if (design->w>0) w+=area.w-design->w;
        if (design->h>0) h+=area.h-design->h;
        if (w<1) w=1;
        if (h<1) h=1;
    }
    if (e->style.width_percent && area.w>0)
        w=area.w*(int)e->style.width_percent/100;
    int x=e->anchor_x < 0 ? e->x : e->anchor_x > 0 ? area.w-w-e->x : area.w/2+e->x-w/2;
    int y=e->anchor_y < 0 ? e->y : e->anchor_y > 0 ? area.h-h-e->y : area.h/2-e->y-h/2;
    return (struct rect){area.x+x,area.y+y,w,h};
}
static bool visible(const Element *e) {
    while (e->visible) {
        if (!e->parent) return true;
        e=&vm.ui[e->parent-1];
    }
    return false;
}
static bool contains(struct rect r, uint32_t x, uint32_t y) {
    if (x > 32768 || y > 32768)
        return false;
    return (int)x >= r.x && (int)y >= r.y && (int)x < r.x + r.w && (int)y < r.y + r.h;
}
static Element *open_menu(void) {
    for (unsigned i=vm.nels;i;--i)
        if (vm.ui[i-1].menu && visible(&vm.ui[i-1])) return &vm.ui[i-1];
    return NULL;
}
#include "app_vm_input.inc"
static Element *hit_control(uint32_t x, uint32_t y, bool overlay) {
    for (unsigned i=vm.nels;i;--i) {
        Element *e=&vm.ui[i-1];
        if (e->overlay!=overlay || !visible(e) || !contains(box(e),x,y)) continue;
        if (e->kind==BUTTON || e->kind==TEXT_INPUT || e->menu ||
            (e->kind==CONTAINER && e->style.bg!=0xff000000u)) return e;
    }
    return NULL;
}
static bool controls(uint32_t x, uint32_t y, unsigned pointer) {
    unsigned edges = vm.keys & ~vm.prevkeys;
    if (!vm.nels || vm.fn >= 0)
        return true;
    Element *menu=open_menu();
    Element *hit=menu ? hit_control(x,y,true) : NULL;
    if (!hit) hit=hit_control(x,y,false);
    unsigned hover=hit && (hit->has_hover_bg || hit->has_hover_fg) ? (unsigned)(hit-vm.ui)+1 : 0;
    if (hover!=vm.hover) { vm.hover=hover; vm.dirty=true; }
    if (!vm.has_inputs && (edges & 15)) {
        bool back = (edges & 5) != 0;
        unsigned i = vm.selected;
        for (unsigned tries = 0; tries < vm.nels; tries++) {
            i = back ? (i + vm.nels - 1) % vm.nels : (i + 1) % vm.nels;
            if (vm.ui[i].kind == BUTTON && visible(&vm.ui[i])) {
                vm.selected = i;
                vm.dirty = true;
                break;
            }
        }
    }
    if (!(pointer&2)) vm.drag_input=0;
    if (!(pointer&1) && vm.drag_input && x<=32768 && y<=32768) {
        Element *e=&vm.ui[vm.drag_input-1];
        if (visible(e) && vm.selected==vm.drag_input-1) input_click(e,x,y,true);
    }
    if (pointer&1) {
        vm.drag_input=0;
        if (hit) {
            if (hit->kind == TEXT_INPUT) {
                if (menu && !hit->overlay && vm.dismiss.n) {
                    if (!callback(vm.dismiss) || !run_slice()) return false;
                    if (vm.fn>=0 || !visible(hit)) return true;
                }
                input_focus(hit, true);
                input_click(hit, x, y, false);
                if (pointer&2) vm.drag_input=(unsigned)(hit-vm.ui)+1;
                return true;
            }
            if (hit->kind==BUTTON) {
                vm.selected=(unsigned)(hit-vm.ui);
                vm.dirty=true;
                return callback(hit->callback);
            }
        }
        if (menu && !contains(box(menu),x,y)) return callback(vm.dismiss);
    } else if (!vm.has_inputs && (edges & 48) && vm.selected < vm.nels &&
               vm.ui[vm.selected].kind == BUTTON && visible(&vm.ui[vm.selected]))
        return callback(vm.ui[vm.selected].callback);
    return true;
}
void zos_app_vm_close(void) {
    input_release();
    /* Wipe all session values and borrowed pointers before the shell reuses
     * its archive buffer. This is intentionally done once per lifetime. */
    clear_frame();
    for (unsigned i=0;i<vm.nglobals;i++) release_value(&vm.globals[i].value);
    if (vm.document_grant) document_io(0,(Text){0},NULL,0);
    volatile uint8_t *p = (volatile uint8_t *)&vm;
    for (size_t i = 0; i < sizeof vm; i++)
        p[i] = 0;
    vm.fn = -1;
}
const char *zos_app_vm_error(void) {
    return vm.error ? vm.error : "Invalid Z# bytecode or VM state.";
}
enum { CONSOLE_START = 1, CONSOLE_SHUTDOWN };
static bool run_program_slice(void) {
    /* Run ordinary scripts' enabled Start functions in declaration order,
     * then their Shutdown functions. A wait or a busy function keeps its
     * current slice. Completed output remains visible until the user closes. */
    while (vm.console_phase && vm.fn < 0) {
        if (vm.console_next == vm.nfuncs) {
            vm.console_next = 0;
            vm.console_phase = vm.console_phase == CONSOLE_START ? CONSOLE_SHUTDOWN : 0;
            continue;
        }
        unsigned index = vm.console_next++;
        const Function *f = &vm.funcs[index];
        const char *entry = vm.console_phase == CONSOLE_START ? "Start" : "Shutdown";
        if (!(f->flags & 2) && is(f->name, entry)) start(index);
    }
    return run_slice();
}
int zos_app_vm_open(const struct zos_package *pkg) {
    zos_app_vm_close();
    int startup = zos_package_startup_kind(pkg);
    if (startup < 0) return fail("Unsupported Z# package startup.");
    vm.pkg = *pkg;
    vm.bg = 0x102019;
    if (!parse_module(pkg->bytecode, (Text){0}, (unsigned)startup))
        return fail("Malformed or unsupported Z# bytecode.");
    if (startup == ZOS_SCRIPT_WINDOW) {
        if (!apply_styles()) return 0;
        configure_controls();
    } else if (startup == ZOS_SCRIPT_REGULAR) {
        vm.console_phase = CONSOLE_START;
    } else {
        for (unsigned i = 0; i < vm.nfuncs; i++)
            if (is(vm.funcs[i].name, "Start") && !(vm.funcs[i].flags & 2)) {
                start(i);
                break;
            }
        if (vm.fn < 0)
            return fail("Game startup requires a Start function.");
    }
    for (unsigned i = 0; i < vm.nels; i++)
        if ((vm.has_inputs ? vm.ui[i].kind == TEXT_INPUT : vm.ui[i].kind == BUTTON) && visible(&vm.ui[i])) {
            vm.selected = i;
            break;
        }
    vm.active = true;
    vm.dirty = true;
    vm.metrics_pending=vm.on_change.n!=0;
    if (!run_program_slice()) {
        vm.active = false;
        return 0;
    }
    return 1;
}
const char *zos_app_vm_window(uint32_t *width, uint32_t *height) {
    *width = *height = 0;
    for (unsigned i = 0; i < vm.nels; ++i) {
        const Element *e = &vm.ui[i];
        if (e->kind != DESIGN) continue;
        *width = (uint32_t)e->w;
        *height = (uint32_t)e->h;
        if (vm.document_grant && vm.baseline_name.n) {
            for (unsigned j=0;j<vm.nels;++j) {
                if (!vm.ui[j].track_metrics || !vm.ui[j].edit.changed) continue;
                vm.modified_title[0]='*';
                vm.modified_title[1]=' ';
                size_t n=length(e->label)+1;
                memcpy(vm.modified_title+2,e->label,n);
                return vm.modified_title;
            }
        }
        return e->label;
    }
    return NULL;
}
int zos_app_vm_tick(uint32_t keys, uint32_t elapsed_ms, uint32_t pointer_x, uint32_t pointer_y,
                    uint32_t click) {
    if (!vm.active)
        return vm.error ? -1 : 0;
    vm.keys = keys;
    if (!controls(pointer_x, pointer_y, click))
        goto invalid;
    vm.prevkeys = keys;
    if (vm.delay <= elapsed_ms) {
        vm.delay = 0;
        if (!run_program_slice() || !finish_events())
            goto invalid;
    } else
        vm.delay -= elapsed_ms;
    return vm.active ? (vm.dirty ? 2 : 1) : 0;
invalid:
    vm.active = false;
    fail("Invalid Z# bytecode or VM state.");
    return -1;
}
static void rectangle(uint32_t ox, uint32_t oy, struct rect r, uint32_t col) {
    int x = r.x < 0 ? 0 : r.x, y = r.y < 0 ? 0 : r.y;
    int right = r.x + r.w, bottom = r.y + r.h;
    if (right > (int)vm.width)
        right = (int)vm.width;
    if (bottom > (int)vm.height)
        bottom = (int)vm.height;
    if (right > x && bottom > y)
        zk_graphics_rectangle(ox + (unsigned)x, oy + (unsigned)y, (unsigned)(right - x),
                              (unsigned)(bottom - y), col);
}
static void rounded_box(uint32_t x, uint32_t y, struct rect r, unsigned radius, uint32_t rgb) {
    if (r.w <= 0 || r.h <= 0) return;
    if (radius > 64) radius = 64;
    if (radius > (unsigned)r.w/2) radius = (unsigned)r.w/2;
    if (radius > (unsigned)r.h/2) radius = (unsigned)r.h/2;
    int rad = (int)radius, span = 0;
    for (int row = 0; row < rad; ++row) {
        int dy = rad - row - 1;
        while (span < rad && (span+1)*(span+1) + dy*dy <= rad*rad) ++span;
        int inset = rad - span;
        rectangle(x, y, (struct rect){r.x+inset, r.y+row, r.w-2*inset, 1}, rgb);
        rectangle(x, y, (struct rect){r.x+inset, r.y+r.h-1-row, r.w-2*inset, 1}, rgb);
    }
    rectangle(x, y, (struct rect){r.x, r.y+rad, r.w, r.h-2*rad}, rgb);
}

static void styled_label(uint32_t x, uint32_t y, struct rect r, const Element *e, uint32_t color) {
    uint32_t font = e->style.font_px;
    if (font < 12) font = 12;
    if (font > 32) font = 32;
    if (r.w <= 0 || r.h < (int)font) return;
    unsigned pad = e->style.padding;
    if (pad > (unsigned)r.w/2) return;
    int left = r.x + (int)pad, right = r.x + r.w - (int)pad;
    int top = r.y + (r.h - (int)font)/2;
    if (top < 0 || top + (int)font > (int)vm.height) return;
    unsigned n = 0, advance = 0;
    while (e->label[n]) {
        unsigned w = zos_ui_glyph_width((uint8_t)e->label[n], font);
        if (advance + w > (unsigned)(right-left)) break;
        advance += w;
        ++n;
    }
    int spare=right-left-(int)advance;
    int pen=left+(e->style.align<0 ? 0 : e->style.align>0 ? spare : spare/2);
    if (right > (int)vm.width) right = (int)vm.width;
    for (unsigned i = 0; i < n && pen < right; ++i) {
        uint8_t c = (uint8_t)e->label[i];
        if (pen >= 0) zos_ui_glyph(c, x+(unsigned)pen, y+(unsigned)top, color, font, x+(unsigned)right);
        pen += (int)zos_ui_glyph_width(c, font);
    }
}
static void text_at(uint32_t ox, uint32_t oy, struct rect r, const char *text, unsigned scale,
                    uint32_t color_, bool center) {
    int cx = r.x, cy = r.y;
    unsigned max = (unsigned)r.w / (6 * scale);
    if (max > TEXT - 1)
        max = TEXT - 1;
    size_t total = length(text);
    if (total > max)
        total = max;
    if (center) {
        cx += (r.w - (int)(total * 6 * scale)) / 2;
        cy += (r.h - (int)(8 * scale)) / 2;
    }
    if (cy < 0 || cy + (int)(8 * scale) > (int)vm.height)
        return;
    char clipped[TEXT];
    unsigned n = 0;
    int start = 0;
    for (unsigned i = 0; i < total; i++) {
        int x = cx + (int)(i * 6 * scale);
        if (x < 0)
            continue;
        if (x + (int)(6 * scale) > (int)vm.width)
            break;
        if (!n)
            start = x;
        uint8_t ch = (uint8_t)text[i];
        clipped[n++] = ch >= 32 && ch <= 126 ? (char)ch : ' ';
    }
    if (!n)
        return;
    clipped[n] = 0;
    zk_graphics_text(ox + (unsigned)start, oy + (unsigned)cy, clipped, color_, scale);
}
void zos_app_vm_draw(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!vm.active || width > 16384 || height > 16384 || x > 65535 || y > 65535 || !width || !height)
        return;
    vm.width = width;
    vm.height = height;
    rectangle(x, y, (struct rect){0, 0, (int)width, (int)height}, vm.bg);
    unsigned layers=open_menu() ? 2 : 1;
    for (unsigned layer=0;layer<layers;++layer) for (unsigned i = 0; i < vm.nels; i++) {
        Element *e = &vm.ui[i];
        if (e->kind == DESIGN || e->overlay!=(layer!=0) || !visible(e))
            continue;
        struct rect r = box(e);
        unsigned scale = e->header ? 2 : 1;
        bool pointed=vm.hover==i+1 || (e->parent && vm.ui[e->parent-1].menu && i==vm.selected);
        uint32_t fg=pointed && e->has_hover_fg ? e->hover_fg : e->style.fg;
        uint32_t bg=pointed && e->has_hover_bg ? e->hover_bg : e->style.bg;
        if (e->kind == BUTTON || e->style.bg != 0xff000000u) {
            struct rect fill = r;
            unsigned border = e->style.border_px;
            if (border > (unsigned)r.w/2) border = (unsigned)r.w/2;
            if (border > (unsigned)r.h/2) border = (unsigned)r.h/2;
            if (border) {
                rounded_box(x, y, r, e->style.radius, e->style.border);
                fill = (struct rect){r.x+(int)border, r.y+(int)border, r.w-2*(int)border, r.h-2*(int)border};
            }
            unsigned inner_radius = e->style.radius > border ? e->style.radius-border : 0;
            rounded_box(x, y, fill, inner_radius, bg);
        }
        if (e->kind == BUTTON) {
            if (i == vm.selected)
                rectangle(x, y, (struct rect){r.x + 2, r.y + r.h - 3, r.w - 4, 1}, e->style.caret);
        }
        if (e->kind == TEXT_INPUT) draw_input(x, y, r, e);
        else if (e->style.font_px || e->style.align) styled_label(x, y, r, e,fg);
        else text_at(x, y, r, e->label, scale, fg, true);
    }
    unsigned scale = width >= 720 ? 2 : 1, row = 12 * scale;
    unsigned cap = height > 28 ? (height - 28) / row : 0;
    unsigned first = vm.lines > cap ? vm.lines - cap : 0;
    for (unsigned i = first; i < vm.lines; i++) {
        struct rect r = {14, (int)(14 + (i - first) * row), width > 28 ? (int)width - 28 : 0, (int)row};
        text_at(x, y, r, vm.console[i], scale, 0xe4f3e6, false);
    }
    if (vm.document_grant && !vm.on_change.n && !vm.confirm_close && !vm.io_error && width > 80) {
        for (unsigned i = 0; i < vm.nels; ++i) {
            if (vm.ui[i].edit.multiline && vm.ui[i].edit.changed) {
                Element state={.label="Modified",.style={.fg=0x315e3c,.font_px=13}};
                styled_label(x,y,(struct rect){(int)width-78,(int)height-30,72,20},&state,state.style.fg);
                break;
            }
        }
    }
    if (vm.confirm_close || vm.io_error) {
        struct rect footer = {2, (int)height-24, (int)width-4, 22};
        rectangle(x, y, footer, 0x584029);
        text_at(x, y, footer, vm.confirm_close ? "Unsaved edits. Close again to discard, or press Esc to keep editing." :
                vm.io_error, 1, 0xfff5de, true);
    }
    vm.dirty = false;
}
