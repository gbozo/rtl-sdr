#include "rtl_nco.h"
#include <math.h>

double nco_sin_lut[NCO_LUT_SIZE];
double nco_cos_lut[NCO_LUT_SIZE];
static int nco_initialized = 0;

void nco_init(void)
{
    if (nco_initialized)
        return;
    for (int i = 0; i < NCO_LUT_SIZE; i++) {
        double ph = 2.0 * M_PI * i / NCO_LUT_SIZE;
        nco_sin_lut[i] = sin(ph);
        nco_cos_lut[i] = cos(ph);
    }
    nco_initialized = 1;
}
