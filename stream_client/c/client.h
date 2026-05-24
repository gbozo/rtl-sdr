#ifndef RTLSTREAM_CLIENT_H
#define RTLSTREAM_CLIENT_H

#include <stdint.h>

#define RTLSTREAM_MAGIC_REQ   0x52545352U
#define RTLSTREAM_MAGIC_IQ    0x52545349U
#define RTLSTREAM_MAGIC_FFT   0x52545346U
#define RTLSTREAM_MAGIC_EVT   0x52545345U

#define RTLSTREAM_MODE_IQ     0
#define RTLSTREAM_MODE_FFT    1

#define RTLSTREAM_CODEC_NONE          0
#define RTLSTREAM_CODEC_ADPCM         1
#define RTLSTREAM_CODEC_DEFLATE       2
#define RTLSTREAM_CODEC_DEFLATE_FIXED 3

#define RTLSTREAM_REQ_SIZE      30
#define RTLSTREAM_REQ_SIZE_EXT  32
#define RTLSTREAM_REQ_FLAG_DC_REMOVE     (1<<0)
#define RTLSTREAM_REQ_FLAG_NOISE_BLANKER (1<<1)
#define RTLSTREAM_IQ_HDR_SIZE   32
#define RTLSTREAM_FFT_HDR_SIZE  36

struct rtlsdr_stream_req {
	uint32_t magic;
	uint64_t freq;
	uint64_t rate;
	uint64_t bandwidth;
	uint8_t  mode;
	uint8_t  codec;
};

struct rtlsdr_stream_iq_hdr {
	uint32_t magic;
	uint64_t freq;
	uint64_t rate;
	uint64_t seq;
	uint32_t nsamples;
};

struct rtlsdr_stream_fft_hdr {
	uint32_t magic;
	uint64_t freq;
	uint64_t rate;
	uint64_t seq;
	uint32_t bins;
	uint32_t payload_len;
};

struct rtlsdr_stream_ctx;
typedef struct rtlsdr_stream_ctx rtlsdr_stream_ctx;

rtlsdr_stream_ctx *rtlsdr_stream_connect(const char *host, int port);
void rtlsdr_stream_close(rtlsdr_stream_ctx *ctx);

int rtlsdr_stream_request(rtlsdr_stream_ctx *ctx,
	uint64_t freq, uint64_t rate, uint64_t bandwidth,
	uint8_t mode, uint8_t codec);

int rtlsdr_stream_request_ext(rtlsdr_stream_ctx *ctx,
	uint64_t freq, uint64_t rate, uint64_t bandwidth,
	uint8_t mode, uint8_t codec,
	uint8_t dc_remove, uint8_t noise_blanker, uint8_t nb_threshold);

int rtlsdr_stream_read_iq(rtlsdr_stream_ctx *ctx,
	struct rtlsdr_stream_iq_hdr *hdr, int16_t *samples, int max_samples);

int rtlsdr_stream_read_fft(rtlsdr_stream_ctx *ctx,
	struct rtlsdr_stream_fft_hdr *hdr, float *power, int max_bins);

#endif
