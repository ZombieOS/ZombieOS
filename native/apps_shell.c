/* Each package window owns an immutable copy of its archive and its runtime
 * state. Catalog and USB staging buffers can immediately serve another app. */
#include "zsharp_kernel_runtime.h"
#include "package.h"
#include "app_vm.h"
#include "app_module.h"
#include "desktop_pages.h"
#include "idle.h"

extern uint32_t zos_ui_glyph(uint8_t, uintptr_t, uintptr_t, uint32_t, uint32_t, uintptr_t);

enum { SESSION_LIMIT = 8 };
struct session {
    struct zos_package opened;
    uint8_t *archive;
    void *bytecode;
    struct zos_module *module;
    char title[65];
    const char *problem;
    char module_trace[ZOS_MODULE_TRACE_BYTES];
    uint32_t preferred_width, preferred_height;
    bool present;
};
static struct session sessions[SESSION_LIMIT];
static struct session *selected = sessions;

static void select_session(struct session *s) {
    selected = s;
    zos_app_vm_select(s ? s->bytecode : NULL);
}

static void release_resources(struct session *s) {
    /* Discard all borrowed references before returning their pages. */
    if (s->module) zos_module_close(s->module);
    if (s->bytecode) {
        zos_app_vm_select(s->bytecode);
        zos_app_vm_close();
        zos_desktop_free(s->bytecode);
    }
    zos_app_vm_select(NULL);
    if (s->archive) zos_desktop_free(s->archive);
    s->opened = (struct zos_package){0};
    s->module = NULL;
    s->bytecode = NULL;
    s->archive = NULL;
    s->preferred_width = s->preferred_height = 0;
}

static const char *package_problem(int code) {
    switch (code) {
    case ZOS_PKG_UNSUPPORTED: return "This Z# package format is unsupported.";
    case ZOS_PKG_INVALID: return "The package structure is invalid.";
    case ZOS_PKG_INTEGRITY: return "The package failed its integrity check.";
    case ZOS_PKG_NO_BYTECODE: return "The package has no executable startup bytecode.";
    case ZOS_PKG_LIMIT: return "The package exceeds the guest's supported limits.";
    case ZOS_PKG_NOT_FOUND: return "A required package file is missing.";
    default: return "The package could not be opened.";
    }
}

static void report(const char *reason) {
    release_resources(selected);
    selected->problem = reason && *reason ? reason : "The program could not run.";
    zk_serial_write("ZOS_PACKAGE_ERROR ");
    zk_serial_write(selected->problem);
    zk_serial_write("\n");
}

static void report_module_failure(void) {
    zos_module_trace(selected->module, selected->module_trace);
    report(zos_module_error(selected->module));
}

static void close_session(void) {
    release_resources(selected);
    *selected = (struct session){0};
}
static bool update_title(struct session *s) {
    const char *name=zos_app_vm_window(&s->preferred_width,&s->preferred_height);
    if (!name || !*name) return false;
    bool changed=false;
    size_t n=0;
    while (n+1<sizeof s->title && name[n]) {
        unsigned c=(uint8_t)name[n];
        char display=c>=32 && c<=126 ? (char)c : '?';
        if (s->title[n]!=display) changed=true;
        s->title[n++]=display;
    }
    if (s->title[n]) changed=true;
    s->title[n]=0;
    return changed;
}

static uint32_t open_session(uintptr_t address, uint32_t size, unsigned kind, uint32_t index) {
    close_session();
    struct session *s = selected;
    s->present = true;
    if (!address || !size || size > ZOS_PACKAGE_MAX_BYTES) {
        report("Could not read the whole package (4 MiB maximum).");
        return 0;
    }
    s->archive = zos_desktop_alloc(size);
    if (!s->archive) {
        report("Not enough memory to open this package.");
        return 0;
    }
    const uint8_t *source = (const uint8_t *)address;
    for (uint32_t i = 0; i < size; ++i) s->archive[i] = source[i];
    int code = zos_package_open(s->archive, size, &s->opened);
    if (code != ZOS_PKG_OK) {
        report(package_problem(code));
        return 0;
    }
    if (s->opened.kind != kind) {
        report("The file extension does not match the package type.");
        return 0;
    }
    size_t i = 0;
    while (i < s->opened.name.size && i < sizeof s->title - 1) {
        unsigned c = s->opened.name.data[i];
        s->title[i++] = c >= 32 && c < 127 ? (char)c : '?';
    }
    s->title[i] = 0;
    s->bytecode = zos_desktop_alloc(zos_app_vm_state_bytes());
    if (!s->bytecode) {
        report("Not enough memory to start this package.");
        return 0;
    }
    select_session(s);
    if (!zos_app_vm_open(&s->opened)) {
        report(zos_app_vm_error());
        return 0;
    }
    update_title(s);
    struct zos_span image;
    code = zos_package_find(&s->opened, ZOS_MODULE_PATH, &image);
    if (code == ZOS_PKG_NOT_FOUND) {
        if (zos_app_vm_grant((unsigned)(s-sessions),index)) {
            update_title(s);
            return 1;
        }
        report("The selected document could not be opened.");
        return 0;
    }
    if (code != ZOS_PKG_OK) {
        report(package_problem(code));
        return 0;
    }

    /* Window geometry and title come from Z# startup for every package. A
     * package may then supply its own renderer and event handler. */
    if (zos_package_startup_kind(&s->opened) == ZOS_SCRIPT_REGULAR) {
        report("A console app cannot load a window runtime module.");
        return 0;
    }
    if (index!=UINT32_MAX) {
        report("This package cannot open a document.");
        return 0;
    }
    zos_app_vm_select(s->bytecode);
    zos_app_vm_close();
    zos_app_vm_select(NULL);
    zos_desktop_free(s->bytecode);
    s->bytecode = NULL;
    s->module = zos_module_open(&s->opened, image);
    if (s->module) return 1;
    report("The packaged app module could not start.");
    return 0;
}

/* A trapped module ends just this window's program. Return a dirty frame so
 * the shell paints the error and releases the module's resources promptly. */
static int module_event(unsigned event, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    int result = zos_module_event(selected->module, event, a, b, c, d);
    if (result >= 0) return result;
    report_module_failure();
    return 1;
}

static void draw_error(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const uintptr_t left = x + 24, top = y + height / 3;
    zk_graphics_rectangle(x, y, width, height, 0x0c1510);
    zk_graphics_text(left, top, "Cannot run package", 0xeaf5eb, 24);
    zk_graphics_text(left, top + 45, selected->problem ? selected->problem : "No active program.", 0xe8b790, 15);
    uintptr_t next = top + 75;
    if (*selected->module_trace) {
        zk_graphics_text(left, next, selected->module_trace, 0xa7baab, 13);
        next += 25;
    }
    zk_graphics_text(left, next, "Esc   Close", 0xa7baab, 13);
}

static void draw_name(const struct session *s, uintptr_t x, uint32_t y, uint32_t right) {
    const char *name = s->title[0] ? s->title : "Z# package";
    for (; *name && x < right; ++name) {
        uint32_t advance = zos_ui_glyph((uint8_t)*name, x, y, 0xedf8e9, 15, right);
        if (!advance) break;
        x += advance;
    }
}

/* Called after input and presentation. Spend only the time remaining until
 * the next input/audio poll. Idle frames still use the normal sleep path. */
static bool service_interval(uint32_t ms) {
    static unsigned next;
    bool changed = false;
    unsigned waiting = 0, skipped = 0;
    uint64_t start = 0, elapsed = 0;
    const uint64_t duration = (uint64_t)ms * 1000;
    while (skipped < SESSION_LIMIT) {
        unsigned slot = next;
        next = (next + 1) % SESSION_LIMIT;
        struct session *s = &sessions[slot];
        if ((waiting & (1u << slot)) || !zos_module_pending(s->module)) {
            ++skipped;
            continue;
        }
        skipped = 0;
        if (!start) start = zos_frame_now_us();
        int change = zos_module_step(s->module);
        if (change < 0) {
            struct session *previous = selected;
            select_session(s);
            report_module_failure();
            select_session(previous);
        } else if (zos_module_waiting_io(s->module)) {
            /* The network poller runs before the next desktop frame. */
            waiting |= 1u << slot;
        }
        if (change) changed = true;
        if (!start) break;
        elapsed = zos_frame_now_us() - start;
        if (elapsed >= duration) break;
    }
    if (elapsed < duration) zk_time_sleep_ms((uint32_t)((duration - elapsed + 999) / 1000));
    return changed;
}

uint32_t zos_app_session(uint32_t op, uintptr_t a, uint32_t b, uint32_t c,
                         uint32_t d, uint32_t e) {
    if (op == 14) return service_interval(a > 16 ? 16 : (uint32_t)a);
    if (op == 7) {
        select_session(a < SESSION_LIMIT ? &sessions[a] : 0);
        return selected != 0;
    }
    if (op == 10 || op == 11) {
        if (a >= SESSION_LIMIT || !sessions[a].present) return 0;
        const struct session *s = &sessions[a];
        if (op == 10)
            return (uint32_t)(zos_desktop_allocation_bytes(s->archive) +
                              zos_desktop_allocation_bytes(s->bytecode) +
                              zos_app_vm_text_bytes(s->bytecode) +
                              (s->module ? zos_module_bytes(s->module) : 0));
        draw_name(s, b, c, d);
        return 0;
    }
    if (!selected) return 0;
    switch (op) {
    case 0:
        return open_session(a,b,c,UINT32_MAX);
    case 15:
        if (open_session(a,b,c,d)) return 1;
        close_session();
        return 0;
    case 16:
        return !selected->bytecode || zos_app_vm_can_close();
    case 17:
        return selected->bytecode && zos_app_vm_handles_escape();
    case 18:
        return selected->bytecode && update_title(selected);
    case 1:
        if (selected->module) {
            int change = module_event(ZOS_MODULE_POLL, (uint32_t)a, b, c, d);
            if (e && selected->module && module_event(ZOS_MODULE_CLICK, c, d, 0, 0)) change = 1;
            return change ? 2 : 1;
        }
        if (selected->bytecode) {
            int change = zos_app_vm_tick((uint32_t)a, b, c, d, e);
            if (change < 0) {
                report(zos_app_vm_error());
                return 2;
            }
            return (uint32_t)change;
        }
        return 1;
    case 2:
        if (selected->module) {
            module_event(ZOS_MODULE_DRAW, (uint32_t)a, b, c, d);
            if (!selected->module) draw_error((uint32_t)a, b, c, d);
        } else if (selected->bytecode) zos_app_vm_draw((uint32_t)a, b, c, d);
        else draw_error((uint32_t)a, b, c, d);
        return 0;
    case 3:
        draw_name(selected, a, b, c);
        return 0;
    case 4:
        close_session();
        return 0;
    case 5:
        if (selected->module) return 1;
        if (selected->bytecode && zos_app_vm_wants_keys()) return zos_app_vm_key_busy() ? 3 : 2;
        return 0;
    case 6:
        if (selected->module) {
            // Keep the existing RV32 keyboard ABI's case-independent Ctrl keys.
            if (a>=0x2000+'a' && a<=0x2000+'z') a-=0x1000;
            return module_event(ZOS_MODULE_KEY,(uint32_t)a,0,0,0);
        }
        if (selected->bytecode) return zos_app_vm_key((uint32_t)a)!=0;
        return 0;
    case 8:
        return selected->present;
    case 12:
        return selected->preferred_width;
    case 13:
        return selected->preferred_height;
    default:
        return 0;
    }
}
