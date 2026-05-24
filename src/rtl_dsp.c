#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "rtl_dsp.h"
#include "rtl_nco.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_TAPS 16384
#define MAX_STAGES 5

struct dsp_stage {
	double  *coeffs;
	double  *delay_i;
	double  *delay_q;
	int      num_taps;
	int      decimation;
	int      counter;
	int      wp;
	int      buf_size;
};

struct rtlsdr_dsp {
	uint64_t input_rate;
	uint64_t output_rate;
	uint64_t bandwidth;
	uint64_t freq_offset;

	uint32_t nco_phase;
	uint32_t nco_phase_inc;

	int      num_stages;
	struct dsp_stage stages[MAX_STAGES];

	int      dc_remove;
	double   dc_beta;
	double   dc_est_i;
	double   dc_est_q;

	int      noise_blanker;
	double   nb_alpha;
	double   nb_threshold_sq;
	double   nb_threshold_low_sq;
	double   nb_avg_mag_sq;
	int      nb_blank_count;
	int      nb_guard;

	void (*prep)(struct rtlsdr_dsp *, double *, double *);
	int (*process_fn)(struct rtlsdr_dsp *, const int16_t *, size_t,
	                  int16_t *, size_t *);
};

static double blackman_harris(int n, int N)
{
	double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
	double t = 2.0 * M_PI * n / (N - 1);
	return a0 - a1 * cos(t) + a2 * cos(2 * t) - a3 * cos(3 * t);
}

static void design_lowpass(double *coeffs, int num_taps, double cutoff)
{
	int i, mid = (num_taps - 1) / 2;
	double sum = 0.0;

	for (i = 0; i < num_taps; i++) {
		int k = i - mid;
		double sinc;
		if (k == 0)
			sinc = 2.0 * cutoff;
		else
			sinc = sin(2.0 * M_PI * cutoff * k) / (M_PI * k);
		coeffs[i] = sinc * blackman_harris(i, num_taps);
		sum += coeffs[i];
	}

	if (sum != 0.0)
		for (i = 0; i < num_taps; i++)
			coeffs[i] /= sum;
}

static inline int stage_run(struct dsp_stage *st,
			    double in_i, double in_q,
			    double *out_i, double *out_q)
{
	st->delay_i[st->wp] = in_i;
	st->delay_q[st->wp] = in_q;
	st->wp++;
	if (st->wp >= st->buf_size) {
		memmove(st->delay_i, st->delay_i + st->num_taps,
			st->num_taps * sizeof(double));
		memmove(st->delay_q, st->delay_q + st->num_taps,
			st->num_taps * sizeof(double));
		st->wp -= st->num_taps;
	}
	if (++st->counter >= st->decimation) {
		double sum_i = 0.0, sum_q = 0.0;
		int base = st->wp - 1;
		st->counter = 0;
		for (int j = 0; j < st->num_taps; j++)
			sum_i += st->coeffs[j] * st->delay_i[base - j];
		for (int j = 0; j < st->num_taps; j++)
			sum_q += st->coeffs[j] * st->delay_q[base - j];
		*out_i = sum_i;
		*out_q = sum_q;
		return 1;
	}
	return 0;
}

/* ---------------------------------------------------------------
 * Pre-processing: DC removal + noise blanker
 *
 * DC removal:  leaky-integrator 1-pole IIR high-pass filter
 *   y[n] = x[n] - dcEst[n]
 *   dcEst[n+1] = dcEst[n] + beta * y[n]
 *   where beta = 2*pi*1.0 / sampleRate  (~1 Hz corner)
 *
 * Noise blanker:  dual-threshold impulse blanker with EMA tracking
 *   of average |I+Q|^2.  Samples exceeding threshold*avg are blanked
 *   with a guard window (default 8 samples).
 *
 * Both operate on raw I/Q *before* the NCO frequency shift.
 *
 * Four dedicated variants — no flag branches in the hot path.
 * --------------------------------------------------------------- */

static void prep_off(struct rtlsdr_dsp *dsp, double *i, double *q)
{
	(void)dsp;
}

static void prep_dc(struct rtlsdr_dsp *dsp, double *i, double *q)
{
	double yi = *i - dsp->dc_est_i;
	double yq = *q - dsp->dc_est_q;
	dsp->dc_est_i += dsp->dc_beta * yi;
	dsp->dc_est_q += dsp->dc_beta * yq;
	*i = yi;
	*q = yq;
}

static void prep_nb(struct rtlsdr_dsp *dsp, double *i, double *q)
{
	double mag_sq, excess;
	mag_sq = *i * *i + *q * *q;
	dsp->nb_avg_mag_sq += dsp->nb_alpha *
			      (mag_sq - dsp->nb_avg_mag_sq);

	if (dsp->nb_blank_count > 0) {
		*i = 0; *q = 0;
		dsp->nb_blank_count--;
	} else if (dsp->nb_avg_mag_sq > 0) {
		if (mag_sq > dsp->nb_avg_mag_sq * dsp->nb_threshold_sq) {
			*i = 0; *q = 0;
			dsp->nb_blank_count = dsp->nb_guard;
		} else if (mag_sq > dsp->nb_avg_mag_sq *
				   dsp->nb_threshold_low_sq) {
			excess = (mag_sq - dsp->nb_avg_mag_sq *
			  dsp->nb_threshold_low_sq) /
			 (dsp->nb_avg_mag_sq *
			  (dsp->nb_threshold_sq -
			   dsp->nb_threshold_low_sq));
			if (excess > 0.5) {
				*i = 0; *q = 0;
				dsp->nb_blank_count = dsp->nb_guard;
			}
		}
	}
}

static void prep_both(struct rtlsdr_dsp *dsp, double *i, double *q)
{
	double yi, yq, mag_sq, excess;

	yi = *i - dsp->dc_est_i;
	yq = *q - dsp->dc_est_q;
	dsp->dc_est_i += dsp->dc_beta * yi;
	dsp->dc_est_q += dsp->dc_beta * yq;
	*i = yi;
	*q = yq;

	mag_sq = *i * *i + *q * *q;
	dsp->nb_avg_mag_sq += dsp->nb_alpha *
			      (mag_sq - dsp->nb_avg_mag_sq);

	if (dsp->nb_blank_count > 0) {
		*i = 0; *q = 0;
		dsp->nb_blank_count--;
	} else if (dsp->nb_avg_mag_sq > 0) {
		if (mag_sq > dsp->nb_avg_mag_sq * dsp->nb_threshold_sq) {
			*i = 0; *q = 0;
			dsp->nb_blank_count = dsp->nb_guard;
		} else if (mag_sq > dsp->nb_avg_mag_sq *
				   dsp->nb_threshold_low_sq) {
			excess = (mag_sq - dsp->nb_avg_mag_sq *
				  dsp->nb_threshold_low_sq) /
				 (dsp->nb_avg_mag_sq *
				  (dsp->nb_threshold_sq -
				   dsp->nb_threshold_low_sq));
			if (excess > 0.5) {
				*i = 0; *q = 0;
				dsp->nb_blank_count = dsp->nb_guard;
			}
		}
	}
}

/* ---- 1-stage loops: tiers 1-3 (BW >= 300k) ---- */

static int process_t01(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	size_t in_idx = 0, out_idx = 0;
	double out_i, out_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &out_i, &out_q)) {
			out_i = fmin(fmax(out_i, -32768.0), 32767.0);
			out_q = fmin(fmax(out_q, -32768.0), 32767.0);
			output[out_idx++] = (int16_t)out_i;
			output[out_idx++] = (int16_t)out_q;
		}
	}

	*output_len = out_idx;
	return 0;
}

static int process_t02(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	size_t in_idx = 0, out_idx = 0;
	double out_i, out_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &out_i, &out_q)) {
			out_i = fmin(fmax(out_i, -32768.0), 32767.0);
			out_q = fmin(fmax(out_q, -32768.0), 32767.0);
			output[out_idx++] = (int16_t)out_i;
			output[out_idx++] = (int16_t)out_q;
		}
	}

	*output_len = out_idx;
	return 0;
}

static int process_t03(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	size_t in_idx = 0, out_idx = 0;
	double out_i, out_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &out_i, &out_q)) {
			out_i = fmin(fmax(out_i, -32768.0), 32767.0);
			out_q = fmin(fmax(out_q, -32768.0), 32767.0);
			output[out_idx++] = (int16_t)out_i;
			output[out_idx++] = (int16_t)out_q;
		}
	}

	*output_len = out_idx;
	return 0;
}

/* ---- 2-stage loops: tiers 4-5 (150k ≤ BW < 300k and 75k ≤ BW < 150k) ---- */

static int process_t04(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				s2o_i = fmin(fmax(s2o_i, -32768.0), 32767.0);
				s2o_q = fmin(fmax(s2o_q, -32768.0), 32767.0);
				output[out_idx++] = (int16_t)s2o_i;
				output[out_idx++] = (int16_t)s2o_q;
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

static int process_t05(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				s2o_i = fmin(fmax(s2o_i, -32768.0), 32767.0);
				s2o_q = fmin(fmax(s2o_q, -32768.0), 32767.0);
				output[out_idx++] = (int16_t)s2o_i;
				output[out_idx++] = (int16_t)s2o_q;
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

/* ---- 3-stage loops: tiers 6-7 (18k ≤ BW < 75k) ---- */

static int process_t06(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	struct dsp_stage *s3 = &dsp->stages[2];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q, s3o_i, s3o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				if (stage_run(s3, s2o_i, s2o_q, &s3o_i, &s3o_q)) {
					s3o_i = fmin(fmax(s3o_i, -32768.0), 32767.0);
					s3o_q = fmin(fmax(s3o_q, -32768.0), 32767.0);
					output[out_idx++] = (int16_t)s3o_i;
					output[out_idx++] = (int16_t)s3o_q;
				}
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

static int process_t07(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	struct dsp_stage *s3 = &dsp->stages[2];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q, s3o_i, s3o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				if (stage_run(s3, s2o_i, s2o_q, &s3o_i, &s3o_q)) {
					s3o_i = fmin(fmax(s3o_i, -32768.0), 32767.0);
					s3o_q = fmin(fmax(s3o_q, -32768.0), 32767.0);
					output[out_idx++] = (int16_t)s3o_i;
					output[out_idx++] = (int16_t)s3o_q;
				}
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

/* ---- 4-stage loops: tiers 8-9 (4k ≤ BW < 18k) ---- */

static int process_t08(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	struct dsp_stage *s3 = &dsp->stages[2];
	struct dsp_stage *s4 = &dsp->stages[3];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q, s3o_i, s3o_q, s4o_i, s4o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				if (stage_run(s3, s2o_i, s2o_q, &s3o_i, &s3o_q)) {
					if (stage_run(s4, s3o_i, s3o_q, &s4o_i, &s4o_q)) {
		s4o_i = fmin(fmax(s4o_i, -32768.0), 32767.0);
					s4o_q = fmin(fmax(s4o_q, -32768.0), 32767.0);
						output[out_idx++] = (int16_t)s4o_i;
						output[out_idx++] = (int16_t)s4o_q;
					}
				}
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

static int process_t09(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	struct dsp_stage *s3 = &dsp->stages[2];
	struct dsp_stage *s4 = &dsp->stages[3];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q, s3o_i, s3o_q, s4o_i, s4o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				if (stage_run(s3, s2o_i, s2o_q, &s3o_i, &s3o_q)) {
					if (stage_run(s4, s3o_i, s3o_q, &s4o_i, &s4o_q)) {
		s4o_i = fmin(fmax(s4o_i, -32768.0), 32767.0);
					s4o_q = fmin(fmax(s4o_q, -32768.0), 32767.0);
						output[out_idx++] = (int16_t)s4o_i;
						output[out_idx++] = (int16_t)s4o_q;
					}
				}
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

/* ---- 5-stage loop: tier 10 (BW < 4k) ---- */

static int process_t10(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	struct dsp_stage *s1 = &dsp->stages[0];
	struct dsp_stage *s2 = &dsp->stages[1];
	struct dsp_stage *s3 = &dsp->stages[2];
	struct dsp_stage *s4 = &dsp->stages[3];
	struct dsp_stage *s5 = &dsp->stages[4];
	size_t in_idx = 0, out_idx = 0;
	double s1o_i, s1o_q, s2o_i, s2o_q, s3o_i, s3o_q, s4o_i, s4o_q, s5o_i, s5o_q;

	while (in_idx + 1 < input_len) {
		double sin_ph, cos_ph;
		double raw_i, raw_q, mix_i, mix_q;
		raw_i = (double)input[in_idx];
		raw_q = (double)input[in_idx + 1];
		dsp->prep(dsp, &raw_i, &raw_q);
		nco_sincos_u32(dsp->nco_phase, &sin_ph, &cos_ph);
		mix_i = raw_i * cos_ph + raw_q * sin_ph;
		mix_q = raw_q * cos_ph - raw_i * sin_ph;
		in_idx += 2;

		dsp->nco_phase += dsp->nco_phase_inc;

		if (stage_run(s1, mix_i, mix_q, &s1o_i, &s1o_q)) {
			if (stage_run(s2, s1o_i, s1o_q, &s2o_i, &s2o_q)) {
				if (stage_run(s3, s2o_i, s2o_q, &s3o_i, &s3o_q)) {
					if (stage_run(s4, s3o_i, s3o_q, &s4o_i, &s4o_q)) {
						if (stage_run(s5, s4o_i, s4o_q, &s5o_i, &s5o_q)) {
		s5o_i = fmin(fmax(s5o_i, -32768.0), 32767.0);
						s5o_q = fmin(fmax(s5o_q, -32768.0), 32767.0);
							output[out_idx++] = (int16_t)s5o_i;
							output[out_idx++] = (int16_t)s5o_q;
						}
					}
				}
			}
		}
	}

	*output_len = out_idx;
	return 0;
}

/* ---- Stage creation helper ---- */

static int stage_init(struct dsp_stage *st, int decimation,
		      int num_taps, double cutoff)
{
	int buf_size = num_taps * 64;

	st->decimation = decimation;
	st->num_taps   = num_taps;
	st->buf_size   = buf_size;
	st->counter    = 0;
	st->wp         = num_taps;

	st->coeffs  = (double *)calloc(num_taps, sizeof(double));
	st->delay_i = (double *)calloc(buf_size, sizeof(double));
	st->delay_q = (double *)calloc(buf_size, sizeof(double));
	if (!st->coeffs || !st->delay_i || !st->delay_q)
		return -1;

	design_lowpass(st->coeffs, num_taps, cutoff);
	return 0;
}

/* ---- rtlsdr_dsp_create ---- */

struct rtlsdr_dsp *rtlsdr_dsp_create(uint64_t input_rate,
				     uint64_t output_rate,
				     uint64_t bandwidth,
				     uint64_t freq_offset)
{
	struct rtlsdr_dsp *dsp;
	int R_total;
	int target_stages;
	int stages_r[MAX_STAGES];
	int actual_stages;

	if (input_rate == 0 || output_rate == 0 || output_rate > input_rate)
		return NULL;

	dsp = (struct rtlsdr_dsp *)calloc(1, sizeof(*dsp));
	if (!dsp)
		return NULL;

	nco_init();

	dsp->input_rate  = input_rate;
	dsp->output_rate = output_rate;
	dsp->bandwidth   = bandwidth;
	dsp->freq_offset = freq_offset;

	dsp->nco_phase_inc = (uint32_t)((double)freq_offset * 4294967296.0 / (double)input_rate);
	dsp->nco_phase = 0;
	dsp->prep = prep_off;

	R_total = (int)(input_rate / output_rate);
	if (R_total < 1) R_total = 1;

	target_stages = 1;
	if (R_total >= 2) {
		if (bandwidth >= 1200000)      target_stages = 1;
		else if (bandwidth >= 600000)  target_stages = 1;
		else if (bandwidth >= 300000)  target_stages = 1;
		else if (bandwidth >= 150000)  target_stages = 2;
		else if (bandwidth >= 75000)   target_stages = 2;
		else if (bandwidth >= 37000)   target_stages = 3;
		else if (bandwidth >= 18000)   target_stages = 3;
		else if (bandwidth >= 9000)    target_stages = 4;
		else if (bandwidth >= 4000)    target_stages = 4;
		else                           target_stages = 5;
	}

	/* Factor R_total across target_stages */
	{
		int r = R_total;
		int n = 0;

		for (int i = 0; i < target_stages - 1 && r > 1 && n < MAX_STAGES - 1; i++) {
			int f;
			for (f = 8; f >= 2; f--) {
				if (r % f == 0) {
					stages_r[n++] = f;
					r /= f;
					break;
				}
			}
			if (f < 2) {
				stages_r[n++] = 8;
				r = (r + 7) / 8;
			}
		}

		if (r >= 1) stages_r[n++] = r;
		actual_stages = n;
	}

	dsp->num_stages = actual_stages;

	/* Initialize each stage */
	for (int i = 0; i < actual_stages; i++) {
		struct dsp_stage *st = &dsp->stages[i];
		int R_stage = stages_r[i];
		int is_last = (i == actual_stages - 1);

		/* Compute input rate for this stage */
		uint64_t stage_input_rate = input_rate;
		for (int j = 0; j < i; j++)
			stage_input_rate /= stages_r[j];

		if (is_last && bandwidth > 0 && bandwidth < output_rate) {
			/* Channel-selection filter */
			int tap_target;
			double trans_norm, cutoff;

			tap_target = (int)(30.0 * (double)stage_input_rate /
					   (double)bandwidth + 0.5);
			if (tap_target < 64) tap_target = 64;
			if (tap_target > MAX_TAPS) tap_target = MAX_TAPS;

			trans_norm = 5.5 / (double)tap_target;
			cutoff = (double)bandwidth * 0.5 /
				 (double)stage_input_rate - trans_norm;
			if (cutoff <= 0.0)
				cutoff = (double)bandwidth * 0.25 /
					 (double)stage_input_rate;

			if (stage_init(st, R_stage, tap_target, cutoff) < 0)
				goto fail;
		} else {
			/* Anti-alias for intermediate stage or wideband */
			double cutoff;
			int num_taps;

			if (R_stage <= 1) {
				/* No decimation, passthrough */
				num_taps = 1;
				cutoff = 0.5;
				st->coeffs = (double *)calloc(1, sizeof(double));
				st->delay_i = (double *)calloc(64, sizeof(double));
				st->delay_q = (double *)calloc(64, sizeof(double));
				if (!st->coeffs || !st->delay_i || !st->delay_q)
					goto fail;
				st->coeffs[0] = 1.0;
				st->num_taps = 1;
				st->decimation = 1;
				st->buf_size = 64;
				st->counter = 0;
				st->wp = 1;
			} else {
				num_taps = 64;
				cutoff = 0.45 / (double)R_stage;
				if (stage_init(st, R_stage, num_taps, cutoff) < 0)
					goto fail;
			}
		}
	}

	/* Pick process function */
	if (target_stages == 1) {
		if (bandwidth >= 1200000)      dsp->process_fn = process_t01;
		else if (bandwidth >= 600000)  dsp->process_fn = process_t02;
		else                           dsp->process_fn = process_t03;
	} else if (target_stages == 2) {
		if (bandwidth >= 150000)       dsp->process_fn = process_t04;
		else                           dsp->process_fn = process_t05;
	} else if (target_stages == 3) {
		if (bandwidth >= 37000)        dsp->process_fn = process_t06;
		else                           dsp->process_fn = process_t07;
	} else if (target_stages == 4) {
		if (bandwidth >= 9000)         dsp->process_fn = process_t08;
		else                           dsp->process_fn = process_t09;
	} else {
		                               dsp->process_fn = process_t10;
	}

	return dsp;

fail:
	for (int i = 0; i < MAX_STAGES; i++) {
		free(dsp->stages[i].coeffs);
		free(dsp->stages[i].delay_i);
		free(dsp->stages[i].delay_q);
	}
	free(dsp);
	return NULL;
}

void rtlsdr_dsp_destroy(struct rtlsdr_dsp *dsp)
{
	if (dsp) {
		for (int i = 0; i < MAX_STAGES; i++) {
			free(dsp->stages[i].coeffs);
			free(dsp->stages[i].delay_i);
			free(dsp->stages[i].delay_q);
		}
		free(dsp);
	}
}

int rtlsdr_dsp_process(struct rtlsdr_dsp *dsp,
		       const int16_t *input, size_t input_len,
		       int16_t *output, size_t *output_len)
{
	if (!dsp || !input || !output || !output_len)
		return -1;

	return dsp->process_fn(dsp, input, input_len, output, output_len);
}

void rtlsdr_dsp_reset(struct rtlsdr_dsp *dsp)
{
	if (!dsp)
		return;

	dsp->nco_phase = 0;
	dsp->dc_est_i = 0;
	dsp->dc_est_q = 0;
	dsp->nb_avg_mag_sq = 0;
	dsp->nb_blank_count = 0;

	for (int i = 0; i < dsp->num_stages; i++) {
		struct dsp_stage *st = &dsp->stages[i];
		memset(st->delay_i, 0, st->buf_size * sizeof(double));
		memset(st->delay_q, 0, st->buf_size * sizeof(double));
		st->wp = st->num_taps;
		st->counter = 0;
	}
}

static void prep_select(struct rtlsdr_dsp *dsp)
{
	if (dsp->dc_remove && dsp->noise_blanker)
		dsp->prep = prep_both;
	else if (dsp->dc_remove)
		dsp->prep = prep_dc;
	else if (dsp->noise_blanker)
		dsp->prep = prep_nb;
	else
		dsp->prep = prep_off;
}

void rtlsdr_dsp_set_dc_remove(struct rtlsdr_dsp *dsp, int enabled)
{
	if (!dsp)
		return;
	dsp->dc_remove = !!enabled;
	if (dsp->dc_remove && dsp->input_rate > 0)
		dsp->dc_beta = 2.0 * M_PI * 1.0 /
			       (double)dsp->input_rate;
	dsp->dc_est_i = 0;
	dsp->dc_est_q = 0;
	prep_select(dsp);
}

void rtlsdr_dsp_set_noise_blanker(struct rtlsdr_dsp *dsp, int enabled,
				  float threshold)
{
	float low;
	if (!dsp)
		return;
	dsp->noise_blanker = !!enabled;
	if (threshold <= 0.0f)
		threshold = 10.0f;
	dsp->nb_threshold_sq = (double)threshold * (double)threshold;
	low = threshold * 0.4f;
	if (low < 3.0f) low = 3.0f;
	dsp->nb_threshold_low_sq = (double)low * (double)low;
	dsp->nb_alpha = 0.01;
	dsp->nb_guard = 8;
	dsp->nb_avg_mag_sq = 0;
	dsp->nb_blank_count = 0;
	prep_select(dsp);
}
