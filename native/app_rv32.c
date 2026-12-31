/* RV32IM application execution. Instructions, registers and stack addresses
 * always remain guest values. Only a checked ECALL can invoke a host service. */
#include "app_rv32.h"

#define RETURN_ADDRESS UINT32_C(0xfffffffc)

static bool contains(uint32_t limit, uint32_t address, uint32_t bytes) {
    return address <= limit && bytes <= limit - address;
}

const uint8_t *zos_rv32_read(const struct zos_rv32 *vm, uint32_t address, uint32_t length) {
    if (!vm || !vm->memory || !contains(vm->memory_size, address, length)) return 0;
    return vm->memory + address;
}

uint8_t *zos_rv32_write(const struct zos_rv32 *vm, uint32_t address, uint32_t length) {
    if (!vm || !vm->memory || address < vm->writable_start ||
        !contains(vm->memory_size, address, length)) return 0;
    return vm->memory + address;
}

static uint32_t read_word(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t extend(uint32_t value, unsigned bits) {
    uint32_t sign = UINT32_C(1) << (bits - 1);
    return (value ^ sign) - sign;
}

static int64_t signed32(uint32_t value) {
    return (int64_t)(value ^ UINT32_C(0x80000000)) - INT64_C(0x80000000);
}

static uint32_t signed_shift(uint32_t value, unsigned shift) {
    uint32_t sign = 0u - (value >> 31);
    return ((value ^ sign) >> shift) ^ sign;
}

static uint32_t alu(unsigned op, uint32_t a, uint32_t b, bool alternate) {
    switch (op) {
    case 0: return alternate ? a - b : a + b;
    case 1: return a << (b & 31);
    case 2: return signed32(a) < signed32(b);
    case 3: return a < b;
    case 4: return a ^ b;
    case 5: return alternate ? signed_shift(a, b & 31) : a >> (b & 31);
    case 6: return a | b;
    default: return a & b;
    }
}

static uint32_t multiply_divide(unsigned op, uint32_t a, uint32_t b) {
    switch (op) {
    case 0: return a * b;
    case 1: return (uint32_t)((uint64_t)(signed32(a) * signed32(b)) >> 32);
    case 2: return (uint32_t)((uint64_t)(signed32(a) * (int64_t)b) >> 32);
    case 3: return (uint32_t)(((uint64_t)a * b) >> 32);
    /* Widen signed operands so INT32_MIN / -1 has defined RV32 behavior. */
    case 4: return b ? (uint32_t)(signed32(a) / signed32(b)) : UINT32_MAX;
    case 5: return b ? a / b : UINT32_MAX;
    case 6: return b ? (uint32_t)(signed32(a) % signed32(b)) : a;
    default: return b ? a % b : a;
    }
}

static uint32_t branch_offset(uint32_t instruction) {
    return extend((instruction >> 31) << 12 | ((instruction >> 7) & 1) << 11 |
                  ((instruction >> 25) & 63) << 5 | ((instruction >> 8) & 15) << 1, 13);
}
static uint32_t jump_offset(uint32_t instruction) {
    return extend((instruction >> 31) << 20 | (instruction & 0xff000) |
                  ((instruction >> 20) & 1) << 11 | ((instruction >> 21) & 1023) << 1, 21);
}

enum zos_rv32_result zos_rv32_start(const struct zos_rv32 *vm, struct zos_rv32_frame *frame,
    uint32_t entry, uint32_t stack_top, const uint32_t args[6]) {
    if (!vm || !vm->memory || vm->text_end > vm->writable_start ||
        vm->writable_start > vm->memory_size || vm->memory_size >= RETURN_ADDRESS ||
        stack_top > vm->memory_size || stack_top < vm->writable_start ||
        (stack_top & 15u)) return ZOS_RV32_CONFIGURATION;
    *frame = (struct zos_rv32_frame){.pc = entry};
    uint32_t *r = frame->r;
    r[1] = RETURN_ADDRESS;
    r[2] = stack_top;
    if (args) for (unsigned i = 0; i < 6; i++) r[10 + i] = args[i];

    return ZOS_RV32_OK;
}

enum zos_rv32_result zos_rv32_resume(const struct zos_rv32 *vm, struct zos_rv32_frame *frame,
    uint32_t budget, zos_rv32_ecall host, void *context, uint32_t *result) {
    enum zos_rv32_result fault;
    uint32_t *r = frame->r;
    uint32_t pc = frame->pc;
    while (budget--) {
        if ((pc & 3u) || !contains(vm->text_end, pc, 4)) goto memory_fault;
        uint32_t instruction = read_word(vm->memory + pc);
        uint32_t next = pc + 4;
        unsigned rd = (instruction >> 7) & 31;
        unsigned op = (instruction >> 12) & 7;
        unsigned mode = instruction >> 25;
        uint32_t a = r[(instruction >> 15) & 31];
        uint32_t b = r[(instruction >> 20) & 31];
        uint32_t imm = extend(instruction >> 20, 12);
        uint32_t value = 0;
        switch (instruction & 127) {
        case 0x37: value = instruction & 0xfffff000u; break;                 /* LUI */
        case 0x17: value = pc + (instruction & 0xfffff000u); break;          /* AUIPC */
        case 0x6f: value = next; next = pc + jump_offset(instruction); break;
        case 0x67:
            if (op) goto instruction_fault;
            value = next;
            next = (a + imm) & ~1u;
            if (next == RETURN_ADDRESS) {
                if (result) *result = r[10];
                return ZOS_RV32_OK;
            }
            break;
        case 0x63: {
            bool take;
            switch (op) {
            case 0: take = a == b; break;
            case 1: take = a != b; break;
            case 4: take = signed32(a) < signed32(b); break;
            case 5: take = signed32(a) >= signed32(b); break;
            case 6: take = a < b; break;
            case 7: take = a >= b; break;
            default: goto instruction_fault;
            }
            if (take) next = pc + branch_offset(instruction);
            rd = 0;
            break;
        }
        case 0x03: {
            if (op == 3 || op > 5) goto instruction_fault;
            unsigned width = 1u << (op & 3);
            uint32_t address = a + imm;
            if ((address & (width - 1)) || !contains(vm->memory_size, address, width))
                goto memory_fault;
            const uint8_t *p = vm->memory + address;
            if (width == 4) value = read_word(p);
            else {
                value = p[0];
                if (width == 2) value |= (uint32_t)p[1] << 8;
                if (op < 4) value = extend(value, width * 8);
            }
            break;
        }
        case 0x23: {
            if (op > 2) goto instruction_fault;
            unsigned width = 1u << op;
            uint32_t offset = extend((mode << 5) | rd, 12);
            uint32_t address = a + offset;
            if ((address & (width - 1)) || address < vm->writable_start ||
                !contains(vm->memory_size, address, width)) goto memory_fault;
            uint8_t *p = vm->memory + address;
            p[0] = (uint8_t)b;
            if (width >= 2) p[1] = (uint8_t)(b >> 8);
            if (width == 4) { p[2] = (uint8_t)(b >> 16); p[3] = (uint8_t)(b >> 24); }
            rd = 0;
            break;
        }
        case 0x13: {
            if ((op == 1 && mode != 0) || (op == 5 && mode != 0 && mode != 0x20))
                goto instruction_fault;
            value = alu(op, a, imm, op == 5 && mode == 0x20);
            break;
        }
        case 0x33:
            if (mode == 1) value = multiply_divide(op, a, b);
            else if (mode == 0 || (mode == 0x20 && (op == 0 || op == 5)))
                value = alu(op, a, b, mode != 0);
            else goto instruction_fault;
            break;
        case 0x0f:
            /* Single-threaded guest memory. FENCE needs no host operation. */
            if (op != 0) goto instruction_fault;
            rd = 0;
            break;
        case 0x73:
            if (instruction != 0x00000073u) goto instruction_fault;
            if (!host || !host(context, r[17], r + 10, &value)) goto service_fault;
            rd = 10;
            if (frame->yield_after_ecall) {
                frame->yield_after_ecall = false;
                budget = 0;
            }
            break;
        default:
            goto instruction_fault;
        }
        if (rd) r[rd] = value;
        pc = next;
    }
    fault = ZOS_RV32_BUDGET;
    goto stopped;
memory_fault:
    fault = ZOS_RV32_MEMORY;
    goto stopped;
instruction_fault:
    fault = ZOS_RV32_INSTRUCTION;
    goto stopped;
service_fault:
    fault = ZOS_RV32_SYSCALL;
stopped:
    frame->pc = pc;
    return fault;
}

enum zos_rv32_result zos_rv32_call(const struct zos_rv32 *vm, uint32_t entry,
    uint32_t stack_top, const uint32_t args[6], uint32_t budget,
    zos_rv32_ecall host, void *context, uint32_t *result) {
    struct zos_rv32_frame frame;
    enum zos_rv32_result why = zos_rv32_start(vm, &frame, entry, stack_top, args);
    if (why != ZOS_RV32_OK) return why;
    return zos_rv32_resume(vm, &frame, budget, host, context, result);
}
