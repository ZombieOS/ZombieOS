#ifndef ZOS_APP_MODULE_H
#define ZOS_APP_MODULE_H
#include "package.h"
#include <stdbool.h>

#define ZOS_MODULE_PATH "Runtime/main.zrv"
enum zos_module_event {
    ZOS_MODULE_OPEN=1, ZOS_MODULE_POLL, ZOS_MODULE_KEY, ZOS_MODULE_CLICK,
    ZOS_MODULE_DRAW, ZOS_MODULE_CLOSE
};
struct zos_module;
struct zos_module *zos_module_open(const struct zos_package *package, struct zos_span image);
int zos_module_event(struct zos_module *module, unsigned event, uint32_t a, uint32_t b,
                     uint32_t c, uint32_t d);
/* Static storage: the message remains valid after destroying the module. */
const char *zos_module_error(const struct zos_module *module);
#define ZOS_MODULE_TRACE_BYTES 48
void zos_module_trace(const struct zos_module *module, char trace[ZOS_MODULE_TRACE_BYTES]);
bool zos_module_pending(const struct zos_module *module);
bool zos_module_waiting_io(const struct zos_module *module);
int zos_module_step(struct zos_module *module);
size_t zos_module_bytes(const struct zos_module *module);
void zos_module_close(struct zos_module *module);
#endif
