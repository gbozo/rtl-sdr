#ifndef RTL_NCO_H
#define RTL_NCO_H

#include <stdint.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923
#endif

#define NCO_LUT_SIZE 1024
#define NCO_LUT_BITS 10
#define NCO_FRAC_BITS 6
#define NCO_FRAC_MUL (1.0 / (double)(1 << NCO_FRAC_BITS))

extern double nco_sin_lut[NCO_LUT_SIZE];
extern double nco_cos_lut[NCO_LUT_SIZE];

void nco_init(void);

static inline void nco_sincos(double phase, double *sin_out, double *cos_out)
{
    double idx_f = phase * (1.0 / (2.0 * M_PI)) * NCO_LUT_SIZE;
    int idx = ((int)idx_f) & (NCO_LUT_SIZE - 1);
    double frac = idx_f - (int)idx_f;
    int next = (idx + 1) & (NCO_LUT_SIZE - 1);
    *sin_out = nco_sin_lut[idx] + frac * (nco_sin_lut[next] - nco_sin_lut[idx]);
    *cos_out = nco_cos_lut[idx] + frac * (nco_cos_lut[next] - nco_cos_lut[idx]);
}

static inline void nco_sincos_u32(uint32_t phase, double *sin_out, double *cos_out)
{
    uint32_t idx_frac = phase >> (32 - NCO_LUT_BITS - NCO_FRAC_BITS);
    int idx = (idx_frac >> NCO_FRAC_BITS) & (NCO_LUT_SIZE - 1);
    double frac = (double)(idx_frac & ((1 << NCO_FRAC_BITS) - 1)) * NCO_FRAC_MUL;
    int next = (idx + 1) & (NCO_LUT_SIZE - 1);
    *sin_out = nco_sin_lut[idx] + frac * (nco_sin_lut[next] - nco_sin_lut[idx]);
    *cos_out = nco_cos_lut[idx] + frac * (nco_cos_lut[next] - nco_cos_lut[idx]);
}

static inline double fast_atan2(double y, double x)
{
    double ax, ay, a, s, r;
    if (x == 0.0 && y == 0.0)
        return 0.0;
    ax = fabs(x);
    ay = fabs(y);
    a = (ax < ay) ? (ax / ay) : (ay / ax);
    s = a * a;
    r = ((-0.0464964749 * s + 0.15931422) * s - 0.327622764) * s * a + a;
    if (ay > ax)
        r = M_PI_2 - r;
    if (x < 0.0)
        r = M_PI - r;
    if (y < 0.0)
        r = -r;
    return r;
}

#endif
