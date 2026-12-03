// Builds the output file: one assembly record per assembly, then one record per method.
// Portable C++ (no Windows headers) so it can be unit tested on the build host.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct GnAssembly {
    uint64_t id;          // first 8 bytes of the MVID, little endian
    const char *pathUtf8; // absolute Windows path
};

struct GnMethod {
    uint32_t assembly;    // index into the assembly array
    uint32_t token;       // mdMethodDef (0x06xxxxxx)
    uint32_t count;       // score, never 0
};

// Assembly id from the MVID's 16 bytes in memory order.
uint64_t gn_assembly_id(const uint8_t mvid[16]);

// Exact size of the file gn_build_output writes.
size_t gn_output_size(const GnAssembly *asms, uint32_t nAsms, uint32_t nMethods);

// Writes the file into out (gn_output_size bytes): one load record per assembly
// (pass only assemblies that methods reference), then one record per method.
// Methods must reference valid assembly indexes. Returns bytes written.
size_t gn_build_output(uint8_t *out, const GnAssembly *asms, uint32_t nAsms,
                        const GnMethod *methods, uint32_t nMethods);
