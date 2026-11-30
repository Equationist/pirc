/*
 * Regression test for GCC PR36671 / PR44136 / PR51472 / PR53908 & C99 §6.7.8 / §6.7.2.1:
 *  - Designated initializer sequential continuation after nested designator
 *  - Out-of-order array designators & later designator overrides
 *  - Union active-member switch via designated initializer zeroes tail bytes
 *  - FAM struct tail padding (offsetof < sizeof) & struct copy preserving FAM payload
 */
#include "c99_test.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct SeqS {
    int a[2];
    int b;
};

union SwitchU {
    uint32_t whole;
    struct {
        uint16_t lo;
        uint16_t hi;
    } parts;
};

struct PaddedFam {
    uint64_t hdr;
    uint8_t tag;
    uint8_t payload[];
};

static struct SeqS g_seq = { .a[0] = 10, 20, 30 };
static union SwitchU g_u = { .whole = 0xAABBCCDDu, .parts.lo = 0x1234u };

int main(void) {
    C99_BEGIN("c67_bug_gcc_pr44136_desig_init_and_fam",
              "GCC PR44136/PR53908: desig-init continuation, union switch, FAM tail-pad copy");

    /* Static nested designator continuation & union switch */
    C99_CHECK_EQ(g_seq.a[0], 10);
    C99_CHECK_EQ(g_seq.a[1], 20);
    C99_CHECK_EQ(g_seq.b, 30);
    C99_CHECK_EQ(g_u.parts.lo, 0x1234u);
    C99_CHECK_EQ(g_u.parts.hi, 0u);

    /* Automatic nested designator continuation & array override */
    int x = c99_opaque_int(10);
    struct SeqS ls = { .a[0] = x, x + 10, x + 20 };
    C99_CHECK_EQ(ls.a[0], 10);
    C99_CHECK_EQ(ls.a[1], 20);
    C99_CHECK_EQ(ls.b, 30);

    int a[5] = { [2] = 10, 20, [0] = 1, 2, [2] = 99 };
    C99_CHECK_EQ(a[0], 1);
    C99_CHECK_EQ(a[1], 2);
    C99_CHECK_EQ(a[2], 99);
    C99_CHECK_EQ(a[3], 20);
    C99_CHECK_EQ(a[4], 0);

    union SwitchU lu = { .whole = (uint32_t)c99_opaque_int(0x12345678), .parts.lo = 42u };
    C99_CHECK_EQ(lu.parts.lo, 42u);
    C99_CHECK_EQ(lu.parts.hi, 0u);

    /* GCC PR53908: FAM tail padding & struct assignment does NOT touch bytes >= sizeof */
    C99_CHECK(offsetof(struct PaddedFam, payload) == 9);
    C99_CHECK(sizeof(struct PaddedFam) == 16);

    size_t alloc_sz = sizeof(struct PaddedFam) + 16;
    struct PaddedFam *src = (struct PaddedFam *)calloc(1, alloc_sz);
    struct PaddedFam *dst = (struct PaddedFam *)calloc(1, alloc_sz);
    C99_CHECK(src != NULL && dst != NULL);

    src->hdr = 0x1122334455667788ULL;
    src->tag = 0x5Au;
    /* Place canary bytes past sizeof(struct PaddedFam) in dst */
    uint8_t *dst_bytes = (uint8_t *)dst;
    for (size_t i = sizeof(struct PaddedFam); i < alloc_sz; i++) {
        dst_bytes[i] = 0xEEu;
    }

    *dst = *src;
    C99_CHECK_UEQ(dst->hdr, 0x1122334455667788ULL);
    C99_CHECK_EQ(dst->tag, 0x5Au);
    for (size_t i = sizeof(struct PaddedFam); i < alloc_sz; i++) {
        C99_CHECK_EQ(dst_bytes[i], 0xEEu);
    }

    free(src);
    free(dst);
    C99_END();
}
