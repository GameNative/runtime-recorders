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

size_t gn_assembly_record_size(const char *path) {
    return (12 + 8 + strlen(path) + 1 + 3) & ~(size_t)3;
}

uint8_t *gn_put_assembly(uint8_t *p, uint64_t id, const char *path) {
    size_t n = gn_assembly_record_size(path), len = strlen(path);
    uint8_t *start = p;
    p = put64(p, kReserved);
    p = put32(p, kAssemblyLoad);
    p = put64(p, id);
    memcpy(p, path, len);
    p += len;
    memset(p, 0, n - (size_t)(p - start));
    return start + n;
}

uint8_t *gn_put_method(uint8_t *p, uint64_t assemblyId, uint32_t token, uint32_t score) {
    p = put64(p, kReserved);
    p = put32(p, kExtension);
    *p++ = kKindMethod;
    *p++ = kVersion;
    *p++ = 0;
    *p++ = 0;
    p = put32(p, 16);
    p = put64(p, assemblyId);
    p = put32(p, token);
    return put32(p, score ? score : 1);
}
