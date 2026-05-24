#ifndef RTL_CODEC_H
#define RTL_CODEC_H

#include <stdint.h>
#include <stddef.h>

#define RTLSTREAM_CODEC_NONE          0
#define RTLSTREAM_CODEC_ADPCM         1
#define RTLSTREAM_CODEC_DEFLATE       2
#define RTLSTREAM_CODEC_DEFLATE_FIXED 3

#define RTLSTREAM_ADPCM_WARMUP 10

#define RTLSTREAM_CODEC_MAX_COMPRESSED(bins) \
	((bins) * 4 + 256)

int rtlsdr_codec_adpcm_fft(const float *db, int bins,
			    unsigned char *out, size_t out_cap,
			    int16_t *min_db, int16_t *max_db);

int rtlsdr_codec_deflate_fft(const float *db, int bins,
			      unsigned char *out, size_t out_cap,
			      int16_t *min_db, int16_t *max_db,
			      int fixed_huffman);

#endif
