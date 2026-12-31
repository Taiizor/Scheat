/* Any input must survive compression, whatever it pretends to be.
 * The first byte selects the level. */
#include "scheat.h"
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    scheat_params p;
    uint8_t *c, *d;
    size_t cn, dn;
    scheat_params_init(&p, data[0] % 8); /* 8 and 9 use the same code with more memory */
    p.threads = 1;
    data++;
    size--;
    const scheat_status s = scheat_compress_alloc(&c, &cn, data, size, &p);
    if (s == SCHEAT_ERROR_MEMORY) return 0;
    if (s || cn > scheat_compress_bound(size)) abort();
    if (scheat_decompress_alloc(&d, &dn, c, cn, NULL) || dn != size || memcmp(d, data, size)) abort();
    scheat_free(c);
    scheat_free(d);
    return 0;
}
