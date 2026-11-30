/*
 * ISO C99 §6.7.2.1p16 (Flexible Array Members) & §6.7.3.1 (restrict)
 * & §6.7.5.3 ([static const restrict N] array parameters).
 */
#include "c99_test.h"
#include <stddef.h>
#include <stdlib.h>

struct Packet {
    int len;
    int data[];
};

static int dot_restrict(int n, const int *restrict a, const int *restrict b) {
    int s = 0;
    for (int i = 0; i < n; i++) {
        s += a[i] * b[i];
    }
    return s;
}

static int sum_static4(int a[static const restrict 4]) {
    return a[0] + a[1] + a[2] + a[3];
}

int main(void) {
    C99_BEGIN("c67_c99_fam_and_restrict", "C99 flexible array members, restrict, and [static const restrict 4]");

    C99_CHECK(sizeof(struct Packet) >= sizeof(int));
    C99_CHECK(offsetof(struct Packet, data) >= sizeof(int));

    int n = c99_opaque_int(6);
    struct Packet *pkt = (struct Packet *)malloc(offsetof(struct Packet, data) + (size_t)n * sizeof(int));
    C99_CHECK(pkt != NULL);
    pkt->len = n;
    for (int i = 0; i < n; i++) {
        pkt->data[i] = i + 1;
    }

    int b[6] = { 10, 20, 30, 40, 50, 60 };
    C99_CHECK_EQ(dot_restrict(pkt->len, pkt->data, b), 910);
    C99_CHECK_EQ(sum_static4(pkt->data), 10);

    free(pkt);
    C99_END();
}
