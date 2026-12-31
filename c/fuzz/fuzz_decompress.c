/* Damaged and hostile archives: must never crash, hang or read out of bounds. */
#include "scheat.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const scheat_dparams p = { 1, 1 << 20, (uint64_t)512 << 20 };
    uint8_t *out;
    size_t n;
    if (scheat_decompress_alloc(&out, &n, data, size, &p) == SCHEAT_OK) scheat_free(out);
    return 0;
}
