#ifndef RTL_STREAM_PROTO_H
#define RTL_STREAM_PROTO_H

#include <stdint.h>

#define RTLSTREAM_MAGIC_REQ   0x52545352U  /* "RTSR" */
#define RTLSTREAM_MAGIC_IQ    0x52545349U  /* "RTSI" */
#define RTLSTREAM_MAGIC_FFT   0x52545346U  /* "RTSF" */
#define RTLSTREAM_MAGIC_EVT   0x52545345U  /* "RTSE" */

#define RTLSTREAM_MODE_IQ  0
#define RTLSTREAM_MODE_FFT 1

#define RTLSTREAM_CODEC_NONE          0
#define RTLSTREAM_CODEC_ADPCM         1
#define RTLSTREAM_CODEC_DEFLATE       2
#define RTLSTREAM_CODEC_DEFLATE_FIXED 3

#define RTLSTREAM_REQ_SIZE       30
#define RTLSTREAM_REQ_SIZE_EXT   32
#define RTLSTREAM_REQ_FLAG_DC_REMOVE     (1<<0)
#define RTLSTREAM_REQ_FLAG_NOISE_BLANKER (1<<1)
#define RTLSTREAM_IQ_HDR_SIZE    32
#define RTLSTREAM_FFT_HDR_SIZE   36
#define RTLSTREAM_EVT_HDR_SIZE    8
#define RTLSTREAM_EVT_FREQ_SIZE  16
#define RTLSTREAM_EVT_CODEC_SIZE  9

#define RTLSTREAM_EVT_FREQ_CHANGE 1
#define RTLSTREAM_EVT_STREAM_END  2
#define RTLSTREAM_EVT_CODEC_CHANGE 3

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

int rtlsdr_stream_encode_req(unsigned char *buf, const struct rtlsdr_stream_req *req);
int rtlsdr_stream_decode_req(struct rtlsdr_stream_req *req, const unsigned char *buf);

int rtlsdr_stream_encode_iq_hdr(unsigned char *buf, const struct rtlsdr_stream_iq_hdr *hdr);
int rtlsdr_stream_encode_fft_hdr(unsigned char *buf, const struct rtlsdr_stream_fft_hdr *hdr);

int rtlsdr_stream_encode_evt(unsigned char *buf, uint32_t type, uint64_t freq);
int rtlsdr_stream_encode_evt_codec(unsigned char *buf, uint8_t codec);
int rtlsdr_stream_decode_evt_codec(const unsigned char *buf, uint8_t *codec);

#endif
