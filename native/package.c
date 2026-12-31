/* ZSPKG1 is the binary .zapp/.zgame format emitted by the Z# packager.
 * Members stay in the original buffer. No extraction or native code loading.
 * Hashes check consistency of the package, not a publisher's identity. */
#include "package.h"
#include "sha256.h"

static const char startup_path[] = ".zsharp-bytecode/startup.zbc";

static const uint8_t *take(struct zos_span *input, size_t count) {
    if (count > input->size) return NULL;
    const uint8_t *start = input->data;
    input->data += count;
    input->size -= count;
    return start;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int equal(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int matches(struct zos_span value, const char *text, size_t size) {
    return value.size == size && equal(value.data, (const uint8_t *)text, size);
}

#define LITERAL(span, literal) matches((span), (literal), sizeof(literal) - 1)

static int read_text(struct zos_span *input, size_t limit, struct zos_span *out) {
    const uint8_t *length = take(input, 4);
    if (!length) return ZOS_PKG_INVALID;
    size_t n = le32(length);
    if (n > limit) return ZOS_PKG_LIMIT;
    const uint8_t *text = take(input, n);
    if (!text || !n) return ZOS_PKG_INVALID;
    *out = (struct zos_span){text, n};
    return ZOS_PKG_OK;
}

static int valid_pid(struct zos_span text) {
    for (size_t i = 0; i < text.size; ++i) {
        uint8_t c = text.data[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_')
            return 0;
    }
    return text.size != 0;
}

static int printable(struct zos_span text) {
    for (size_t i = 0; i < text.size; ++i)
        if (text.data[i] < 32 || text.data[i] == 127) return 0;
    return 1;
}

/* Only canonical relative member names can be selected as resources. */
static int valid_path(struct zos_span path) {
    if (!printable(path)) return 0;
    size_t component = 0;
    for (size_t i = 0; i <= path.size; ++i) {
        if (i == path.size || path.data[i] == '/') {
            if (component == i || path.data[i - 1] == '.' || path.data[i - 1] == ' ')
                return 0;
            component = i + 1;
        } else {
            switch (path.data[i]) {
            case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|':
                return 0;
            }
        }
    }
    return 1;
}

struct member {
    struct zos_span path, content;
    const uint8_t *hash;
};

static int read_member(struct zos_span *input, struct member *member) {
    int result = read_text(input, ZOS_PACKAGE_MAX_PATH, &member->path);
    if (result != ZOS_PKG_OK) return result;
    const uint8_t *length = take(input, 8);
    member->hash = take(input, 32);
    if (!length || !member->hash) return ZOS_PKG_INVALID;
    if (le32(length + 4) || le32(length) > ZOS_PACKAGE_MAX_BYTES) return ZOS_PKG_LIMIT;
    size_t n = le32(length);
    const uint8_t *content = take(input, n);
    if (!content) return ZOS_PKG_INVALID;
    member->content = (struct zos_span){content, n};
    return ZOS_PKG_OK;
}

static int hash_matches(struct zos_span first, struct zos_span second, const uint8_t *expected) {
    struct sha256 context;
    uint8_t digest[32];
    zos_sha256_init(&context);
    zos_sha256_update(&context, first.data, first.size);
    zos_sha256_update(&context, second.data, second.size);
    zos_sha256_finish(&context, digest);
    return equal(digest, expected, sizeof digest);
}

static int program_info(struct zos_span file, const struct zos_package *verify_against,
                        unsigned *script_kind) {
    static const uint8_t domain[] = "zsharp.project.identity.v1:";
    struct zos_span bytes = file, pid, source;
    const uint8_t *header = take(&bytes, 8);
    if (!header || !equal(header, (const uint8_t *)"ZSBC", 4)) return ZOS_PKG_INVALID;
    if (!zos_supported_bytecode(le32(header + 4))) return ZOS_PKG_UNSUPPORTED;
    int rc = read_text(&bytes, 128, &pid);
    if (rc != ZOS_PKG_OK) return rc;
    const uint8_t *identity = take(&bytes, 32);
    const uint8_t *build_hash = take(&bytes, 32);
    if (!identity || !build_hash) return ZOS_PKG_INVALID;
    if (verify_against) {
        if (pid.size != verify_against->pid.size || !equal(pid.data, verify_against->pid.data, pid.size))
            return ZOS_PKG_INTEGRITY;
        if (!hash_matches((struct zos_span){domain, sizeof domain - 1}, pid, identity))
            return ZOS_PKG_INTEGRITY;
        if (!hash_matches((struct zos_span){file.data, (size_t)(build_hash - file.data)}, bytes, build_hash))
            return ZOS_PKG_INTEGRITY;
    }
    rc = read_text(&bytes, ZOS_PACKAGE_MAX_PATH, &source);
    if (rc != ZOS_PKG_OK) return rc;
    const uint8_t *type = take(&bytes, 2);
    if (!type || type[0] > 4 || type[1] != (type[0] == ZOS_SCRIPT_WINDOW))
        return ZOS_PKG_INVALID;
    if (script_kind) *script_kind = type[0];
    return ZOS_PKG_OK;
}

static int startup_matches(unsigned package_kind, unsigned script_kind) {
    return (package_kind == ZOS_PKG_APP &&
            (script_kind == ZOS_SCRIPT_WINDOW || script_kind == ZOS_SCRIPT_REGULAR)) ||
           (package_kind == ZOS_PKG_GAME && script_kind == ZOS_SCRIPT_GAME);
}

int zos_package_startup_kind(const struct zos_package *package) {
    unsigned kind;
    /* The immutable archive and hashes were already checked by zos_package_open. */
    if (!package || !package->bytecode.data ||
        program_info(package->bytecode, NULL, &kind) != ZOS_PKG_OK ||
        !startup_matches(package->kind, kind)) return -1;
    return (int)kind;
}

int zos_package_verify_bytecode(const struct zos_package *package, struct zos_span bytecode) {
    if (!package || !package->pid.data || !bytecode.data) return ZOS_PKG_INVALID;
    if (bytecode.size > ZOS_PACKAGE_MAX_BYTES) return ZOS_PKG_LIMIT;
    return program_info(bytecode, package, NULL);
}

/* Record each name's length-field offset (+1 so that zero means empty).
 * The offset table uses 4 KiB regardless of archive size. */
#define PATH_SLOTS (2u * ZOS_PACKAGE_MAX_FILES)
static int unique_path(uint32_t offsets[PATH_SLOTS], const uint8_t *base, struct zos_span path) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < path.size; ++i) h = (h ^ path.data[i]) * 16777619u;
    uint32_t slot = h % PATH_SLOTS;
    while (offsets[slot]) {
        const uint8_t *field = base + (offsets[slot] - 1);
        if (le32(field) == path.size && equal(field + 4, path.data, path.size)) return 0;
        slot = (slot + 1) % PATH_SLOTS;
    }
    offsets[slot] = (uint32_t)(path.data - 4 - base) + 1;
    return 1;
}

int zos_package_open(const uint8_t *data, size_t size, struct zos_package *out) {
    if (!out) return ZOS_PKG_INVALID;
    *out = (struct zos_package){0};
    if (size > ZOS_PACKAGE_MAX_BYTES) return ZOS_PKG_LIMIT;
    if (!data) return ZOS_PKG_INVALID;
    struct zos_span input = {data, size};
    const uint8_t *header = take(&input, 32);
    if (!header) return ZOS_PKG_INVALID;
    if (!equal(header, (const uint8_t *)"ZSPKG1\r\n", 8) || le32(header + 8) != 1)
        return ZOS_PKG_UNSUPPORTED;

    struct zos_package parsed = {0};
    parsed.kind = le32(header + 12);
    if (parsed.kind != ZOS_PKG_APP && parsed.kind != ZOS_PKG_GAME) return ZOS_PKG_UNSUPPORTED;
    for (size_t i = 0; i < 4; ++i) parsed.version[i] = le32(header + 16 + i * 4);
    int rc = read_text(&input, 128, &parsed.pid);
    if (rc != ZOS_PKG_OK) return rc;
    rc = read_text(&input, 255, &parsed.name);
    if (rc != ZOS_PKG_OK) return rc;
    if (!valid_pid(parsed.pid) || !printable(parsed.name)) return ZOS_PKG_INVALID;
    const uint8_t *count = take(&input, 4);
    if (!count || !le32(count)) return ZOS_PKG_INVALID;
    parsed.file_count = le32(count);
    if (parsed.file_count > ZOS_PACKAGE_MAX_FILES) return ZOS_PKG_LIMIT;
    parsed.entries = input;
    uint32_t path_offsets[PATH_SLOTS] = {0};
    struct zos_span settings = {0};
    for (uint32_t i = 0; i < parsed.file_count; ++i) {
        struct member m;
        rc = read_member(&input, &m);
        if (rc != ZOS_PKG_OK) return rc;
        if (!valid_path(m.path) || !unique_path(path_offsets, parsed.entries.data, m.path))
            return ZOS_PKG_INVALID;
        if (!hash_matches(m.content, (struct zos_span){0}, m.hash)) return ZOS_PKG_INTEGRITY;
        if (LITERAL(m.path, startup_path)) parsed.bytecode = m.content;
        if (LITERAL(m.path, "project.zsettings")) settings = m.content;
    }
    if (input.size || !settings.size) return ZOS_PKG_INVALID;
    if (!parsed.bytecode.data) return ZOS_PKG_NO_BYTECODE;
    unsigned kind = 0;
    rc = program_info(parsed.bytecode, &parsed, &kind);
    if (rc != ZOS_PKG_OK) return rc;
    if (!startup_matches(parsed.kind, kind)) return ZOS_PKG_INVALID;
    *out = parsed;
    return ZOS_PKG_OK;
}

int zos_package_next(struct zos_span *entries, struct zos_span *path, struct zos_span *content) {
    if (!entries || !path || !content) return ZOS_PKG_INVALID;
    if (!entries->size) return ZOS_PKG_NOT_FOUND;
    struct member m;
    int rc = read_member(entries, &m);
    if (rc == ZOS_PKG_OK) {
        *path = m.path;
        *content = m.content;
    }
    return rc;
}

int zos_package_find(const struct zos_package *package, const char *path, struct zos_span *out) {
    if (!out) return ZOS_PKG_INVALID;
    *out = (struct zos_span){0};
    if (!package || !package->entries.data || !path) return ZOS_PKG_INVALID;
    size_t n = 0;
    while (n <= ZOS_PACKAGE_MAX_PATH && path[n]) ++n;
    if (n > ZOS_PACKAGE_MAX_PATH) return ZOS_PKG_LIMIT;
    struct zos_span entries = package->entries;
    for (uint32_t i = 0; i < package->file_count; ++i) {
        struct member m;
        int rc = read_member(&entries, &m);
        if (rc != ZOS_PKG_OK) return rc;
        if (matches(m.path, path, n)) {
            *out = m.content;
            return ZOS_PKG_OK;
        }
    }
    return ZOS_PKG_NOT_FOUND;
}
