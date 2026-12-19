/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 02: Radix-2 f32 FFT + Madgwick IMU Sensor Fusion + FOC PID
 *   Real single-precision MCU DSP/control workload comparing HW FPU (Cortex-M4F,
 *   RV32IMAFC) directly against soft-float MCUs (Cortex-M0, RV32IMAC, RV32EC, AVR, MSP430).
 */

#include "emb_bench.h"

#if EMB_TINY
#define NFFT     32
#define NIMU     24
#define NFOC     32
#else
#define NFFT     128
#define NIMU     160
#define NFOC     200
#endif

static float fft_re[NFFT];
static float fft_im[NFFT];

static float fast_sinf(float x) {
    while (x > 3.14159265f)  x -= 6.28318530f;
    while (x < -3.14159265f) x += 6.28318530f;
    float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.00833333f - x2 * 0.00019841f)));
}

static float fast_cosf(float x) {
    return fast_sinf(x + 1.57079632f);
}

static float fast_inv_sqrtf(float x) {
    /* Quake/Madgwick-style bit-level initial guess + 2 Newton-Raphson steps */
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u = UINT32_C(0x5f3759df) - (v.u >> 1);
    float y = v.f;
    float x2 = x * 0.5f;
    y = y * (1.5f - x2 * y * y);
    y = y * (1.5f - x2 * y * y);
    return y;
}

static void radix2_fft_f32(float *re, float *im, int n) {
    int j = 0;
    for (int i = 1; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1;
        float ang = -6.28318530f / (float)len;
        float wlen_r = fast_cosf(ang);
        float wlen_i = fast_sinf(ang);
        for (int i = 0; i < n; i += len) {
            float wr = 1.0f, wi = 0.0f;
            for (int k = 0; k < half; ++k) {
                float ur = re[i + k], ui = im[i + k];
                float vr = re[i + k + half] * wr - im[i + k + half] * wi;
                float vi = re[i + k + half] * wi + im[i + k + half] * wr;
                re[i + k]        = ur + vr;
                im[i + k]        = ui + vi;
                re[i + k + half] = ur - vr;
                im[i + k + half] = ui - vi;
                float nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

/* Madgwick 6-DOF IMU attitude update */
static void madgwick_step(float q[4], float gx, float gy, float gz,
                          float ax, float ay, float az, float dt) {
    float q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
    float qDot0 = 0.5f * (-q1 * gx - q2 * gy - q3 * gz);
    float qDot1 = 0.5f * ( q0 * gx + q2 * gz - q3 * gy);
    float qDot2 = 0.5f * ( q0 * gy - q1 * gz + q3 * gx);
    float qDot3 = 0.5f * ( q0 * gz + q1 * gy - q2 * gx);

    float rnorm = fast_inv_sqrtf(ax * ax + ay * ay + az * az);
    ax *= rnorm; ay *= rnorm; az *= rnorm;

    float f0 = 2.0f * (q1 * q3 - q0 * q2) - ax;
    float f1 = 2.0f * (q0 * q1 + q2 * q3) - ay;
    float f2 = 2.0f * (0.5f - q1 * q1 - q2 * q2) - az;

    float s0 = -2.0f * q2 * f0 + 2.0f * q1 * f1;
    float s1 =  2.0f * q3 * f0 + 2.0f * q0 * f1 - 4.0f * q1 * f2;
    float s2 = -2.0f * q0 * f0 + 2.0f * q3 * f1 - 4.0f * q2 * f2;
    float s3 =  2.0f * q1 * f0 + 2.0f * q2 * f1;
    float sn = fast_inv_sqrtf(s0 * s0 + s1 * s1 + s2 * s2 + s3 * s3 + 1e-12f);

    const float beta = 0.041f;
    q0 += (qDot0 - beta * s0 * sn) * dt;
    q1 += (qDot1 - beta * s1 * sn) * dt;
    q2 += (qDot2 - beta * s2 * sn) * dt;
    q3 += (qDot3 - beta * s3 * sn) * dt;

    float qn = fast_inv_sqrtf(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
    q[0] = q0 * qn; q[1] = q1 * qn; q[2] = q2 * qn; q[3] = q3 * qn;
}

int main(void) {
    /* 1. Radix-2 f32 FFT */
    for (int i = 0; i < NFFT; ++i) {
        fft_re[i] = fast_sinf((float)i * 0.21f) + 0.5f * fast_cosf((float)i * 0.53f);
        fft_im[i] = fast_cosf((float)i * 0.17f) * 0.25f;
    }
    radix2_fft_f32(fft_re, fft_im, NFFT);
#if !EMB_TINY
    radix2_fft_f32(fft_re, fft_im, NFFT);
#endif

    /* 2. Madgwick IMU attitude fusion */
    float q[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    for (int k = 0; k < NIMU; ++k) {
        float t = (float)k * 0.01f;
        madgwick_step(q, 0.12f, -0.08f, 0.05f,
                      0.1f * fast_sinf(t), 0.1f * fast_cosf(t), 9.81f, 0.005f);
    }

    /* 3. Field-Oriented Control (Clarke + Park + PI + Inverse Park) */
    float int_d = 0.0f, int_q = 0.0f, acc_foc = 0.0f;
    for (int k = 0; k < NFOC; ++k) {
        float th = (float)k * 0.09f;
        float s = fast_sinf(th), c = fast_cosf(th);
        float ia = 1.2f * c, ib = 1.2f * fast_cosf(th - 2.0943951f);
        float ialpha = ia;
        float ibeta  = 0.57735027f * (ia + 2.0f * ib);
        float id =  ialpha * c + ibeta * s;
        float iq = -ialpha * s + ibeta * c;
        float ed = 0.0f - id, eq = 1.5f - iq;
        int_d += ed * 0.002f; int_q += eq * 0.002f;
        float vd = 0.8f * ed + int_d;
        float vq = 0.8f * eq + int_q;
        float valpha = vd * c - vq * s;
        float vbeta  = vd * s + vq * c;
        acc_foc += valpha * 0.1f + vbeta * 0.05f;
    }

    int32_t c0 = (int32_t)(fft_re[1] * 100.0f + fft_im[2] * 100.0f);
    int32_t c1 = (int32_t)((q[0] + q[1] * 2.0f + q[2] * 3.0f + q[3] * 4.0f) * 1000.0f);
    int32_t c2 = (int32_t)(acc_foc * 100.0f);
    uint32_t chk = UINT32_C(2166136261);
    chk = emb_fnv1a_u32(chk, (uint32_t)c0);
    chk = emb_fnv1a_u32(chk, (uint32_t)c1);
    chk = emb_fnv1a_u32(chk, (uint32_t)c2);
    emb_print_chk(chk);
    return 0;
}
