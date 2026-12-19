/*
 * Minimal HTTP/JSON control server for rtl_tcp.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef RTL_TCP_HTTP_H
#define RTL_TCP_HTTP_H

#include <stddef.h>
#include <stdint.h>

struct rtl_tcp_settings {
	int device_index;          /* opened device index (-1 if unknown) */
	char serial[256];          /* USB serial string (empty if unavailable) */
	char listen_address[128];  /* configured listen address for IQ/HTTP ports */
	uint32_t frequency;        /* requested frequency, relative to upconverter */
	uint32_t actual_frequency; /* hardware center frequency = frequency + upconverter */
	uint32_t upconverter;      /* configured upconverter offset in Hz (0 = none) */
	uint32_t sample_rate;
	int gain;             /* tenths of a dB */
	int gain_mode;        /* 0 = auto, 1 = manual */
	int digital_agc;      /* RTL2832 digital AGC: 0 = off, 1 = on */
	int direct_sampling;  /* 0 = off, 1 = I input, 2 = Q input */
	int ppm;
	int bias_tee;         /* 0 = off, 1 = on */
	int clients;          /* currently connected IQ stream clients */
	int max_clients;      /* configured client limit */
	int control_port;     /* configured control + IQ port */
	int readonly_port;    /* configured read-only IQ port (0 = disabled) */
	int http_port;        /* configured HTTP API port (0 = disabled) */
};

struct rtl_tcp_http_ops {
	void *ctx;
	void (*get_settings)(void *ctx, struct rtl_tcp_settings *settings,
			     int *gains, int max_gains, int *gain_count,
			     int *tuner_type);
	int (*set_frequency)(void *ctx, uint32_t frequency);
	int (*set_sample_rate)(void *ctx, uint32_t sample_rate);
	int (*set_gain)(void *ctx, int gain);
	int (*set_gain_mode)(void *ctx, int manual);
	int (*set_digital_agc)(void *ctx, int on);
	int (*set_direct_sampling)(void *ctx, int mode);
	int (*set_ppm)(void *ctx, int ppm);
	int (*set_bias_tee)(void *ctx, int on);
	int (*set_upconverter)(void *ctx, uint32_t upconverter);
	int (*is_ready)(void *ctx);
};

struct rtl_tcp_http_server;

struct rtl_tcp_http_server *rtl_tcp_http_start(
	const char *addr, const char *port,
	const struct rtl_tcp_http_ops *ops,
	volatile int *exit_flag,
	char *errbuf, size_t errbuf_len);

struct rtl_tcp_http_server *rtl_tcp_http_start_unix(
	const char *path,
	const struct rtl_tcp_http_ops *ops,
	volatile int *exit_flag,
	char *errbuf, size_t errbuf_len);

void rtl_tcp_http_stop(struct rtl_tcp_http_server *server);

#endif
