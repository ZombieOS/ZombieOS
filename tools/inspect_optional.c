/* Host-side metadata reader. Only ZOS's package parser handles these bytes. */
#include "../native/package.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char *end;
    unsigned long size = strtoul(argv[1], &end, 10);
    if (*end || !size || size > ZOS_PACKAGE_MAX_BYTES) return 2;
    uint8_t *bytes = malloc(size);
    if (!bytes) return 2;
    if (fread(bytes, 1, size, stdin) != size || fgetc(stdin) != EOF || ferror(stdin)) {
        free(bytes);
        return 2;
    }
    struct zos_package package;
    int rc = zos_package_open(bytes, size, &package);
    if (rc == ZOS_PKG_UNSUPPORTED || rc == ZOS_PKG_NO_BYTECODE || rc == ZOS_PKG_LIMIT) {
        free(bytes);
        return 3;
    }
    if (rc != ZOS_PKG_OK) {
        fprintf(stderr, "Malformed ZSPKG1 or integrity check failed (code %d)\n", rc);
        free(bytes);
        return 1;
    }
    /* Leave launcher policy to Release.zsharp. The tag is arbitrary binary
     * package data, so stream it last, after the printable title. */
    printf("%u\n", package.kind);
    fwrite(package.pid.data, 1, package.pid.size, stdout);
    putchar('\n');
    fwrite(package.name.data, 1, package.name.size, stdout);
    putchar('\n');
    struct zos_span tag;
    if (zos_package_find(&package, "zos/category.txt", &tag) == ZOS_PKG_OK)
        fwrite(tag.data, 1, tag.size, stdout);
    free(bytes);
    return ferror(stdout) ? 2 : 0;
}
