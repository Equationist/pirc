/* Pre-release regression helper for ada-pir (ADA-2: C ABI non-record composite returns). */
#include <stdint.h>
#include <string.h>

typedef struct { int32_t v[4]; } Vec4;
typedef struct { int32_t v[6]; } Vec6;
typedef struct { const char *ptr; int64_t first; int64_t last; } AdaStrDesc;

extern Vec4 prerel_make_vec4(int32_t base);
extern Vec6 prerel_make_vec6(int32_t base);
extern AdaStrDesc prerel_make_tag(int32_t n);

Vec4 prerel_c_make_vec4(int32_t base) {
    Vec4 r;
    for (int i = 0; i < 4; i++) {
        r.v[i] = base + i * 10;
    }
    return r;
}

int32_t prerel_c_verify_exports(void) {
    Vec4 v4 = prerel_make_vec4(100);
    if (v4.v[0] != 100 || v4.v[1] != 101 || v4.v[2] != 102 || v4.v[3] != 103) {
        return 1;
    }
    Vec6 v6 = prerel_make_vec6(200);
    for (int i = 0; i < 6; i++) {
        if (v6.v[i] != 200 + i * 2) {
            return 2;
        }
    }
    AdaStrDesc sd = prerel_make_tag(3);
    if (!sd.ptr || sd.first != 1 || sd.last != 4) {
        return 3;
    }
    if (memcmp(sd.ptr, "TAG3", 4) != 0) {
        return 4;
    }
    return 0;
}
