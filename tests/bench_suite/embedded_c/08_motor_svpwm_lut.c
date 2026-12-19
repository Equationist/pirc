/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 08: Fixed-Point Integer Motor Control (SVPWM) & Sensor LUT
 *   Zero-floating-point microcontroller control loop: Q15 quarter-wave sin/cos
 *   LUT with linear interpolation, Clarke & Park transforms, 6-sector Space-Vector
 *   PWM duty generation, 5-tap median filter, NTC thermistor LUT, and Q15 PI loop.
 */

#include "emb_bench.h"

#if EMB_TINY
#define NSTEPS 128
#else
#define NSTEPS 1200
#endif

/* Quarter-wave Q15 sine table: 33 entries covering [0, pi/2] inclusive */
static const int16_t SIN_Q15[33] = {
        0,  1608,  3212,  4808,  6393,  7962,  9512, 11039,
    12539, 14010, 15446, 16846, 18204, 19519, 20787, 22005,
    23170, 24279, 25329, 26319, 27245, 28105, 28898, 29621,
    30273, 30852, 31356, 31785, 32137, 32412, 32609, 32728,
    32767
};

/* Piecewise-linear NTC thermistor ADC->deci-Celsius LUT (16 breakpoints, ADC 0..4095) */
static const int16_t NTC_TEMP_DC[17] = {
    1250, 1080, 935, 810, 700, 602, 512, 430,
     352,  278, 206, 134,  62, -14, -96,-192, -310
};

static inline int16_t sat16(int32_t x) {
    if (x > 32767) return 32767;
    if (x < -32768) return -32768;
    return (int16_t)x;
}

static inline int16_t q15_mul(int16_t a, int16_t b) {
    int32_t p = (int32_t)a * (int32_t)b;
    return sat16((p + 16384) >> 15);
}

/* Angle in [0, 65535] represents [0, 2*pi). Interpolates SIN_Q15. */
static int16_t sin_q15_lut(uint16_t angle) {
    uint16_t quad = (uint16_t)(angle >> 14);
    uint16_t pos  = (uint16_t)(angle & 0x3FFFu); /* 14 bits in quadrant */
    if (quad & 1u) pos = (uint16_t)(0x4000u - pos);
    uint16_t idx  = (uint16_t)(pos >> 9);       /* 0..32 */
    uint16_t frac = (uint16_t)(pos & 0x1FFu);   /* 9-bit fraction */
    int32_t v;
    if (idx >= 32u) {
        v = SIN_Q15[32];
    } else {
        int32_t y0 = SIN_Q15[idx];
        int32_t y1 = SIN_Q15[idx + 1u];
        v = y0 + (((y1 - y0) * (int32_t)frac) >> 9);
    }
    return (quad >= 2u) ? (int16_t)(-v) : (int16_t)v;
}

static inline int16_t cos_q15_lut(uint16_t angle) {
    return sin_q15_lut((uint16_t)(angle + 16384u));
}

/* 5-tap sliding median filter (sorting network, branch-minimal) */
static int16_t median5(const int16_t w[5]) {
    int16_t a[5] = { w[0], w[1], w[2], w[3], w[4] };
    for (int i = 1; i < 5; ++i) {
        int16_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
    return a[2];
}

/* Piecewise-linear ADC (0..4095) -> temperature in 0.1 deg C */
static int16_t ntc_adc_to_temp(uint16_t adc) {
    if (adc > 4095u) adc = 4095u;
    uint16_t seg = (uint16_t)(adc >> 8);    /* 0..15 */
    uint16_t rem = (uint16_t)(adc & 0xFFu); /* 0..255 */
    int32_t t0 = NTC_TEMP_DC[seg];
    int32_t t1 = NTC_TEMP_DC[seg + 1u];
    return (int16_t)(t0 + (((t1 - t0) * (int32_t)rem) >> 8));
}

/* 6-sector Space Vector PWM duty calculation (outputs 0..4095 PWM counts) */
static void svpwm_q15(int16_t valpha, int16_t vbeta,
                      uint16_t *ta, uint16_t *tb, uint16_t *tc) {
    /* sqrt(3)/2 in Q15 = 28378 */
    int32_t va = (int32_t)vbeta;
    int32_t vb = ((int32_t)valpha * 28378 - (int32_t)vbeta * 16384) >> 15;
    int32_t vc = (-(int32_t)valpha * 28378 - (int32_t)vbeta * 16384) >> 15;

    int32_t vmin = va;
    if (vb < vmin) vmin = vb;
    if (vc < vmin) vmin = vc;
    int32_t vmax = va;
    if (vb > vmax) vmax = vb;
    if (vc > vmax) vmax = vc;
    int32_t vcom = (vmin + vmax) >> 1;

    int32_t da = 2048 + (((va - vcom) * 2047) >> 15);
    int32_t db = 2048 + (((vb - vcom) * 2047) >> 15);
    int32_t dc = 2048 + (((vc - vcom) * 2047) >> 15);

    if (da < 0) da = 0; else if (da > 4095) da = 4095;
    if (db < 0) db = 0; else if (db > 4095) db = 4095;
    if (dc < 0) dc = 0; else if (dc > 4095) dc = 4095;
    *ta = (uint16_t)da;
    *tb = (uint16_t)db;
    *tc = (uint16_t)dc;
}

int main(void) {
    int16_t adc_win[5] = { 1800, 1810, 1795, 1805, 1802 };
    int32_t int_d = 0, int_q = 0;
    uint16_t theta = 0u;
    uint32_t seed = UINT32_C(0x55AA1234);
    uint32_t chk = UINT32_C(2166136261);

    for (int s = 0; s < NSTEPS; ++s) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        theta = (uint16_t)(theta + 731u);

        /* Synthetic 3-phase current measurements ia, ib (ic = -ia - ib) */
        int16_t ia = (int16_t)(sin_q15_lut(theta) >> 1) + (int16_t)(((int32_t)(seed & 255u)) - 128);
        int16_t ib = (int16_t)(sin_q15_lut((uint16_t)(theta - 21845u)) >> 1);

        /* Clarke transform: alpha = ia, beta = (ia + 2*ib) / sqrt(3) (1/sqrt(3) in Q15 = 18919) */
        int16_t ialpha = ia;
        int16_t ibeta  = sat16((((int32_t)ia + 2 * (int32_t)ib) * 18919) >> 15);

        /* Park transform into rotor dq frame */
        int16_t sn = sin_q15_lut(theta);
        int16_t cs = cos_q15_lut(theta);
        int16_t id = sat16((int32_t)q15_mul(ialpha, cs) + (int32_t)q15_mul(ibeta, sn));
        int16_t iq = sat16((int32_t)q15_mul(ibeta, cs) - (int32_t)q15_mul(ialpha, sn));

        /* Anti-windup Q15 PI controllers (id_ref = 0, iq_ref = 12000) */
        int32_t err_d = 0 - (int32_t)id;
        int32_t err_q = 12000 - (int32_t)iq;
        int_d += err_d >> 4;
        int_q += err_q >> 4;
        if (int_d > 24000) int_d = 24000; else if (int_d < -24000) int_d = -24000;
        if (int_q > 24000) int_q = 24000; else if (int_q < -24000) int_q = -24000;

        int16_t vd = sat16((err_d >> 1) + int_d);
        int16_t vq = sat16((err_q >> 1) + int_q);

        /* Inverse Park transform */
        int16_t valpha = sat16((int32_t)q15_mul(vd, cs) - (int32_t)q15_mul(vq, sn));
        int16_t vbeta  = sat16((int32_t)q15_mul(vd, sn) + (int32_t)q15_mul(vq, cs));

        /* SVPWM modulation */
        uint16_t ta = 0u, tb = 0u, tc = 0u;
        svpwm_q15(valpha, vbeta, &ta, &tb, &tc);

        /* Thermal ADC median filter + NTC LUT derating check */
        adc_win[s % 5] = (uint16_t)(1600u + ((seed >> 16) & 0x3FFu));
        int16_t filt_adc = median5(adc_win);
        int16_t temp_dc = ntc_adc_to_temp((uint16_t)filt_adc);

        uint32_t packed = ((uint32_t)ta << 20) ^ ((uint32_t)tb << 10) ^ (uint32_t)tc ^
                          (uint32_t)(uint16_t)temp_dc;
        chk = emb_fnv1a_u32(chk, packed);
    }

    emb_print_chk(chk);
    return 0;
}
