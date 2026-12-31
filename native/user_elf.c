#include "user_elf.h"
#include <string.h>

/* The target and file are both little-endian x86-64. Copy headers into
 * aligned locals because the containing file may begin at any byte address. */
struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header size");
_Static_assert(sizeof(struct program_header) == 56, "ELF64 program header size");

enum { PT_NULL = 0, PT_LOAD = 1, PT_NOTE = 4, PT_PHDR = 6, PT_GNU_STACK = 0x6474e551 };

static bool plan_segment(struct zos_user_elf *plan, const struct program_header *p,
                         size_t size, bool *entry_found) {
    uint64_t limit = ZOS_USER_BASE + ZOS_USER_IMAGE_BYTES;
    if (!(p->flags & ZOS_USER_READ) || (p->flags & ~7u) ||
        ((p->flags & ZOS_USER_EXEC) && (p->flags & ZOS_USER_WRITE)) ||
        p->offset > size || p->filesz > size - p->offset || p->filesz > p->memsz ||
        p->vaddr < ZOS_USER_BASE || p->vaddr > limit || p->memsz > limit - p->vaddr)
        return false;
    if (p->align > 1 && ((p->align & (p->align - 1)) ||
                          ((p->vaddr ^ p->offset) & (p->align - 1))))
        return false;
    if (!p->memsz) return true;
    size_t first = (p->vaddr - ZOS_USER_BASE) / ZOS_USER_PAGE_SIZE;
    size_t last = (p->vaddr - ZOS_USER_BASE + p->memsz - 1) / ZOS_USER_PAGE_SIZE;
    for (size_t i = first; i <= last; ++i) {
        if (plan->permissions[i]) return false;
        plan->permissions[i] = (uint8_t)p->flags;
    }
    if ((p->flags & ZOS_USER_EXEC) && plan->entry >= p->vaddr &&
        plan->entry - p->vaddr < p->filesz)
        *entry_found = true;
    return true;
}

bool zos_user_elf_load(const uint8_t *image, size_t size, struct zos_user_elf *layout,
                       uint8_t memory[ZOS_USER_IMAGE_BYTES]) {
    struct elf_header h;
    if (!image || !layout || !memory || size < sizeof(h)) return false;
    memcpy(&h, image, sizeof(h));
    static const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0};
    if (memcmp(h.ident, ident, sizeof(ident)) || h.type != 2 || h.machine != 62 ||
        h.version != 1 || h.flags || h.ehsize != sizeof(h) ||
        h.phentsize != sizeof(struct program_header) || !h.phnum || h.phnum > 64 ||
        h.phoff < sizeof(h) || h.phoff > size || h.phnum > (size - h.phoff) / h.phentsize)
        return false;

    struct zos_user_elf plan = {.entry = h.entry};
    bool entry_found = false;
    for (unsigned i = 0; i < h.phnum; ++i) {
        struct program_header p;
        memcpy(&p, image + h.phoff + i * h.phentsize, sizeof(p));
        switch (p.type) {
        case PT_LOAD:
            if (!plan_segment(&plan, &p, size, &entry_found)) return false;
            break;
        case PT_GNU_STACK:
            if (p.flags & ZOS_USER_EXEC) return false;
            break;
        case PT_PHDR:
        case PT_NOTE:
        case PT_NULL:
            break;
        default:
            /* In particular, there is no interpreter, dynamic linker or TLS. */
            return false;
        }
    }
    if (!entry_found) return false;

    memset(memory, 0, ZOS_USER_IMAGE_BYTES);
    for (unsigned i = 0; i < h.phnum; ++i) {
        struct program_header p;
        memcpy(&p, image + h.phoff + i * h.phentsize, sizeof(p));
        if (p.type == PT_LOAD && p.filesz)
            memcpy(memory + (p.vaddr - ZOS_USER_BASE), image + p.offset, (size_t)p.filesz);
    }
    *layout = plan;
    return true;
}
