/* Window modules call a bounded set of guest services. All addresses in
 * an image or ECALL are offsets. No package supplies a native function pointer. */
#include "app_module.h"
#include "app_io.h"
#include "app_rv32.h"
#include "app_stream.h"
#include "desktop_pages.h"
#include "media_audio.h"
#include "compositor.h"
#include "network.h"
#include "idle.h"
#include <string.h>

extern int64_t zos_tls_time(void);
extern int zos_tls_entropy(uint8_t *,size_t);
extern void zk_serial_write(const char *);
extern void zk_graphics_rectangle(uintptr_t,uintptr_t,uintptr_t,uintptr_t,uint32_t);
extern uint32_t zos_ui_glyph(uint8_t,uintptr_t,uintptr_t,uint32_t,uint32_t,uintptr_t);
extern uint32_t zos_ui_glyph_width(uint8_t,uint32_t);
extern void zos_ui_scaled_text(uintptr_t,uintptr_t,const char *,uint32_t,unsigned,unsigned,uintptr_t);

/* The desktop samples its clock between quanta, including while a module
 * runs a pure CPU loop or moves a large buffer without doing any I/O. */
enum { PAGE=4096, STREAM_LIMIT=32768, GESTURE_SLICE=16384, SLICE_CALLS=512, SLICE_BYTES=256u<<10 };
enum service { LOG=1, RESOURCE_SIZE, RESOURCE_READ, BRK, RECT, GLYPH, WIDTH, SCALED_TEXT,
               TLS_OPEN, TLS_READ, TLS_WRITE, TLS_CLOSE, WAV_PLAY, AUDIO_STATE, AUDIO_STOP,
               MOVE_BYTES, FILL_BYTES, TCP_OPEN, BLIT_RGBA_ROW, CLOCK_READ, MEMORY_CAPACITY };
struct zos_module {
    struct zos_rv32 vm;
    const struct zos_package *package;
    uint32_t entry, stack, max_memory, capacity, audio_token;
    uint32_t x,y,w,h;
    unsigned current, calls, logs, transfers;
    size_t memory_work, pixels, entropy_left;
    struct zos_rv32_frame frame;
    /* Guest code stays suspended while a large memory ECALL completes. */
    struct {
        uint32_t dst, remaining;
        const uint8_t *src;
        uint8_t fill;
        bool backward;
    } bulk;
    struct {
        uint8_t *memory;
        uint32_t pos, end, capacity;
    } growth;
    uint64_t slice_start;
    bool pending, waiting_io, used_network, failed;
    enum zos_rv32_result fault;
};
static uint32_t u32le(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static const char *string_at(const struct zos_rv32 *v,uint32_t address,size_t limit) {
    if (address>=v->memory_size) return NULL;
    size_t left=v->memory_size-address;
    if (left>limit+1) left=limit+1;
    const char *s=(const char *)v->memory+address;
    for (size_t i=0;i<left;i++) if (!s[i]) return s;
    return NULL;
}
static bool charge(size_t *remaining,size_t n) {
    if (n>*remaining) return false;
    *remaining-=n;
    return true;
}
static bool gesture(const struct zos_module *m) {
    return m->current==ZOS_MODULE_KEY || m->current==ZOS_MODULE_CLICK;
}

/* Per-slice budgets pause resumable calls. Synchronous events (paint/poll)
 * retain a hard budget so they always return control to the desktop. */
static bool memory_work(struct zos_module *m,size_t bytes) {
    if (!gesture(m)) return charge(&m->memory_work,bytes);
    if (bytes && bytes>=m->memory_work) {
        m->frame.yield_after_ecall=true;
        m->memory_work=0;
    } else m->memory_work-=bytes;
    return true;
}

/* Each slice copies/zeros at most budget bytes before returning to the shell.
 * A guest cannot read newly reserved pages until its break is committed. */
static void growth_step(struct zos_module *m,uint32_t budget) {
    uint32_t pos=m->growth.pos, end=m->growth.end;
    uint32_t stop=end-pos>budget ? pos+budget : end;
    uint8_t *dest=m->growth.memory;
    if (pos<m->vm.memory_size) {
        uint32_t copy_end=stop<m->vm.memory_size ? stop : m->vm.memory_size;
        memcpy(dest+pos,m->vm.memory+pos,copy_end-pos);
        pos=copy_end;
    }
    memset(dest+pos,0,stop-pos);
    m->growth.pos=stop;
    if (stop!=end) return;
    if (dest!=m->vm.memory) zos_desktop_free(m->vm.memory);
    m->vm.memory=dest;
    m->vm.memory_size=end;
    m->capacity=m->growth.capacity;
    m->growth.memory=NULL;
}

static uint32_t heap_break(struct zos_module *m,uint32_t end) {
    struct zos_rv32 *v=&m->vm;
    uint32_t old=v->memory_size;
    if (!end || end==old) return old;
    if (end<m->stack || end>m->max_memory) return 0;
    uint32_t pages=(end+PAGE-1)&~(PAGE-1u);
    if (end<old) {
        if (pages<m->capacity && zos_desktop_guest_resize(v->memory,pages)) m->capacity=pages;
        v->memory_size=end;
        return end;
    }
    if (!gesture(m) && end-old>m->memory_work) return 0;
    uint8_t *dest=v->memory;
    uint32_t capacity=m->capacity, pos=old;
    if (pages>capacity) {
        if (zos_desktop_guest_resize(dest,pages)) capacity=pages;
        else {
            if (!gesture(m) && end>m->memory_work) return 0;
            /* Prefer some slack when relocation is necessary. Try the exact
             * demand as well if taking extra pages would eat system headroom. */
            uint32_t ceiling=(m->max_memory+PAGE-1)&~(PAGE-1u);
            capacity=capacity>ceiling/2 ? ceiling : capacity*2;
            if (capacity<pages) capacity=pages;
            dest=zos_desktop_guest_reserve(capacity);
            if (!dest && capacity!=pages) {
                capacity=pages;
                dest=zos_desktop_guest_reserve(pages);
            }
            if (!dest) return 0;
            pos=0;
        }
    }
    m->growth.memory=dest;
    m->growth.pos=pos;
    m->growth.end=end;
    m->growth.capacity=capacity;
    (void)memory_work(m,end-pos);
    growth_step(m,gesture(m)?SLICE_BYTES:UINT32_MAX);
    return end;
}

/* Break long copies into desktop-sized time slices. The guest cannot change
 * its heap or free its package until this ECALL completes. */
static void bulk_step(struct zos_module *m) {
    uint32_t n=m->bulk.remaining;
    if (n>SLICE_BYTES) n=SLICE_BYTES;
    uint32_t offset=m->bulk.backward?m->bulk.remaining-n:0;
    uint8_t *dst=m->vm.memory+m->bulk.dst+offset;
    if (m->bulk.src) memmove(dst,m->bulk.src+offset,n);
    else memset(dst,m->bulk.fill,n);
    if (!m->bulk.backward) {
        m->bulk.dst+=n;
        if (m->bulk.src) m->bulk.src+=n;
    }
    m->bulk.remaining-=n;
}

static bool bulk_copy(struct zos_module *m,uint32_t dst,const uint8_t *src,
                      uint8_t fill,uint32_t n,bool backward) {
    if (!memory_work(m,n)) return false;
    if (gesture(m) && n>SLICE_BYTES) {
        m->bulk.dst=dst; m->bulk.src=src; m->bulk.fill=fill;
        m->bulk.remaining=n; m->bulk.backward=backward;
        bulk_step(m);
    } else if (src) memmove(m->vm.memory+dst,src,n);
    else memset(m->vm.memory+dst,fill,n);
    return true;
}
static bool system_call(void *ctx,uint32_t op,const uint32_t a[6],uint32_t *r) {
    struct zos_module *m=ctx;
    const struct zos_rv32 *v=&m->vm;
    const char *s;
    const uint8_t *src;
    uint8_t *dst;
    uint32_t w,h,right;
    bool user_action=gesture(m);
    *r=0;
    if (!m->calls) return false;
    if (!--m->calls && user_action) m->frame.yield_after_ecall=true;
    switch (op) {
    case ZOS_APP_RANDOM_BYTES:
        if (a[1]>65536 || !(dst=zos_rv32_write(v,a[0],a[1]))) return false;
        /* Script execution runs in resumable input events. Return control to
         * the desktop between entropy requests, including on emulated CPUs. */
        if (!user_action && !charge(&m->entropy_left,a[1])) return true;
        if (user_action && a[1]) m->frame.yield_after_ecall=true;
        *r=!a[1] || zos_tls_entropy(dst,a[1])==1;
        return true;
    case MEMORY_CAPACITY: {
        size_t total=zos_desktop_memory_bytes(0,0);
        *r=total>UINT32_MAX ? UINT32_MAX : (uint32_t)total;
        return true;
    }
    case CLOCK_READ:
        if (a[0] == 1) {
            uint64_t us=zos_frame_now_us();
            *r=(uint32_t)(us ? us/1000 : zos_net_now_ms());
        }
        else if (a[0] == 0) {
            int64_t seconds=zos_tls_time();
            *r=seconds<0 ? 0 : (uint32_t)seconds;
        } else return false;
        return true;
    case LOG:
        s=string_at(v,a[0],160);
        if (!s) return false;
        if (m->logs<8 && m->current!=ZOS_MODULE_POLL && m->current!=ZOS_MODULE_DRAW) {
            m->logs++;
            char line[162]; unsigned i=0;
            while (s[i] && (uint8_t)s[i]>=32 && (uint8_t)s[i]<127) { line[i]=s[i]; i++; }
            line[i++]='\n'; line[i]=0;
            zk_serial_write("ZOS_APP_LOG "); zk_serial_write(line);
        }
        return true;
    case RESOURCE_SIZE:
    case RESOURCE_READ: {
        s=string_at(v,a[0],ZOS_PACKAGE_MAX_PATH);
        if (!s) return false;
        struct zos_span resource;
        if (zos_package_find(m->package,s,&resource)!=ZOS_PKG_OK) { *r=UINT32_MAX; return true; }
        if (op==RESOURCE_SIZE) { *r=(uint32_t)resource.size; return true; }
        if (a[1]>resource.size || a[3]>resource.size-a[1]) { *r=UINT32_MAX; return true; }
        dst=zos_rv32_write(v,a[2],a[3]);
        if (!dst || !bulk_copy(m,a[2],resource.data+a[1],0,a[3],false)) return false;
        *r=a[3]; return true;
    }
    case BRK: *r=heap_break(m,a[0]); return true;
    case WIDTH: *r=zos_ui_glyph_width((uint8_t)a[0],a[1]); return true;
    case RECT:
        if (m->current!=ZOS_MODULE_DRAW) return false;
        if (a[0]>=m->w || a[1]>=m->h) return true;
        w=a[2]>m->w-a[0]?m->w-a[0]:a[2];
        h=a[3]>m->h-a[1]?m->h-a[1]:a[3];
        if (!charge(&m->pixels,(size_t)w*h)) return false;
        zk_graphics_rectangle((uintptr_t)m->x+a[0],(uintptr_t)m->y+a[1],w,h,a[4]); return true;
    case GLYPH:
        if (m->current!=ZOS_MODULE_DRAW) return false;
        if (a[1]>=m->w || a[2]>=m->h) return true;
        right=a[5]>m->w?m->w:a[5];
        *r=zos_ui_glyph((uint8_t)a[0],(uintptr_t)m->x+a[1],(uintptr_t)m->y+a[2],a[3],a[4],
                        (uintptr_t)m->x+right); return true;
    case SCALED_TEXT:
        if (m->current!=ZOS_MODULE_DRAW || !(s=string_at(v,a[2],512))) return false;
        if (a[0]>=m->w || a[1]>=m->h) return true;
        right=a[5]>m->w?m->w:a[5];
        zos_ui_scaled_text((uintptr_t)m->x+a[0],(uintptr_t)m->y+a[1],s,a[3],a[4]&65535u,
                           a[4]>>16,(uintptr_t)m->x+right); return true;
    case TLS_OPEN:
    case TCP_OPEN:
        src=zos_rv32_read(v,a[0],a[1]);
        if (!src || !user_action || !a[1] || a[1]>253 || a[2]>65535) return false;
        m->used_network=true;
        m->frame.yield_after_ecall=true;
        m->waiting_io=!zos_app_io_start(m,op==TLS_OPEN ? ZOS_IO_HTTPS : ZOS_IO_TCP,
                                        src,NULL,a[1],(uint16_t)a[2],r);
        return true;
    case TLS_READ:
    case TLS_WRITE:
        if (!user_action || a[1]>STREAM_LIMIT) return false;
        if (op==TLS_READ) {
            dst=zos_rv32_write(v,a[0],a[1]);
            if (!dst) return false;
            m->waiting_io=!zos_app_io_start(m,ZOS_IO_READ,NULL,dst,a[1],0,r);
        } else {
            src=zos_rv32_read(v,a[0],a[1]);
            if (!src) return false;
            m->waiting_io=!zos_app_io_start(m,ZOS_IO_WRITE,src,NULL,a[1],0,r);
        }
        if (m->waiting_io || ++m->transfers>=16 || zos_net_now_ms()-m->slice_start>=8)
            m->frame.yield_after_ecall=true;
        return true;
    case TLS_CLOSE:
        if (!user_action) zos_app_io_cancel(m);
        else if (!zos_app_io_start(m,ZOS_IO_CLOSE,NULL,NULL,0,0,r)) {
            m->waiting_io=true;
            m->frame.yield_after_ecall=true;
        }
        return true;
    case WAV_PLAY:
        src=zos_rv32_read(v,a[1],a[2]);
        if (!user_action || !src || a[2]>ZOS_MEDIA_MAX_WAV || !memory_work(m,a[2])) return false;
        *r=(uint32_t)zos_media_play_wav(m,src,a[2]);
        if (*r==ZOS_MEDIA_OK) m->audio_token=a[0];
        return true;
    case AUDIO_STATE:
        *r=m->audio_token==a[0] && zos_media_playing(m); return true;
    case AUDIO_STOP:
        if (m->audio_token==a[0]) zos_media_stop(m);
        return true;
    case ZOS_APP_BLIT_SURFACE: {
        struct zos_surface surface;
        _Static_assert(sizeof surface == 32, "surface wire layout");
        src=zos_rv32_read(v,a[0],sizeof surface);
        if (m->current!=ZOS_MODULE_DRAW || !src) return false;
        memcpy(&surface,src,sizeof surface);
        uint64_t row_bytes=(uint64_t)surface.width*4;
        if (!row_bytes || !surface.height || row_bytes>surface.pitch ||
            !surface.dest_width || !surface.dest_height || surface.first_row>surface.dest_height ||
            a[3]>surface.dest_height-surface.first_row || surface.format>ZOS_BGRA8_PREMULTIPLIED) return false;
        uint64_t extent=(uint64_t)(surface.height-1)*surface.pitch+row_bytes;
        if (extent>UINT32_MAX || !(src=zos_rv32_read(v,surface.pixels,(uint32_t)extent))) return false;
        if (a[1]>=m->w || a[2]>=m->h || !a[3]) return true;
        w=surface.dest_width<m->w-a[1] ? surface.dest_width : m->w-a[1];
        h=a[3]<m->h-a[2] ? a[3] : m->h-a[2];
        if (!charge(&m->pixels,(size_t)w*h)) return false;
        zos_ui_blit_surface((uintptr_t)m->x+a[1],(uintptr_t)m->y+a[2],h,&surface,src);
        return true;
    }
    case BLIT_RGBA_ROW:
        if (m->current != ZOS_MODULE_DRAW || !a[2] || a[2] > 16384 ||
            !a[4] || a[4] > 16384 || !(src=zos_rv32_read(v,a[3],(size_t)a[4]*4))) return false;
        if (a[0] >= m->w || a[1] >= m->h) return true;
        w = m->w - a[0];
        if (w > a[2]) w = a[2];
        if (!charge(&m->pixels,w)) return false;
        zos_ui_rgba_row((uintptr_t)m->x+a[0],(uintptr_t)m->y+a[1],a[2],src,a[4]);
        return true;
    case MOVE_BYTES:
    case FILL_BYTES:
        dst=zos_rv32_write(v,a[0],a[2]);
        src=op==MOVE_BYTES ? zos_rv32_read(v,a[1],a[2]) : NULL;
        if (!dst || (op==MOVE_BYTES && !src) ||
            !bulk_copy(m,a[0],src,(uint8_t)a[1],a[2],src && a[0]>a[1] && a[0]-a[1]<a[2])) return false;
        *r=a[0]; return true;
    default: return false;
    }
}
const char *zos_module_error(const struct zos_module *m) {
    if (m) switch (m->fault) {
    case ZOS_RV32_BUDGET:
        if (m->current==ZOS_MODULE_DRAW) return "Drawing the window exceeded its frame budget.";
        if (m->current==ZOS_MODULE_POLL) return "Polling the window exceeded its frame budget.";
        return "The app exceeded its startup or shutdown budget.";
    case ZOS_RV32_MEMORY: return "The app accessed an invalid memory address.";
    case ZOS_RV32_INSTRUCTION: return "The app used an unsupported instruction.";
    case ZOS_RV32_SYSCALL: return "The app made an invalid system request.";
    case ZOS_RV32_CONFIGURATION: return "The module could not start this operation.";
    default: break;
    }
    return "The app reported an execution error.";
}

static char *append_hex(char *out, uint32_t value) {
    static const char digits[]="0123456789abcdef";
    for (unsigned i=0;i<8;i++) *out++=digits[(value>>(28-i*4))&15];
    return out;
}

void zos_module_trace(const struct zos_module *m,char trace[ZOS_MODULE_TRACE_BYTES]) {
    static const char *const events[]={"", "open", "poll", "key", "click", "draw", "close"};
    trace[0]=0;
    if (!m || !m->current || m->current>ZOS_MODULE_CLOSE) return;
    char *at=trace;
    memcpy(at,"event=",6); at+=6;
    const char *event=events[m->current];
    while (*event) *at++=*event++;
    memcpy(at," pc=",4); at=append_hex(at+4,m->frame.pc);
    if (m->fault==ZOS_RV32_SYSCALL) {
        memcpy(at," service=",9); at=append_hex(at+9,m->frame.r[17]);
    }
    *at=0;
}

static int finish_event(struct zos_module *m,enum zos_rv32_result why,uint32_t result) {
    m->pending=false;
    zos_app_io_cancel(m);
    if (why!=ZOS_RV32_OK) {
        m->failed=true;
        zos_media_stop(m);
        char trace[ZOS_MODULE_TRACE_BYTES];
        m->fault=why;
        zos_module_trace(m,trace);
        zk_serial_write("ZOS_APP_MODULE_TRAP ");
        zk_serial_write(trace);
        zk_serial_write(" ");
        zk_serial_write(zos_module_error(m));
        zk_serial_write("\n");
        return -1;
    }
    return (int32_t)result;
}

bool zos_module_pending(const struct zos_module *m) {
    return m && m->pending;
}

bool zos_module_waiting_io(const struct zos_module *m) { return m && m->waiting_io; }

static void begin_slice(struct zos_module *m) {
    m->calls=SLICE_CALLS;
    m->transfers=0;
    m->slice_start=zos_net_now_ms();
    m->memory_work=SLICE_BYTES;
}

int zos_module_step(struct zos_module *m) {
    if (!zos_module_pending(m)) return 0;
    if (m->waiting_io) {
        if (!zos_app_io_resume(m,&m->frame.r[10])) return 0;
        m->waiting_io=false;
    }
    uint32_t result=0;
    if (m->growth.memory) {
        growth_step(m,SLICE_BYTES);
        return 0;
    }
    if (m->bulk.remaining) {
        bulk_step(m);
        return 0;
    }
    begin_slice(m);
    enum zos_rv32_result why=zos_rv32_resume(&m->vm,&m->frame,GESTURE_SLICE,system_call,m,&result);
    if (why==ZOS_RV32_BUDGET) return 0;
    return finish_event(m,why,result)<0 ? -1 : 1;
}

int zos_module_event(struct zos_module *m,unsigned event,uint32_t a,uint32_t b,uint32_t c,uint32_t d) {
    if (!m || m->failed || event<ZOS_MODULE_OPEN || event>ZOS_MODULE_CLOSE) return -1;
    if (zos_module_pending(m)) {
        if (event==ZOS_MODULE_DRAW) {
            struct zos_clip_state clip=zos_ui_push_clip(a,b,c,d);
            zk_graphics_rectangle(a,b,c,d,0x0c1510);
            if (c>32 && d>36)
                zos_ui_scaled_text(a+16,b+12,m->used_network?"Loading...":"Working...",0xeaf5eb,16,1,a+c);
            zos_ui_pop_clip(clip);
        }
        return 0;
    }
    m->current=event;
    m->logs=0;
    m->used_network=false;
    m->calls=65536;
    m->memory_work=256u<<20;
    m->entropy_left=65536;
    uint32_t args[6]={event,a,b,c,d,0}, result=0;
    struct zos_clip_state saved={0};
    if (event==ZOS_MODULE_DRAW) {
        m->x=a; m->y=b; m->w=c; m->h=d;
        m->pixels=(size_t)c*d*12+16384;
        args[1]=args[2]=0;
        saved=zos_ui_push_clip(a,b,c,d);
    }
    uint32_t budget=event==ZOS_MODULE_POLL ? 100000 : 16000000;
    bool resumable=gesture(m);
    if (resumable) {
        begin_slice(m);
        budget=GESTURE_SLICE;
    }
    enum zos_rv32_result why=zos_rv32_start(&m->vm,&m->frame,m->entry,m->stack,args);
    if (why==ZOS_RV32_OK)
        why=zos_rv32_resume(&m->vm,&m->frame,budget,system_call,m,&result);
    if (event==ZOS_MODULE_DRAW) zos_ui_pop_clip(saved);
    if (resumable && why==ZOS_RV32_BUDGET) {
        m->pending=true;
        return 1;
    }
    return finish_event(m,why,result);
}
struct zos_module *zos_module_open(const struct zos_package *pkg,struct zos_span image) {
    if (!pkg || !image.data || image.size<32 || image.size>ZOS_PACKAGE_MAX_BYTES) return NULL;
    const uint8_t *p=image.data;
    bool dynamic=!memcmp(p,"ZRV2",4);
    if (!dynamic && memcmp(p,"ZRV1",4)) return NULL;
    uint32_t entry=u32le(p+4), text=u32le(p+8), rw=u32le(p+12), file=u32le(p+16);
    uint32_t bss=u32le(p+20), stack=u32le(p+24), limit=u32le(p+28);
    /* Zero opts into growth within the RV32 address space and actual RAM.
     * Existing modules with an explicit ceiling keep that ceiling. */
    const uint32_t address_limit=UINT32_MAX & ~(PAGE-1u);
    if (dynamic) {
        if (limit) return NULL;
        limit=address_limit;
    } else if (!limit || limit>(64u<<20)) return NULL;
    /* Startup is synchronous. Dynamic images request a small initial working
     * set and grow the heap in scheduled, cancellable chunks during use. */
    if (stack>(64u<<20)) return NULL;
    if ((entry&3) || (text&3) || entry>=text || rw<text || file<rw || bss<file ||
        file!=image.size-32 || stack<bss || stack-bss<16384 || (stack&15) ||
        limit<stack || limit>address_limit) return NULL;
    struct zos_module *m=zos_desktop_alloc(sizeof *m);
    if (!m) return NULL;
    m->capacity=(stack+PAGE-1)&~(PAGE-1u);
    m->vm=(struct zos_rv32){zos_desktop_guest_reserve(m->capacity),stack,text,rw};
    m->entry=entry; m->stack=stack; m->max_memory=limit; m->package=pkg;
    if (m->vm.memory) {
        memcpy(m->vm.memory,p+32,file);
        memset(m->vm.memory+file,0,stack-file);
        if (zos_module_event(m,ZOS_MODULE_OPEN,ZOS_APP_FEATURE_SURFACE|ZOS_APP_FEATURE_RANDOM_BYTES,0,0,0)>0) return m;
    }
    zos_media_stop(m);
    zos_desktop_free(m->vm.memory);
    zos_desktop_free(m);
    return NULL;
}
size_t zos_module_bytes(const struct zos_module *m) {
    if (!m) return 0;
    size_t bytes=zos_desktop_allocation_bytes(m)+zos_desktop_allocation_bytes(m->vm.memory);
    if (m->growth.memory && m->growth.memory!=m->vm.memory)
        bytes+=zos_desktop_allocation_bytes(m->growth.memory);
    return bytes;
}
void zos_module_close(struct zos_module *m) {
    if (!m) return;
    if (!m->failed && !zos_module_pending(m)) (void)zos_module_event(m,ZOS_MODULE_CLOSE,0,0,0,0);
    zos_media_stop(m); zos_app_io_cancel(m);
    if (m->growth.memory && m->growth.memory!=m->vm.memory) zos_desktop_free(m->growth.memory);
    zos_desktop_free(m->vm.memory); zos_desktop_free(m);
}
