#include "writer.h"
#include <string.h>

static const uint64_t kReserved = 0xffffffffffffffffull;
static const uint32_t kAssemblyLoad = 0xffffffffu;
static const uint32_t kExtension = 0xffffffdcu;
static const uint8_t kKindMethod = 8;
static const uint8_t kVersion = 1;

static uint8_t *put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
    return p + 4;
}
static uint8_t *put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
    return p + 8;
}

uint64_t gn_assembly_id(const uint8_t mvid[16]) {
    uint64_t id = 0;
    for (int i = 7; i >= 0; i--) id = (id << 8) | mvid[i];
    return id == kReserved ? 0xfffffffffffffffeull : id;
}

// Size of one load record that starts at file offset `at`.
static size_t loadSize(size_t at, const char *path) {
    size_t end = at + 12 + 8 + strlen(path) + 1;
    return ((end + 3) & ~(size_t)3) - at;
}

size_t gn_output_size(const GnAssembly *asms, uint32_t nAsms, uint32_t nMethods) {
    size_t at = 0;
    for (uint32_t i = 0; i < nAsms; i++) at += loadSize(at, asms[i].pathUtf8);
    return at + (size_t)nMethods * 36;
}

size_t gn_build_output(uint8_t *out, const GnAssembly *asms, uint32_t nAsms,
                        const GnMethod *methods, uint32_t nMethods) {
    uint8_t *p = out;
    for (uint32_t i = 0; i < nAsms; i++) {
        size_t n = loadSize((size_t)(p - out), asms[i].pathUtf8);
        uint8_t *start = p;
        p = put64(p, kReserved);
        p = put32(p, kAssemblyLoad);
        p = put64(p, asms[i].id);
        size_t len = strlen(asms[i].pathUtf8);
        memcpy(p, asms[i].pathUtf8, len);
        p += len;
        memset(p, 0, n - (size_t)(p - start));
        p = start + n;
    }
    for (uint32_t i = 0; i < nMethods; i++) {
        p = put64(p, kReserved);
        p = put32(p, kExtension);
        *p++ = kKindMethod;
        *p++ = kVersion;
        *p++ = 0;
        *p++ = 0;
        p = put32(p, 16);
        p = put64(p, asms[methods[i].assembly].id);
        p = put32(p, methods[i].token);
        p = put32(p, methods[i].count ? methods[i].count : 1);
    }
    return (size_t)(p - out);
}
