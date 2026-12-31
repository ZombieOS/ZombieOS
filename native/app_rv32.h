#ifndef ZOS_APP_RV32_H
#define ZOS_APP_RV32_H
#include <stdbool.h>
#include <stdint.h>

/* All guest addresses are byte offsets within this instance. Text starts
 * at zero. Constants may follow text before the writable data and stack. */
struct zos_rv32 {
    uint8_t *memory;
    uint32_t memory_size, text_end, writable_start;
};

enum zos_rv32_result {
    ZOS_RV32_OK,
    ZOS_RV32_CONFIGURATION,
    ZOS_RV32_INSTRUCTION,
    ZOS_RV32_MEMORY,
    ZOS_RV32_SYSCALL,
    ZOS_RV32_BUDGET
};

/* ECALL uses a7 for the operation, a0..a5 for arguments and a0 for the
 * result. Denied or unknown operations return false and trap this call. */
typedef bool (*zos_rv32_ecall)(void *context, uint32_t operation,
                               const uint32_t args[6], uint32_t *result);

struct zos_rv32_frame {
    uint32_t r[32], pc;
    bool yield_after_ecall;
};
enum zos_rv32_result zos_rv32_start(const struct zos_rv32 *vm, struct zos_rv32_frame *frame,
    uint32_t entry, uint32_t stack_top, const uint32_t args[6]);
enum zos_rv32_result zos_rv32_resume(const struct zos_rv32 *vm, struct zos_rv32_frame *frame,
    uint32_t budget, zos_rv32_ecall host, void *context, uint32_t *result);
enum zos_rv32_result zos_rv32_call(const struct zos_rv32 *vm, uint32_t entry,
    uint32_t stack_top, const uint32_t args[6], uint32_t budget,
    zos_rv32_ecall host, void *context, uint32_t *result);

/* For host calls taking a guest address and an untrusted byte length. */
const uint8_t *zos_rv32_read(const struct zos_rv32 *vm, uint32_t address, uint32_t length);
uint8_t *zos_rv32_write(const struct zos_rv32 *vm, uint32_t address, uint32_t length);
#endif
