#include <stdint.h>

/* Embedded packages use the same immutable archive as the standalone download. */
__asm__(".pushsection .rodata\n"
        ".balign 8\n"
        "zos_notes_package_start:\n"
        ".incbin \"NotesOS.zapp\"\n"
        "zos_notes_package_end:\n"
        ".popsection\n");
extern const unsigned char zos_notes_package_start[], zos_notes_package_end[];

uintptr_t zos_bundled_package(uint32_t index, uint32_t field) {
    if (index != 0) return 0;
    uintptr_t start = (uintptr_t)zos_notes_package_start;
    if (field == 0) return start;
    if (field == 1) return (uintptr_t)zos_notes_package_end - start;
    return 0;
}
