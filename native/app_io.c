/* DNS, TCP and TLS keep their normal call stacks while waiting for packets.
 * Only the app event is suspended. The desktop keeps control of polling,
 * painting and input, including closing the window that owns this request. */
#include "app_io.h"
#include "app_stream.h"
#include "network.h"
#include "tcp.h"

extern void zos_app_io_switch(void **from, void *to);
static _Alignas(16) uintptr_t stack[65536 / sizeof(uintptr_t)];
static struct {
    const void *owner;
    enum zos_io_op operation;
    const uint8_t *src;
    uint8_t *dst;
    size_t len;
    uint16_t port;
    void *worker, *desktop;
    int result;
    unsigned polls;
    bool finished, cancelled;
} job;

static bool wait_packet(void) {
    if (job.cancelled) return false;
    /* Poll a small burst for immediately available packets. Outstanding
     * waits resume after the desktop services the network and advances time. */
    if (job.polls) {
        --job.polls;
        zos_net_poll();
    } else {
        zos_app_io_switch(&job.worker, job.desktop);
    }
    return !job.cancelled;
}

static void run(void) {
    switch (job.operation) {
    case ZOS_IO_HTTPS:
        job.result=zos_app_stream_open(job.owner,job.src,job.len,job.port); break;
    case ZOS_IO_TCP:
        job.result=zos_app_stream_open_tcp(job.owner,job.src,job.len,job.port); break;
    case ZOS_IO_READ:
        job.result=zos_app_stream_read(job.owner,job.dst,job.len); break;
    case ZOS_IO_WRITE:
        job.result=zos_app_stream_write(job.owner,job.src,job.len); break;
    case ZOS_IO_CLOSE:
        zos_app_stream_close(job.owner); job.result=0; break;
    }
    job.finished=true;
    zos_app_io_switch(&job.worker,job.desktop);
    __builtin_unreachable();
}

bool zos_app_io_resume(const void *owner,uint32_t *result) {
    if (job.owner!=owner || !owner) { *result=(uint32_t)ZOS_STREAM_UNAVAILABLE; return true; }
    job.polls=4;
    zos_tcp_set_wait(wait_packet);
    zos_app_io_switch(&job.desktop,job.worker);
    zos_tcp_set_wait(NULL);
    if (!job.finished) return false;
    *result=(uint32_t)job.result;
    job.owner=NULL;
    job.src=NULL;
    job.dst=NULL;
    return true;
}

bool zos_app_io_start(const void *owner,enum zos_io_op op,const uint8_t *src,
                      uint8_t *dst,size_t len,uint16_t port,uint32_t *result) {
    if (job.owner) {
        *result=op==ZOS_IO_CLOSE ? 0 : (uint32_t)ZOS_STREAM_BUSY;
        return true;
    }
    /* Six saved registers followed by RET's destination and the ABI's
     * eight-byte entry alignment. TLS already supplies its own crypto stack. */
    uintptr_t *frame=stack+sizeof(stack)/sizeof(*stack)-8;
    for (unsigned i=0;i<6;i++) frame[i]=0;
    frame[6]=(uintptr_t)run;
    job.owner=owner; job.operation=op; job.src=src; job.dst=dst;
    job.len=len; job.port=port; job.worker=frame;
    job.finished=false; job.cancelled=false;
    return zos_app_io_resume(owner,result);
}

static bool stop_wait(void) { return false; }
void zos_app_io_cancel(const void *owner) {
    if (job.owner==owner && owner) {
        uint32_t ignored;
        job.cancelled=true;
        /* Each suspended wait returns a transport error. Unwind even the
         * TLS stack before the VM buffer or the module identity can be freed. */
        (void)zos_app_io_resume(owner,&ignored);
    }
    zos_tcp_set_wait(stop_wait);
    zos_app_stream_close(owner);
    zos_tcp_set_wait(NULL);
}
