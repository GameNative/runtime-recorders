// Record encoding for the output file. Every record size is a multiple of 4, so records can be
// appended to the file in any batches.
// Portable C++ (no Windows headers) so it can be unit tested on the build host.
#pragma once
#include <stddef.h>
#include <stdint.h>

static const size_t kGnMethodRecordSize = 36;

// Assembly id from the MVID's 16 bytes in memory order.
uint64_t gn_assembly_id(const uint8_t mvid[16]);

// Size of the assembly load record for path (UTF-8).
size_t gn_assembly_record_size(const char *path);

// Write one record at p and return the end.
uint8_t *gn_put_assembly(uint8_t *p, uint64_t id, const char *path);
uint8_t *gn_put_method(uint8_t *p, uint64_t assemblyId, uint32_t token, uint32_t score);
