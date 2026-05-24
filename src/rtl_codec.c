#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <zlib.h>

#include "rtl_codec.h"

static const int ima_step_table[89] = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
	34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130,
	143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
	449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282,
	1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
	3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
	9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
	22385, 24623, 27086, 29794, 32767
};

static const int ima_index_table[16] = {
	-1, -1, -1, -1, 2, 4, 6, 8,
	-1, -1, -1, -1, 2, 4, 6, 8
};

static int clamp_int16(int v)
{
	if (v > 32767) return 32767;
	if (v < -32768) return -32768;
	return v;
}

static int clamp_index(int v)
{
	if (v > 88) return 88;
	if (v < 0) return 0;
	return v;
}

static int adpcm_encode_nibble(int sample, int *predicted, int *idx)
{
	int delta = sample - *predicted;
	int sign = 0;
	int nibble = 0;
	int step, diff;

	if (delta < 0) {
		sign = 8;
		delta = -delta;
	}

	step = ima_step_table[*idx];

	if (delta >= step) {
		nibble |= 4;
		delta -= step;
	}
	if (delta >= (step >> 1)) {
		nibble |= 2;
		delta -= (step >> 1);
	}
	if (delta >= (step >> 2))
		nibble |= 1;

	diff = step >> 3;
	if (nibble & 1) diff += step >> 2;
	if (nibble & 2) diff += step >> 1;
	if (nibble & 4) diff += step;
	if (sign) diff = -diff;

	*predicted = clamp_int16(*predicted + diff);
	*idx = clamp_index(*idx + ima_index_table[nibble]);

	return nibble | sign;
}

int rtlsdr_codec_adpcm_fft(const float *db, int bins,
			    unsigned char *out, size_t out_cap,
			    int16_t *min_db, int16_t *max_db)
{
	int total = bins + RTLSTREAM_ADPCM_WARMUP;
	int nibble_bytes = (total + 1) / 2;
	int i, predicted, idx;
	float fmin, fmax;
	int need = 4 + nibble_bytes;
	unsigned char *nibbles;
	int16_t *samples;

	if (need > (int)out_cap)
		return -1;

	fmin = fmax = db[0];
	for (i = 1; i < bins; i++) {
		if (db[i] < fmin) fmin = db[i];
		if (db[i] > fmax) fmax = db[i];
	}
	*min_db = (int16_t)(fmin * 100.0f);
	*max_db = (int16_t)(fmax * 100.0f);

	out[0] = (unsigned char)(*min_db >> 8);
	out[1] = (unsigned char)(*min_db);
	out[2] = (unsigned char)(*max_db >> 8);
	out[3] = (unsigned char)(*max_db);

	nibbles = out + 4;

	samples = (int16_t *)malloc(total * sizeof(int16_t));
	if (!samples)
		return -1;

	{
		int16_t first = (int16_t)(db[0] * 100.0f + 0.5f);
		for (i = 0; i < RTLSTREAM_ADPCM_WARMUP; i++)
			samples[i] = first;
		for (i = 0; i < bins; i++)
			samples[RTLSTREAM_ADPCM_WARMUP + i] =
				(int16_t)(db[i] * 100.0f + 0.5f);
	}

	predicted = 0;
	idx = 0;

	for (i = 0; i < total; i++) {
		int nibble = adpcm_encode_nibble(samples[i], &predicted, &idx);
		if (i & 1)
			nibbles[i >> 1] |= (unsigned char)(nibble << 4);
		else
			nibbles[i >> 1] = (unsigned char)(nibble);
	}

	free(samples);
	return need;
}

static void quantize(const float *db, int bins,
		     uint8_t *out, float fmin, float fmax)
{
	float range = fmax - fmin;
	int i;

	if (range < 1e-10f) {
		memset(out, 0, bins);
		return;
	}

	for (i = 0; i < bins; i++) {
		float v = (db[i] - fmin) / range * 255.0f + 0.5f;
		if (v < 0.0f) v = 0.0f;
		if (v > 255.0f) v = 255.0f;
		out[i] = (uint8_t)v;
	}
}

static void delta_encode(uint8_t *data, int len)
{
	int i;
	for (i = len - 1; i > 0; i--)
		data[i] = data[i] - data[i - 1];
}

int rtlsdr_codec_deflate_fft(const float *db, int bins,
			      unsigned char *out, size_t out_cap,
			      int16_t *min_db, int16_t *max_db,
			      int fixed_huffman)
{
	uint8_t *quant;
	int quant_size;
	z_stream strm;
	int ret;
	float fmin, fmax;
	int i;
	int need;

	fmin = fmax = db[0];
	for (i = 1; i < bins; i++) {
		if (db[i] < fmin) fmin = db[i];
		if (db[i] > fmax) fmax = db[i];
	}
	*min_db = (int16_t)(fmin * 100.0f);
	*max_db = (int16_t)(fmax * 100.0f);

	if (out_cap < 8)
		return -1;

	out[0] = (unsigned char)(*min_db >> 8);
	out[1] = (unsigned char)(*min_db);
	out[2] = (unsigned char)(*max_db >> 8);
	out[3] = (unsigned char)(*max_db);
	out[4] = (unsigned char)(bins >> 24);
	out[5] = (unsigned char)(bins >> 16);
	out[6] = (unsigned char)(bins >> 8);
	out[7] = (unsigned char)(bins);

	quant = (uint8_t *)malloc(bins);
	if (!quant)
		return -1;

	quantize(db, bins, quant, fmin, fmax);
	delta_encode(quant, bins);

	memset(&strm, 0, sizeof(strm));
	ret = deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
			    -15, 8, fixed_huffman ? Z_FIXED : Z_DEFAULT_STRATEGY);
	if (ret != Z_OK) {
		free(quant);
		return -1;
	}

	strm.next_in = quant;
	strm.avail_in = bins;
	strm.next_out = out + 8;
	strm.avail_out = (unsigned int)(out_cap - 8);

	ret = deflate(&strm, Z_FINISH);
	if (ret == Z_STREAM_ERROR || ret == Z_BUF_ERROR) {
		deflateEnd(&strm);
		free(quant);
		return -1;
	}
	need = 8 + (int)strm.total_out;

	deflateEnd(&strm);
	free(quant);
	return need;
}
