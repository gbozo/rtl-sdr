/*
 * Minimal HTTP/JSON control server for rtl_tcp.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <pthread.h>

#include "rtl_tcp_http.h"
#include "rtl_tcp_http_page.h"

#ifdef _WIN32
typedef int socklen_t;
#define SOCKET_INVALID INVALID_SOCKET
#else
#define SOCKET int
#define closesocket close
#define SOCKET_INVALID (-1)
#endif

#define HTTP_MAX_REQUEST 16384
#define HTTP_MAX_BODY 8192
#define HTTP_MAX_GAINS 64
#define HTTP_MAX_SSE_CLIENTS 16
#define HTTP_MAX_WS_CLIENTS 16
#define HTTP_SSE_POLL_MS 50
#define HTTP_SSE_PING_SECS 15
#define HTTP_WS_PING_SECS 15
#define HTTP_WS_RX_MAX 8192

struct sse_client {
	SOCKET sock;
	time_t last_ping;
};

struct ws_client {
	SOCKET sock;
	time_t last_ping;
	unsigned char rx[HTTP_WS_RX_MAX];
	size_t rx_len;
};

struct rtl_tcp_http_server {
	SOCKET sock;
	pthread_t thread;
	struct rtl_tcp_http_ops ops;
	volatile int *exit_flag;
	volatile int stop;
	int thread_started;
	struct sse_client sse[HTTP_MAX_SSE_CLIENTS];
	int sse_count;
	struct ws_client ws[HTTP_MAX_WS_CLIENTS];
	int ws_count;
	char last_settings[4096];
	int have_last_settings;
	int is_unix;
	char unix_path[108];
};

struct json_value {
	int type; /* 0 string, 1 number, 2 bool, 3 null */
	long long number;
	int boolean;
	char string[128];
};

struct settings_patch {
	int any;
	int has_frequency;
	uint32_t frequency;
	int has_sample_rate;
	uint32_t sample_rate;
	int has_gain;
	int gain;
	int has_gain_mode;
	int gain_mode;
	int has_digital_agc;
	int digital_agc;
	int has_direct_sampling;
	int direct_sampling;
	int has_ppm;
	int ppm;
	int has_bias_tee;
	int bias_tee;
	int has_upconverter;
	uint32_t upconverter;
};

static const char *skip_ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	return p;
}

static int appendf(char *buf, size_t size, int *off, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*off < 0 || (size_t)*off >= size)
		return -1;
	va_start(ap, fmt);
	n = vsnprintf(buf + *off, size - (size_t)*off, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= size - (size_t)*off)
		return -1;
	*off += n;
	return 0;
}

static int appendf_json_string(char *buf, size_t size, int *off,
			       const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	if (appendf(buf, size, off, "\"") < 0)
		return -1;
	for (; *p; p++) {
		if (*p == '"' || *p == '\\') {
			if (appendf(buf, size, off, "\\%c", *p) < 0)
				return -1;
		} else if (*p < 0x20) {
			if (appendf(buf, size, off, "\\u%04x", *p) < 0)
				return -1;
		} else {
			if (appendf(buf, size, off, "%c", *p) < 0)
				return -1;
		}
	}
	return appendf(buf, size, off, "\"");
}

static int status_text(int status, const char **text)
{
	switch (status) {
	case 200: *text = "OK"; return 0;
	case 204: *text = "No Content"; return 0;
	case 400: *text = "Bad Request"; return 0;
	case 404: *text = "Not Found"; return 0;
	case 405: *text = "Method Not Allowed"; return 0;
	case 413: *text = "Payload Too Large"; return 0;
	case 500: *text = "Internal Server Error"; return 0;
	case 503: *text = "Service Unavailable"; return 0;
	default: *text = "Error"; return 0;
	}
}

static int send_all_response(SOCKET sock, const char *data, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		int n = send(sock, data + sent, (int)(len - sent), 0);
		if (n <= 0) {
#ifdef _WIN32
			if (WSAGetLastError() == WSAEWOULDBLOCK)
				continue;
#else
			if (errno == EINTR)
				continue;
#endif
			return -1;
		}
		sent += (size_t)n;
	}
	return 0;
}

static void send_response(SOCKET sock, int status, const char *content_type,
			  const char *body, size_t body_len)
{
	const char *reason = "OK";
	char header[1024];
	int n;

	status_text(status, &reason);
	n = snprintf(header, sizeof(header),
		"HTTP/1.1 %d %s\r\n"
		"Content-Type: %s\r\n"
		"Content-Length: %zu\r\n"
		"Connection: close\r\n"
		"Cache-Control: no-store\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"Access-Control-Allow-Methods: GET, POST, PUT, OPTIONS\r\n"
		"Access-Control-Allow-Headers: Content-Type\r\n"
		"\r\n",
		status, reason, content_type, body_len);
	if (n < 0)
		return;
	if ((size_t)n > sizeof(header))
		n = (int)sizeof(header);
	send_all_response(sock, header, (size_t)n);
	if (body && body_len)
		send_all_response(sock, body, body_len);
}

static void send_json(SOCKET sock, int status, const char *json)
{
	send_response(sock, status, "application/json", json, strlen(json));
}

static void format_error_json(char *buf, size_t bufsz, const char *message)
{
	int off = 0;
	int ok = appendf(buf, bufsz, &off, "{\"ok\":false,\"error\":\"");
	const char *p = message;

	if (ok == 0) {
		for (; *p && off < (int)bufsz - 4; p++) {
			if (*p == '"' || *p == '\\')
				buf[off++] = '\\';
			if (*p >= 32)
				buf[off++] = *p;
		}
		buf[off] = '\0';
	}
	if (appendf(buf, bufsz, &off, "\"}\n") < 0)
		snprintf(buf, bufsz, "{\"ok\":false}\n");
}

static void json_error(SOCKET sock, int status, const char *message)
{
	char buf[512];

	format_error_json(buf, sizeof(buf), message);
	send_json(sock, status, buf);
}

static int build_settings_json(const struct rtl_tcp_http_ops *ops,
			       char *buf, size_t bufsz)
{
	struct rtl_tcp_settings s;
	int gains[HTTP_MAX_GAINS];
	int gain_count = 0;
	int tuner_type = 0;
	int off = 0;
	int i;

	memset(&s, 0, sizeof(s));
	memset(gains, 0, sizeof(gains));
	ops->get_settings(ops->ctx, &s, gains, HTTP_MAX_GAINS, &gain_count,
			  &tuner_type);
	if (gain_count < 0)
		gain_count = 0;
	if (gain_count > HTTP_MAX_GAINS)
		gain_count = HTTP_MAX_GAINS;

	if (appendf(buf, bufsz, &off,
		    "{\"ok\":true,\"device_index\":%d,\"serial\":",
		    s.device_index) < 0 ||
	    appendf_json_string(buf, bufsz, &off, s.serial) < 0 ||
	    appendf(buf, bufsz, &off, ",\"listen_address\":") < 0 ||
	    appendf_json_string(buf, bufsz, &off, s.listen_address) < 0 ||
	    appendf(buf, bufsz, &off,
		    ",\"frequency\":%u,\"actual_frequency\":%u,"
		    "\"upconverter\":%u,\"sample_rate\":%u,"
		    "\"gain\":%d,\"gain_mode\":\"%s\","
		    "\"digital_agc\":%s,"
		    "\"direct_sampling\":%d,\"ppm\":%d,"
		    "\"bias_tee\":%s,\"clients\":%d,\"max_clients\":%d,"
		    "\"control_port\":%d,\"readonly_port\":%d,\"http_port\":%d,"
		    "\"tuner_type\":%d,\"gains\":[",
		    (unsigned int)s.frequency,
		    (unsigned int)s.actual_frequency,
		    (unsigned int)s.upconverter,
		    (unsigned int)s.sample_rate,
		    s.gain, s.gain_mode ? "manual" : "auto",
		    s.digital_agc ? "true" : "false",
		    s.direct_sampling, s.ppm,
		    s.bias_tee ? "true" : "false",
		    s.clients, s.max_clients,
		    s.control_port, s.readonly_port, s.http_port,
		    tuner_type) < 0)
		return -1;
	for (i = 0; i < gain_count; i++) {
		if (appendf(buf, bufsz, &off, "%s%d", i ? "," : "", gains[i]) < 0)
			return -1;
	}
	if (appendf(buf, bufsz, &off, "]}\n") < 0)
		return -1;
	return 0;
}

static int build_field_json(const struct rtl_tcp_http_ops *ops,
			    const char *field, char *buf, size_t bufsz)
{
	struct rtl_tcp_settings s;
	int gains[HTTP_MAX_GAINS];
	int gain_count = 0;
	int tuner_type = 0;
	int off = 0;
	int i;

	memset(&s, 0, sizeof(s));
	memset(gains, 0, sizeof(gains));
	ops->get_settings(ops->ctx, &s, gains, HTTP_MAX_GAINS, &gain_count,
			  &tuner_type);
	if (gain_count < 0)
		gain_count = 0;
	if (gain_count > HTTP_MAX_GAINS)
		gain_count = HTTP_MAX_GAINS;

	if (strcmp(field, "device_index") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"device_index\":%d}\n",
			       s.device_index);
	if (strcmp(field, "serial") == 0) {
		if (appendf(buf, bufsz, &off,
			    "{\"ok\":true,\"serial\":") < 0 ||
		    appendf_json_string(buf, bufsz, &off, s.serial) < 0 ||
		    appendf(buf, bufsz, &off, "}\n") < 0)
			return -1;
		return 0;
	}
	if (strcmp(field, "listen_address") == 0) {
		if (appendf(buf, bufsz, &off,
			    "{\"ok\":true,\"listen_address\":") < 0 ||
		    appendf_json_string(buf, bufsz, &off, s.listen_address) < 0 ||
		    appendf(buf, bufsz, &off, "}\n") < 0)
			return -1;
		return 0;
	}
	if (strcmp(field, "frequency") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"frequency\":%u}\n",
			       (unsigned int)s.frequency);
	if (strcmp(field, "actual_frequency") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"actual_frequency\":%u}\n",
			       (unsigned int)s.actual_frequency);
	if (strcmp(field, "upconverter") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"upconverter\":%u}\n",
			       (unsigned int)s.upconverter);
	if (strcmp(field, "sample_rate") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"sample_rate\":%u}\n",
			       (unsigned int)s.sample_rate);
	if (strcmp(field, "gain") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"gain\":%d,\"gain_mode\":\"%s\"}\n",
			       s.gain, s.gain_mode ? "manual" : "auto");
	if (strcmp(field, "gain_mode") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"gain_mode\":\"%s\"}\n",
			       s.gain_mode ? "manual" : "auto");
	if (strcmp(field, "digital_agc") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"digital_agc\":%s}\n",
			       s.digital_agc ? "true" : "false");
	if (strcmp(field, "direct_sampling") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"direct_sampling\":%d}\n",
			       s.direct_sampling);
	if (strcmp(field, "ppm") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"ppm\":%d}\n", s.ppm);
	if (strcmp(field, "bias_tee") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"bias_tee\":%s}\n",
			       s.bias_tee ? "true" : "false");
	if (strcmp(field, "clients") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"clients\":%d,\"max_clients\":%d}\n",
			       s.clients, s.max_clients);
	if (strcmp(field, "max_clients") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"max_clients\":%d}\n",
			       s.max_clients);
	if (strcmp(field, "ports") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"control_port\":%d,"
			       "\"readonly_port\":%d,\"http_port\":%d}\n",
			       s.control_port, s.readonly_port, s.http_port);
	if (strcmp(field, "control_port") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"control_port\":%d}\n",
			       s.control_port);
	if (strcmp(field, "readonly_port") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"readonly_port\":%d}\n",
			       s.readonly_port);
	if (strcmp(field, "http_port") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"http_port\":%d}\n",
			       s.http_port);
	if (strcmp(field, "tuner_type") == 0)
		return appendf(buf, bufsz, &off,
			       "{\"ok\":true,\"tuner_type\":%d}\n", tuner_type);
	if (strcmp(field, "gains") == 0) {
		if (appendf(buf, bufsz, &off,
			    "{\"ok\":true,\"gains\":[") < 0)
			return -1;
		for (i = 0; i < gain_count; i++) {
			if (appendf(buf, bufsz, &off, "%s%d",
				    i ? "," : "", gains[i]) < 0)
				return -1;
		}
		return appendf(buf, bufsz, &off, "]}\n");
	}
	return -1;
}

static int is_known_field(const char *key)
{
	return strcmp(key, "frequency") == 0 ||
	       strcmp(key, "sample_rate") == 0 ||
	       strcmp(key, "gain") == 0 ||
	       strcmp(key, "gain_mode") == 0 ||
	       strcmp(key, "digital_agc") == 0 ||
	       strcmp(key, "direct_sampling") == 0 ||
	       strcmp(key, "ppm") == 0 ||
	       strcmp(key, "upconverter") == 0 ||
	       strcmp(key, "bias_tee") == 0;
}

static int parse_json_string(const char **pp, char *out, size_t outsz)
{
	const char *p = *pp;
	size_t n = 0;

	if (*p != '"')
		return -1;
	p++;
	while (*p) {
		unsigned char c = (unsigned char)*p++;
		if (c == '"') {
			if (out && outsz)
				out[n < outsz ? n : outsz - 1] = '\0';
			*pp = p;
			return 0;
		}
		if (c == '\\') {
			c = (unsigned char)*p++;
			if (!c)
				return -1;
			switch (c) {
			case '"': case '\\': case '/': break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'n': c = '\n'; break;
			case 'r': c = '\r'; break;
			case 't': c = '\t'; break;
			default: return -1;
			}
		} else if (c < 32) {
			return -1;
		}
		if (out && n < outsz - 1)
			out[n] = (char)c;
		n++;
	}
	return -1;
}

static int parse_json_value(const char **pp, struct json_value *v)
{
	const char *p = skip_ws(*pp);
	char *end = NULL;
	long long num;

	memset(v, 0, sizeof(*v));
	if (*p == '"') {
		v->type = 0;
		if (parse_json_string(&p, v->string, sizeof(v->string)) < 0)
			return -1;
	} else if (strncmp(p, "true", 4) == 0 &&
		   (p[4] == '\0' || strchr(" \t\r\n,}", p[4]))) {
		v->type = 2;
		v->boolean = 1;
		p += 4;
	} else if (strncmp(p, "false", 5) == 0 &&
		   (p[5] == '\0' || strchr(" \t\r\n,}", p[5]))) {
		v->type = 2;
		v->boolean = 0;
		p += 5;
	} else if (strncmp(p, "null", 4) == 0 &&
		   (p[4] == '\0' || strchr(" \t\r\n,}", p[4]))) {
		v->type = 3;
		p += 4;
	} else if (*p == '-' || (*p >= '0' && *p <= '9')) {
		errno = 0;
		num = strtoll(p, &end, 10);
		if (end == p || errno == ERANGE)
			return -1;
		if (*end == '.' || *end == 'e' || *end == 'E')
			return -1;
		v->type = 1;
		v->number = num;
		p = end;
	} else {
		return -1;
	}
	*pp = p;
	return 0;
}

static int patch_field(const char *key, const struct json_value *v,
		       struct settings_patch *patch, char *err, size_t errlen)
{
	if (strcmp(key, "frequency") == 0) {
		if (v->type != 1 || v->number < 0 ||
		    (unsigned long long)v->number > UINT32_MAX) {
			snprintf(err, errlen, "frequency must be an unsigned 32-bit integer");
			return -1;
		}
		patch->frequency = (uint32_t)v->number;
		patch->has_frequency = 1;
	} else if (strcmp(key, "sample_rate") == 0) {
		if (v->type != 1 || v->number <= 0 ||
		    (unsigned long long)v->number > UINT32_MAX) {
			snprintf(err, errlen, "sample_rate must be a positive 32-bit integer");
			return -1;
		}
		patch->sample_rate = (uint32_t)v->number;
		patch->has_sample_rate = 1;
	} else if (strcmp(key, "gain") == 0) {
		if (v->type != 1 || v->number < INT_MIN || v->number > INT_MAX) {
			snprintf(err, errlen, "gain must be an integer in tenths of dB");
			return -1;
		}
		patch->gain = (int)v->number;
		patch->has_gain = 1;
	} else if (strcmp(key, "gain_mode") == 0) {
		if (v->type == 0) {
			if (strcmp(v->string, "auto") == 0)
				patch->gain_mode = 0;
			else if (strcmp(v->string, "manual") == 0)
				patch->gain_mode = 1;
			else {
				snprintf(err, errlen, "gain_mode must be auto or manual");
				return -1;
			}
		} else if (v->type == 1 && (v->number == 0 || v->number == 1)) {
			patch->gain_mode = (int)v->number;
		} else if (v->type == 2) {
			patch->gain_mode = v->boolean;
		} else {
			snprintf(err, errlen, "gain_mode must be auto/manual or 0/1");
			return -1;
		}
		patch->has_gain_mode = 1;
	} else if (strcmp(key, "digital_agc") == 0) {
		if (v->type == 2) {
			patch->digital_agc = v->boolean ? 1 : 0;
		} else if (v->type == 1 && (v->number == 0 || v->number == 1)) {
			patch->digital_agc = (int)v->number;
		} else if (v->type == 0 &&
			   (strcmp(v->string, "on") == 0 ||
			    strcmp(v->string, "true") == 0)) {
			patch->digital_agc = 1;
		} else if (v->type == 0 &&
			   (strcmp(v->string, "off") == 0 ||
			    strcmp(v->string, "false") == 0)) {
			patch->digital_agc = 0;
		} else {
			snprintf(err, errlen, "digital_agc must be true/false or 0/1");
			return -1;
		}
		patch->has_digital_agc = 1;
	} else if (strcmp(key, "direct_sampling") == 0) {
		if (v->type != 1 || v->number < 0 || v->number > 2) {
			snprintf(err, errlen, "direct_sampling must be 0, 1, or 2");
			return -1;
		}
		patch->direct_sampling = (int)v->number;
		patch->has_direct_sampling = 1;
	} else if (strcmp(key, "ppm") == 0) {
		if (v->type != 1 || v->number < INT_MIN || v->number > INT_MAX) {
			snprintf(err, errlen, "ppm must be an integer");
			return -1;
		}
		patch->ppm = (int)v->number;
		patch->has_ppm = 1;
	} else if (strcmp(key, "upconverter") == 0) {
		if (v->type != 1 || v->number < 0 ||
		    (unsigned long long)v->number > UINT32_MAX) {
			snprintf(err, errlen, "upconverter must be an unsigned 32-bit integer");
			return -1;
		}
		patch->upconverter = (uint32_t)v->number;
		patch->has_upconverter = 1;
	} else if (strcmp(key, "bias_tee") == 0) {
		if (v->type == 2) {
			patch->bias_tee = v->boolean ? 1 : 0;
		} else if (v->type == 1 && (v->number == 0 || v->number == 1)) {
			patch->bias_tee = (int)v->number;
		} else if (v->type == 0 &&
			   (strcmp(v->string, "on") == 0 ||
			    strcmp(v->string, "true") == 0)) {
			patch->bias_tee = 1;
		} else if (v->type == 0 &&
			   (strcmp(v->string, "off") == 0 ||
			    strcmp(v->string, "false") == 0)) {
			patch->bias_tee = 0;
		} else {
			snprintf(err, errlen, "bias_tee must be true/false or 0/1");
			return -1;
		}
		patch->has_bias_tee = 1;
	} else {
		snprintf(err, errlen, "unknown field: %s", key);
		return -1;
	}
	patch->any = 1;
	return 0;
}

static int parse_settings_patch(const char *json, const char *only_field,
				struct settings_patch *patch,
				char *err, size_t errlen)
{
	const char *p = skip_ws(json);
	char key[128];
	struct json_value v;

	memset(patch, 0, sizeof(*patch));
	if (*p != '{') {
		snprintf(err, errlen, "request body must be a JSON object");
		return -1;
	}
	p = skip_ws(p + 1);
	if (*p == '}') {
		p++;
		p = skip_ws(p);
		if (*p != '\0') {
			snprintf(err, errlen, "trailing data after JSON object");
			return -1;
		}
		if (only_field) {
			snprintf(err, errlen, "missing value for %.64s", only_field);
			return -1;
		}
		return 0;
	}

	while (*p) {
		if (parse_json_string(&p, key, sizeof(key)) < 0) {
			snprintf(err, errlen, "invalid JSON key");
			return -1;
		}
		p = skip_ws(p);
		if (*p != ':') {
			snprintf(err, errlen, "missing ':' after key");
			return -1;
		}
		p = skip_ws(p + 1);
		if (parse_json_value(&p, &v) < 0) {
			snprintf(err, errlen, "invalid JSON value for %s", key);
			return -1;
		}
		if (only_field && strcmp(key, "value") == 0)
			key[0] = '\0'; /* mapped below */
		if (only_field) {
			if (key[0] == '\0') {
				if (patch_field(only_field, &v, patch, err, errlen) < 0)
					return -1;
			} else if (strcmp(key, only_field) != 0) {
				snprintf(err, errlen, "unexpected field: %s", key);
				return -1;
			} else if (patch_field(key, &v, patch, err, errlen) < 0) {
				return -1;
			}
		} else if (patch_field(key, &v, patch, err, errlen) < 0) {
			return -1;
		}
		p = skip_ws(p);
		if (*p == ',') {
			p = skip_ws(p + 1);
			if (*p == '}')
				break;
			continue;
		}
		if (*p == '}')
			break;
		snprintf(err, errlen, "expected ',' or '}' in JSON object");
		return -1;
	}
	if (*p != '}') {
		snprintf(err, errlen, "unterminated JSON object");
		return -1;
	}
	p = skip_ws(p + 1);
	if (*p != '\0') {
		snprintf(err, errlen, "trailing data after JSON object");
		return -1;
	}
	if (only_field && !patch->any) {
		snprintf(err, errlen, "missing value for %.64s", only_field);
		return -1;
	}
	return 0;
}

static int apply_patch(const struct rtl_tcp_http_ops *ops,
		       const struct settings_patch *p, char *err, size_t errlen)
{
	int r;

	if (p->has_upconverter) {
		r = ops->set_upconverter(ops->ctx, p->upconverter);
		if (r < 0) {
			snprintf(err, errlen, "failed to set upconverter (%d)", r);
			return -1;
		}
	}
	if (p->has_direct_sampling) {
		r = ops->set_direct_sampling(ops->ctx, p->direct_sampling);
		if (r < 0) {
			snprintf(err, errlen, "failed to set direct_sampling (%d)", r);
			return -1;
		}
	}
	if (p->has_frequency) {
		r = ops->set_frequency(ops->ctx, p->frequency);
		if (r < 0) {
			snprintf(err, errlen, "failed to set frequency (%d)", r);
			return -1;
		}
	}
	if (p->has_sample_rate) {
		r = ops->set_sample_rate(ops->ctx, p->sample_rate);
		if (r < 0) {
			snprintf(err, errlen, "failed to set sample_rate (%d)", r);
			return -1;
		}
	}
	if (p->has_gain_mode) {
		r = ops->set_gain_mode(ops->ctx, p->gain_mode);
		if (r < 0) {
			snprintf(err, errlen, "failed to set gain_mode (%d)", r);
			return -1;
		}
	}
	if (p->has_gain) {
		r = ops->set_gain(ops->ctx, p->gain);
		if (r < 0) {
			snprintf(err, errlen, "failed to set gain (%d)", r);
			return -1;
		}
	}
	if (p->has_digital_agc) {
		r = ops->set_digital_agc(ops->ctx, p->digital_agc);
		if (r < 0) {
			snprintf(err, errlen, "failed to set digital_agc (%d)", r);
			return -1;
		}
	}
	if (p->has_ppm) {
		r = ops->set_ppm(ops->ctx, p->ppm);
		if (r < 0) {
			snprintf(err, errlen, "failed to set ppm (%d)", r);
			return -1;
		}
	}
	if (p->has_bias_tee) {
		r = ops->set_bias_tee(ops->ctx, p->bias_tee);
		if (r < 0) {
			snprintf(err, errlen, "failed to set bias_tee (%d)", r);
			return -1;
		}
	}
	return 0;
}

static int ci_match(const char *a, const char *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		char ca = a[i];
		char cb = b[i];
		if (ca >= 'A' && ca <= 'Z')
			ca = (char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (char)(cb - 'A' + 'a');
		if (ca != cb)
			return 0;
	}
	return 1;
}

static int get_content_length(const char *headers, long *out)
{
	const char *line = strstr(headers, "\r\n");
	*out = 0;

	while (line) {
		const char *next = strstr(line + 2, "\r\n");
		const char *colon;
		const char *val;
		long n = 0;

		if (!next)
			break;
		line += 2;
		if (line == next)
			break;
		colon = memchr(line, ':', (size_t)(next - line));
		if (!colon)
			continue;
		if ((size_t)(colon - line) == 14 &&
		    ci_match(line, "Content-Length", 14)) {
			val = colon + 1;
			while (val < next && (*val == ' ' || *val == '\t'))
				val++;
			if (val >= next)
				return -1;
			while (val < next && *val >= '0' && *val <= '9') {
				n = n * 10 + (*val - '0');
				if (n > HTTP_MAX_BODY)
					return -1;
				val++;
			}
			while (val < next && (*val == ' ' || *val == '\t'))
				val++;
			if (val != next || n < 0)
				return -1;
			*out = n;
			return 0;
		}
		line = next;
	}
	return 0;
}

static int parse_request_line(const char *req, char *method, size_t method_sz,
			      char *path, size_t path_sz)
{
	const char *sp1 = strchr(req, ' ');
	const char *sp2;
	const char *line_end;
	size_t mlen;
	size_t plen;

	if (!sp1)
		return -1;
	sp2 = strchr(sp1 + 1, ' ');
	if (!sp2)
		return -1;
	line_end = strstr(req, "\r\n");
	if (!line_end || sp2 > line_end)
		return -1;
	mlen = (size_t)(sp1 - req);
	plen = (size_t)(sp2 - (sp1 + 1));
	if (mlen == 0 || mlen >= method_sz || plen == 0 || plen >= path_sz)
		return -1;
	memcpy(method, req, mlen);
	method[mlen] = '\0';
	memcpy(path, sp1 + 1, plen);
	path[plen] = '\0';
	return 0;
}

static void strip_query_and_slash(char *path)
{
	char *q = strchr(path, '?');
	size_t len;

	if (q)
		*q = '\0';
	len = strlen(path);
	while (len > 1 && path[len - 1] == '/')
		path[--len] = '\0';
}

static void socket_set_nonblocking(SOCKET sock)
{
#ifdef _WIN32
	u_long blockmode = 1;
	ioctlsocket(sock, FIONBIO, &blockmode);
#else
	int flags = fcntl(sock, F_GETFL, 0);
	if (flags >= 0)
		fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
}

static void sse_remove(struct rtl_tcp_http_server *srv, int idx)
{
	if (idx < 0 || idx >= HTTP_MAX_SSE_CLIENTS)
		return;
	if (srv->sse[idx].sock != SOCKET_INVALID) {
		closesocket(srv->sse[idx].sock);
		srv->sse[idx].sock = SOCKET_INVALID;
		if (srv->sse_count > 0)
			srv->sse_count--;
	}
}

static int sse_format_event(char *buf, size_t bufsz, const char *json,
			    int initial)
{
	int len = (int)strlen(json);

	while (len > 0 && (json[len - 1] == '\n' || json[len - 1] == '\r'))
		len--;
	if (initial)
		return snprintf(buf, bufsz,
			       "retry: 2000\nevent: settings\ndata: %.*s\n\n",
			       len, json);
	return snprintf(buf, bufsz,
			"event: settings\ndata: %.*s\n\n", len, json);
}

static int sse_subscribe(struct rtl_tcp_http_server *srv, SOCKET sock,
			 const char *json)
{
	static const char headers[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/event-stream\r\n"
		"Cache-Control: no-cache\r\n"
		"Connection: keep-alive\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"X-Accel-Buffering: no\r\n"
		"\r\n";
	char event[4608];
	int i;
	int n;

	if (srv->sse_count >= HTTP_MAX_SSE_CLIENTS) {
		json_error(sock, 503, "too many event stream clients");
		return 0;
	}
	for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
		if (srv->sse[i].sock == SOCKET_INVALID)
			break;
	}
	if (i >= HTTP_MAX_SSE_CLIENTS) {
		json_error(sock, 503, "too many event stream clients");
		return 0;
	}
	n = sse_format_event(event, sizeof(event), json, 1);
	if (n < 0 || (size_t)n >= sizeof(event))
		return 0;
	if (send_all_response(sock, headers, sizeof(headers) - 1) < 0 ||
	    send_all_response(sock, event, (size_t)n) < 0)
		return 0;
	socket_set_nonblocking(sock);
	srv->sse[i].sock = sock;
	srv->sse[i].last_ping = time(NULL);
	srv->sse_count++;
	return 1;
}

static void sse_broadcast(struct rtl_tcp_http_server *srv, const char *json)
{
	char event[4608];
	int n;
	int i;

	n = sse_format_event(event, sizeof(event), json, 0);
	if (n < 0 || (size_t)n >= sizeof(event))
		return;
	for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
		int sent;
		if (srv->sse[i].sock == SOCKET_INVALID)
			continue;
		sent = send(srv->sse[i].sock, event, n, 0);
		if (sent != n)
			sse_remove(srv, i);
	}
}

static void sse_ping_all(struct rtl_tcp_http_server *srv)
{
	static const char ping[] = ": ping\n\n";
	time_t now = time(NULL);
	int i;

	for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
		int sent;
		if (srv->sse[i].sock == SOCKET_INVALID)
			continue;
		if (now - srv->sse[i].last_ping < HTTP_SSE_PING_SECS)
			continue;
		sent = send(srv->sse[i].sock, ping, (int)(sizeof(ping) - 1), 0);
		if (sent != (int)(sizeof(ping) - 1))
			sse_remove(srv, i);
		else
			srv->sse[i].last_ping = now;
	}
}


/* --------------------------------------------------------------------------
 * Minimal SHA-1 + Base64 for the WebSocket handshake
 * -------------------------------------------------------------------------- */

struct sha1_ctx {
	uint32_t state[5];
	uint64_t bitlen;
	unsigned char data[64];
	size_t datalen;
};

static uint32_t sha1_rol(uint32_t v, int bits)
{
	return (v << bits) | (v >> (32 - bits));
}

static void sha1_transform(struct sha1_ctx *ctx, const unsigned char block[64])
{
	uint32_t w[80];
	uint32_t a, b, c, d, e;
	int i;

	for (i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] << 8) |
		       (uint32_t)block[i * 4 + 3];
	}
	for (i = 16; i < 80; i++)
		w[i] = sha1_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

	a = ctx->state[0];
	b = ctx->state[1];
	c = ctx->state[2];
	d = ctx->state[3];
	e = ctx->state[4];
	for (i = 0; i < 80; i++) {
		uint32_t f, k, temp;
		if (i < 20) {
			f = (b & c) | ((~b) & d);
			k = 0x5a827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdc;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6;
		}
		temp = sha1_rol(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = sha1_rol(b, 30);
		b = a;
		a = temp;
	}
	ctx->state[0] += a;
	ctx->state[1] += b;
	ctx->state[2] += c;
	ctx->state[3] += d;
	ctx->state[4] += e;
}

static void sha1_init(struct sha1_ctx *ctx)
{
	ctx->state[0] = 0x67452301;
	ctx->state[1] = 0xefcdab89;
	ctx->state[2] = 0x98badcfe;
	ctx->state[3] = 0x10325476;
	ctx->state[4] = 0xc3d2e1f0;
	ctx->bitlen = 0;
	ctx->datalen = 0;
}

static void sha1_update(struct sha1_ctx *ctx, const unsigned char *data, size_t len)
{
	size_t i;

	ctx->bitlen += (uint64_t)len * 8;
	for (i = 0; i < len; i++) {
		ctx->data[ctx->datalen++] = data[i];
		if (ctx->datalen == 64) {
			sha1_transform(ctx, ctx->data);
			ctx->datalen = 0;
		}
	}
}

static void sha1_final(struct sha1_ctx *ctx, unsigned char out[20])
{
	size_t i = ctx->datalen;

	ctx->data[i++] = 0x80;
	if (i > 56) {
		while (i < 64)
			ctx->data[i++] = 0;
		sha1_transform(ctx, ctx->data);
		i = 0;
	}
	while (i < 56)
		ctx->data[i++] = 0;
	for (i = 0; i < 8; i++)
		ctx->data[63 - i] = (unsigned char)(ctx->bitlen >> (8 * i));
	sha1_transform(ctx, ctx->data);
	for (i = 0; i < 5; i++) {
		out[i * 4] = (unsigned char)(ctx->state[i] >> 24);
		out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
		out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
		out[i * 4 + 3] = (unsigned char)ctx->state[i];
	}
}

static void base64_encode(const unsigned char *in, size_t len, char *out)
{
	static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t i;
	size_t o = 0;

	for (i = 0; i + 2 < len; i += 3) {
		out[o++] = b64[in[i] >> 2];
		out[o++] = b64[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
		out[o++] = b64[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)];
		out[o++] = b64[in[i + 2] & 63];
	}
	if (i < len) {
		out[o++] = b64[in[i] >> 2];
		if (i + 1 < len) {
			out[o++] = b64[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
			out[o++] = b64[(in[i + 1] & 15) << 2];
		} else {
			out[o++] = b64[(in[i] & 3) << 4];
			out[o++] = '=';
		}
		out[o++] = '=';
	}
	out[o] = '\0';
}

/* --------------------------------------------------------------------------
 * WebSocket /api/ws support
 * -------------------------------------------------------------------------- */

static int get_header_value(const char *req, const char *name,
			    char *out, size_t outsz)
{
	size_t nlen = strlen(name);
	const char *p = strstr(req, "\r\n");

	if (!p)
		return -1;
	p += 2;
	while (*p && !(p[0] == '\r' && p[1] == '\n')) {
		const char *end = strstr(p, "\r\n");
		const char *val;
		if (!end)
			return -1;
		if ((size_t)(end - p) > nlen && ci_match(p, name, nlen) &&
		    p[nlen] == ':') {
			size_t vlen;
			val = p + nlen + 1;
			while (val < end && (*val == ' ' || *val == '\t'))
				val++;
			while (end > val && (end[-1] == ' ' || end[-1] == '\t'))
				end--;
			vlen = (size_t)(end - val);
			if (vlen >= outsz)
				vlen = outsz - 1;
			memcpy(out, val, vlen);
			out[vlen] = '\0';
			return 0;
		}
		p = end + 2;
	}
	return -1;
}

static int ws_send_frame(SOCKET sock, int opcode, const unsigned char *data,
			 size_t len)
{
	unsigned char hdr[10];
	size_t hlen;
	size_t i;

	hdr[0] = (unsigned char)(0x80 | (opcode & 0x0f));
	if (len <= 125) {
		hdr[1] = (unsigned char)len;
		hlen = 2;
	} else if (len <= 65535) {
		hdr[1] = 126;
		hdr[2] = (unsigned char)(len >> 8);
		hdr[3] = (unsigned char)len;
		hlen = 4;
	} else {
		hdr[1] = 127;
		for (i = 0; i < 8; i++)
			hdr[9 - i] = (unsigned char)((uint64_t)len >> (8 * i));
		hlen = 10;
	}
	if (send_all_response(sock, (const char *)hdr, hlen) < 0)
		return -1;
	if (len && data && send_all_response(sock, (const char *)data, len) < 0)
		return -1;
	return 0;
}

static void ws_remove(struct rtl_tcp_http_server *srv, int idx)
{
	if (idx < 0 || idx >= HTTP_MAX_WS_CLIENTS)
		return;
	if (srv->ws[idx].sock != SOCKET_INVALID) {
		closesocket(srv->ws[idx].sock);
		srv->ws[idx].sock = SOCKET_INVALID;
		srv->ws[idx].rx_len = 0;
		if (srv->ws_count > 0)
			srv->ws_count--;
	}
}

static int ws_send_json_to(struct rtl_tcp_http_server *srv, int idx,
			   const char *json)
{
	size_t len = strlen(json);

	while (len > 0 && (json[len - 1] == '\n' || json[len - 1] == '\r'))
		len--;
	if (srv->ws[idx].sock == SOCKET_INVALID)
		return -1;
	return ws_send_frame(srv->ws[idx].sock, 0x1,
			     (const unsigned char *)json, len);
}

static void ws_broadcast(struct rtl_tcp_http_server *srv, const char *json)
{
	size_t len = strlen(json);
	int i;

	while (len > 0 && (json[len - 1] == '\n' || json[len - 1] == '\r'))
		len--;
	for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
		if (srv->ws[i].sock == SOCKET_INVALID)
			continue;
		if (ws_send_frame(srv->ws[i].sock, 0x1,
				  (const unsigned char *)json, len) < 0)
			ws_remove(srv, i);
	}
}

static void broadcast_settings(struct rtl_tcp_http_server *srv, const char *json)
{
	if (srv->sse_count > 0)
		sse_broadcast(srv, json);
	if (srv->ws_count > 0)
		ws_broadcast(srv, json);
}

static int ws_apply_text(struct rtl_tcp_http_server *srv, int idx,
			 const char *text)
{
	struct settings_patch patch;
	char err[256];
	char errjson[512];
	char json[4096];

	if (parse_settings_patch(text, NULL, &patch, err, sizeof(err)) < 0) {
		format_error_json(errjson, sizeof(errjson), err);
		return ws_send_json_to(srv, idx, errjson);
	}
	if (apply_patch(&srv->ops, &patch, err, sizeof(err)) < 0) {
		format_error_json(errjson, sizeof(errjson), err);
		return ws_send_json_to(srv, idx, errjson);
	}
	if (build_settings_json(&srv->ops, json, sizeof(json)) < 0)
		return -1;
	if (!srv->have_last_settings ||
	    strcmp(json, srv->last_settings) != 0) {
		memcpy(srv->last_settings, json, strlen(json) + 1);
		srv->have_last_settings = 1;
		broadcast_settings(srv, json);
		return 0;
	}
	return ws_send_json_to(srv, idx, json);
}

static int ws_handle_read(struct rtl_tcp_http_server *srv, int idx)
{
	SOCKET sock = srv->ws[idx].sock;
	unsigned char *buf = srv->ws[idx].rx;
	size_t *plen = &srv->ws[idx].rx_len;
	ssize_t n;

	if (*plen >= sizeof(srv->ws[idx].rx))
		return -1;
	n = recv(sock, buf + *plen, sizeof(srv->ws[idx].rx) - *plen, 0);
	if (n == 0)
		return -1;
	if (n < 0) {
#ifdef _WIN32
		int err = WSAGetLastError();
		if (err == WSAEWOULDBLOCK || err == WSAEINTR)
			return 0;
#else
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
#endif
		return -1;
	}
	*plen += (size_t)n;

	while (*plen >= 2) {
		unsigned char b0 = buf[0];
		unsigned char b1 = buf[1];
		int fin = (b0 & 0x80) != 0;
		int opcode = b0 & 0x0f;
		int masked = (b1 & 0x80) != 0;
		uint64_t payload_len = b1 & 0x7f;
		size_t pos = 2;
		unsigned char mask[4];
		unsigned char *payload;
		size_t frame_len;
		size_t i;

		if (payload_len == 126) {
			if (*plen < 4)
				break;
			payload_len = ((uint64_t)buf[2] << 8) | buf[3];
			pos = 4;
		} else if (payload_len == 127) {
			if (*plen < 10)
				break;
			payload_len = 0;
			for (i = 2; i < 10; i++)
				payload_len = (payload_len << 8) | buf[i];
			pos = 10;
		}
		if (masked) {
			if (*plen < pos + 4)
				break;
			memcpy(mask, buf + pos, 4);
			pos += 4;
		}
		if (payload_len > (uint64_t)(sizeof(srv->ws[idx].rx) - pos - 1))
			return -1;
		if (*plen < pos + (size_t)payload_len)
			break;
		payload = buf + pos;
		if (masked) {
			for (i = 0; i < (size_t)payload_len; i++)
				payload[i] ^= mask[i & 3];
		}
		if (!fin)
			return -1;
		if (opcode == 0x1 || opcode == 0x2) {
			payload[payload_len] = '\0';
			if (ws_apply_text(srv, idx, (const char *)payload) < 0)
				return -1;
			if (srv->ws[idx].sock == SOCKET_INVALID)
				return 0;
		} else if (opcode == 0x8) {
			ws_send_frame(sock, 0x8, payload, (size_t)payload_len);
			return -1;
		} else if (opcode == 0x9) {
			if (ws_send_frame(sock, 0xA, payload,
					  (size_t)payload_len) < 0)
				return -1;
		} else if (opcode == 0xA) {
			/* pong */
		} else {
			return -1;
		}
		frame_len = pos + (size_t)payload_len;
		if (frame_len < *plen)
			memmove(buf, buf + frame_len, *plen - frame_len);
		*plen -= frame_len;
	}
	return 0;
}

static void ws_ping_all(struct rtl_tcp_http_server *srv)
{
	static const unsigned char ping[] = "ping";
	time_t now = time(NULL);
	int i;

	for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
		if (srv->ws[i].sock == SOCKET_INVALID)
			continue;
		if (now - srv->ws[i].last_ping < HTTP_WS_PING_SECS)
			continue;
		if (ws_send_frame(srv->ws[i].sock, 0x9, ping,
				  sizeof(ping) - 1) < 0)
			ws_remove(srv, i);
		else
			srv->ws[i].last_ping = now;
	}
}

static int ws_subscribe(struct rtl_tcp_http_server *srv, SOCKET sock,
			const char *req, const char *json)
{
	char key[256];
	char combined[512];
	char accept[64];
	char resp[512];
	unsigned char digest[20];
	struct sha1_ctx sha;
	int i;
	int n;

	if (get_header_value(req, "Sec-WebSocket-Key", key, sizeof(key)) < 0) {
		json_error(sock, 400, "missing Sec-WebSocket-Key");
		return 0;
	}
	if (srv->ws_count >= HTTP_MAX_WS_CLIENTS) {
		json_error(sock, 503, "too many websocket clients");
		return 0;
	}
	for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
		if (srv->ws[i].sock == SOCKET_INVALID)
			break;
	}
	if (i >= HTTP_MAX_WS_CLIENTS) {
		json_error(sock, 503, "too many websocket clients");
		return 0;
	}

	n = snprintf(combined, sizeof(combined),
		     "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
	if (n < 0 || (size_t)n >= sizeof(combined)) {
		json_error(sock, 400, "invalid Sec-WebSocket-Key");
		return 0;
	}
	sha1_init(&sha);
	sha1_update(&sha, (const unsigned char *)combined, (size_t)n);
	sha1_final(&sha, digest);
	base64_encode(digest, sizeof(digest), accept);
	n = snprintf(resp, sizeof(resp),
		     "HTTP/1.1 101 Switching Protocols\r\n"
		     "Upgrade: websocket\r\n"
		     "Connection: Upgrade\r\n"
		     "Sec-WebSocket-Accept: %s\r\n"
		     "\r\n", accept);
	if (n < 0 || (size_t)n >= sizeof(resp) ||
	    send_all_response(sock, resp, (size_t)n) < 0)
		return 0;
	{
		size_t jlen = strlen(json);
		while (jlen > 0 && (json[jlen - 1] == '\n' ||
				    json[jlen - 1] == '\r'))
			jlen--;
		if (ws_send_frame(sock, 0x1, (const unsigned char *)json,
				  jlen) < 0)
			return 0;
	}
	socket_set_nonblocking(sock);
	srv->ws[i].sock = sock;
	srv->ws[i].last_ping = time(NULL);
	srv->ws[i].rx_len = 0;
	srv->ws_count++;
	return 1;
}

static int handle_client(struct rtl_tcp_http_server *srv, SOCKET sock)
{
	char req[HTTP_MAX_REQUEST];
	char body[HTTP_MAX_BODY + 1];
	char method[16];
	char path[512];
	char err[256];
	char json[4096];
	char *header_end;
	long content_length = 0;
	size_t used = 0;
	size_t header_len;
	size_t have_body;
	struct timeval tv = {2, 0};

	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));

	for (;;) {
		int n;

		if (used >= sizeof(req) - 1) {
			send_json(sock, 413, "{\"ok\":false,\"error\":\"request too large\"}\n");
			return 0;
		}
		n = recv(sock, req + used, (int)(sizeof(req) - 1 - used), 0);
		if (n <= 0)
			return 0;
		used += (size_t)n;
		req[used] = '\0';
		header_end = strstr(req, "\r\n\r\n");
		if (header_end)
			break;
	}

	header_len = (size_t)(header_end - req) + 4;
	if (parse_request_line(req, method, sizeof(method), path, sizeof(path)) < 0) {
		json_error(sock, 400, "malformed HTTP request");
		return 0;
	}
	strip_query_and_slash(path);
	if (get_content_length(req, &content_length) < 0 ||
	    content_length > HTTP_MAX_BODY) {
		json_error(sock, 413, "invalid or too large Content-Length");
		return 0;
	}

	have_body = used - header_len;
	if (have_body > (size_t)content_length)
		have_body = (size_t)content_length;
	if (have_body)
		memcpy(body, req + header_len, have_body);
	body[have_body] = '\0';
	while ((long)have_body < content_length) {
		int n = recv(sock, body + have_body,
			     (int)((size_t)content_length - have_body), 0);
		if (n <= 0)
			return 0;
		have_body += (size_t)n;
	}
	body[have_body] = '\0';

	if (strcmp(method, "OPTIONS") == 0) {
		send_response(sock, 204, "text/plain", "", 0);
		return 0;
	}

	if (strcmp(method, "GET") == 0) {
		if (strcmp(path, "/health") == 0 ||
		    strcmp(path, "/api/health") == 0) {
			int ready = srv->ops.is_ready ?
				srv->ops.is_ready(srv->ops.ctx) : 0;
			if (ready)
				send_json(sock, 200,
					  "{\"ok\":true,\"status\":\"healthy\",\"dongle_initialized\":true}\n");
			else
				send_json(sock, 503,
					  "{\"ok\":false,\"status\":\"unhealthy\",\"dongle_initialized\":false,\"error\":\"not ready\"}\n");
			return 0;
		}
		if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
			send_response(sock, 200, "text/html; charset=utf-8",
				      RTL_TCP_INDEX_HTML,
				      sizeof(RTL_TCP_INDEX_HTML) - 1);
			return 0;
		}
		if (strcmp(path, "/api/ws") == 0) {
			if (build_settings_json(&srv->ops, json, sizeof(json)) < 0) {
				json_error(sock, 500, "failed to build settings JSON");
				return 0;
			}
			return ws_subscribe(srv, sock, req, json);
		}
		if (strcmp(path, "/api/events") == 0) {
			if (build_settings_json(&srv->ops, json, sizeof(json)) < 0) {
				json_error(sock, 500, "failed to build settings JSON");
				return 0;
			}
			return sse_subscribe(srv, sock, json);
		}
		if (strcmp(path, "/api/settings") == 0 ||
		    strcmp(path, "/api/status") == 0) {
			if (build_settings_json(&srv->ops, json, sizeof(json)) < 0) {
				json_error(sock, 500, "failed to build settings JSON");
				return 0;
			}
			send_json(sock, 200, json);
			return 0;
		}
		if (strncmp(path, "/api/", 5) == 0 &&
		    is_known_field(path + 5)) {
			if (build_field_json(&srv->ops, path + 5,
					     json, sizeof(json)) < 0) {
				json_error(sock, 500, "failed to build field JSON");
				return 0;
			}
			send_json(sock, 200, json);
			return 0;
		}
		if (strcmp(path, "/api/gains") == 0 ||
		    strcmp(path, "/api/tuner_type") == 0 ||
		    strcmp(path, "/api/device_index") == 0 ||
		    strcmp(path, "/api/serial") == 0 ||
		    strcmp(path, "/api/listen_address") == 0 ||
		    strcmp(path, "/api/actual_frequency") == 0 ||
		    strcmp(path, "/api/clients") == 0 ||
		    strcmp(path, "/api/max_clients") == 0 ||
		    strcmp(path, "/api/ports") == 0 ||
		    strcmp(path, "/api/control_port") == 0 ||
		    strcmp(path, "/api/readonly_port") == 0 ||
		    strcmp(path, "/api/http_port") == 0) {
			if (build_field_json(&srv->ops, path + 5,
					     json, sizeof(json)) < 0) {
				json_error(sock, 500, "failed to build field JSON");
				return 0;
			}
			send_json(sock, 200, json);
			return 0;
		}
		json_error(sock, 404, "not found");
		return 0;
	}

	if (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0) {
		struct settings_patch patch;
		const char *only_field = NULL;

		if (strcmp(path, "/api/settings") == 0) {
			only_field = NULL;
		} else if (strncmp(path, "/api/", 5) == 0 &&
			   is_known_field(path + 5)) {
			only_field = path + 5;
		} else {
			json_error(sock, 404, "not found");
			return 0;
		}
		if (parse_settings_patch(body, only_field, &patch,
					 err, sizeof(err)) < 0) {
			json_error(sock, 400, err);
			return 0;
		}
		if (apply_patch(&srv->ops, &patch, err, sizeof(err)) < 0) {
			json_error(sock, 500, err);
			return 0;
		}
		if (build_settings_json(&srv->ops, json, sizeof(json)) < 0) {
			json_error(sock, 500, "failed to build settings JSON");
			return 0;
		}
		send_json(sock, 200, json);
		return 0;
	}

	{
		const char *msg = "{\"ok\":false,\"error\":\"method not allowed\"}\n";
		send_response(sock, 405, "application/json", msg, strlen(msg));
	}
	return 0;
}

static void *http_server_thread(void *arg)
{
	struct rtl_tcp_http_server *srv = (struct rtl_tcp_http_server *)arg;

	while (!srv->stop && srv->exit_flag && !*srv->exit_flag) {
		fd_set readfds;
		struct timeval tv;
		SOCKET maxfd = srv->sock;
		int i;
		int r;

		FD_ZERO(&readfds);
		FD_SET(srv->sock, &readfds);
		for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
			if (srv->sse[i].sock == SOCKET_INVALID)
				continue;
			FD_SET(srv->sse[i].sock, &readfds);
			if (srv->sse[i].sock > maxfd)
				maxfd = srv->sse[i].sock;
		}
		for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
			if (srv->ws[i].sock == SOCKET_INVALID)
				continue;
			FD_SET(srv->ws[i].sock, &readfds);
			if (srv->ws[i].sock > maxfd)
				maxfd = srv->ws[i].sock;
		}
		tv.tv_sec = 0;
		tv.tv_usec = HTTP_SSE_POLL_MS * 1000;
		r = select((int)maxfd + 1, &readfds, NULL, NULL, &tv);
		if (r > 0) {
			if (FD_ISSET(srv->sock, &readfds)) {
				socklen_t rlen;
				struct sockaddr_storage remote;
				SOCKET client;

				rlen = sizeof(remote);
				client = accept(srv->sock,
						(struct sockaddr *)&remote, &rlen);
				if (client != SOCKET_INVALID) {
					if (!handle_client(srv, client))
						closesocket(client);
				}
			}
			for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
				char buf[256];
				int n;
				if (srv->sse[i].sock == SOCKET_INVALID)
					continue;
				if (!FD_ISSET(srv->sse[i].sock, &readfds))
					continue;
				n = recv(srv->sse[i].sock, buf, sizeof(buf), 0);
				if (n == 0) {
					sse_remove(srv, i);
				} else if (n < 0) {
#ifdef _WIN32
					int err = WSAGetLastError();
					if (err != WSAEWOULDBLOCK && err != WSAEINTR)
						sse_remove(srv, i);
#else
					if (errno != EAGAIN && errno != EWOULDBLOCK &&
					    errno != EINTR)
						sse_remove(srv, i);
#endif
				}
			}
			for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
				if (srv->ws[i].sock == SOCKET_INVALID)
					continue;
				if (!FD_ISSET(srv->ws[i].sock, &readfds))
					continue;
				if (ws_handle_read(srv, i) < 0)
					ws_remove(srv, i);
			}
		}

		{
			char json[4096];
			if (build_settings_json(&srv->ops, json, sizeof(json)) == 0) {
				if (!srv->have_last_settings ||
				    strcmp(json, srv->last_settings) != 0) {
					memcpy(srv->last_settings, json, strlen(json) + 1);
					srv->have_last_settings = 1;
					broadcast_settings(srv, json);
				}
			}
		}
		sse_ping_all(srv);
		ws_ping_all(srv);
	}
	return NULL;
}

static struct rtl_tcp_http_server *http_server_launch(
	SOCKET sock,
	const struct rtl_tcp_http_ops *ops,
	volatile int *exit_flag,
	int is_unix, const char *unix_path,
	char *errbuf, size_t errbuf_len)
{
	struct rtl_tcp_http_server *srv;
	int i;
#ifdef _WIN32
	u_long blockmode = 1;
#else
	int flags;
#endif

#ifdef _WIN32
	ioctlsocket(sock, FIONBIO, &blockmode);
#else
	flags = fcntl(sock, F_GETFL, 0);
	if (flags >= 0)
		fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif

	srv = (struct rtl_tcp_http_server *)calloc(1, sizeof(*srv));
	if (!srv) {
		closesocket(sock);
#ifndef _WIN32
		if (is_unix && unix_path)
			unlink(unix_path);
#endif
		if (errbuf && errbuf_len)
			snprintf(errbuf, errbuf_len, "out of memory");
		return NULL;
	}
	srv->sock = sock;
	srv->ops = *ops;
	srv->exit_flag = exit_flag;
	srv->stop = 0;
	srv->sse_count = 0;
	srv->ws_count = 0;
	srv->have_last_settings = 0;
	srv->is_unix = is_unix;
	if (is_unix && unix_path) {
		snprintf(srv->unix_path, sizeof(srv->unix_path), "%s", unix_path);
#ifndef _WIN32
		fcntl(sock, F_SETFD, FD_CLOEXEC);
#endif
	}
	for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++)
		srv->sse[i].sock = SOCKET_INVALID;
	for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
		srv->ws[i].sock = SOCKET_INVALID;
		srv->ws[i].rx_len = 0;
	}
	if (pthread_create(&srv->thread, NULL, http_server_thread, srv) != 0) {
		closesocket(sock);
#ifndef _WIN32
		if (is_unix && unix_path)
			unlink(unix_path);
#endif
		free(srv);
		if (errbuf && errbuf_len)
			snprintf(errbuf, errbuf_len, "failed to create HTTP thread");
		return NULL;
	}
	srv->thread_started = 1;
	return srv;
}

struct rtl_tcp_http_server *rtl_tcp_http_start(
	const char *addr, const char *port,
	const struct rtl_tcp_http_ops *ops,
	volatile int *exit_flag,
	char *errbuf, size_t errbuf_len)
{
	struct addrinfo hints;
	struct addrinfo *ai = NULL;
	struct addrinfo *rp;
	SOCKET sock = SOCKET_INVALID;
	int gai;
	struct rtl_tcp_http_server *srv;

	if (errbuf && errbuf_len)
		errbuf[0] = '\0';
	memset(&hints, 0, sizeof(hints));
	hints.ai_flags = AI_PASSIVE;
	hints.ai_family = PF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;

	gai = getaddrinfo(addr, port, &hints, &ai);
	if (gai != 0) {
		if (errbuf && errbuf_len)
			snprintf(errbuf, errbuf_len, "%s", gai_strerror(gai));
		return NULL;
	}

	for (rp = ai; rp; rp = rp->ai_next) {
		int yes = 1;
		sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if (sock == SOCKET_INVALID)
			continue;
		setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
			   (const char *)&yes, sizeof(yes));
		if (bind(sock, rp->ai_addr, rp->ai_addrlen) == 0 &&
		    listen(sock, 8) == 0)
			break;
		closesocket(sock);
		sock = SOCKET_INVALID;
	}
	freeaddrinfo(ai);
	if (sock == SOCKET_INVALID) {
		if (errbuf && errbuf_len)
			snprintf(errbuf, errbuf_len, "%s", strerror(errno));
		return NULL;
	}

#ifndef _WIN32
	{
		int flags = fcntl(sock, F_GETFD, 0);
		if (flags >= 0)
			fcntl(sock, F_SETFD, flags | FD_CLOEXEC);
	}
#endif
	srv = http_server_launch(sock, ops, exit_flag, 0, NULL,
				 errbuf, errbuf_len);
	if (srv)
		fprintf(stderr, "Web control: http://%s:%s/ (JSON API: /api/settings)\n",
			addr, port);
	return srv;
}

struct rtl_tcp_http_server *rtl_tcp_http_start_unix(
	const char *path,
	const struct rtl_tcp_http_ops *ops,
	volatile int *exit_flag,
	char *errbuf, size_t errbuf_len)
{
	struct rtl_tcp_http_server *srv;
	if (errbuf && errbuf_len)
		errbuf[0] = '\0';
#ifndef _WIN32
	{
		struct sockaddr_un sun;
		struct stat st;
		SOCKET sock;

		if (!path || !*path) {
			if (errbuf && errbuf_len)
				snprintf(errbuf, errbuf_len, "empty socket path");
			return NULL;
		}
		if (strlen(path) >= sizeof(sun.sun_path)) {
			if (errbuf && errbuf_len)
				snprintf(errbuf, errbuf_len, "socket path too long");
			return NULL;
		}
		if (lstat(path, &st) == 0) {
			if (!S_ISSOCK(st.st_mode)) {
				if (errbuf && errbuf_len)
					snprintf(errbuf, errbuf_len,
						 "path exists and is not a socket");
				return NULL;
			}
			unlink(path);
		}
		sock = socket(AF_UNIX, SOCK_STREAM, 0);
		if (sock == SOCKET_INVALID) {
			if (errbuf && errbuf_len)
				snprintf(errbuf, errbuf_len, "%s", strerror(errno));
			return NULL;
		}
		memset(&sun, 0, sizeof(sun));
		sun.sun_family = AF_UNIX;
		snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", path);
		if (bind(sock, (struct sockaddr *)&sun, sizeof(sun)) < 0 ||
		    listen(sock, 8) < 0) {
			int saved = errno;
			closesocket(sock);
			if (errbuf && errbuf_len)
				snprintf(errbuf, errbuf_len, "%s", strerror(saved));
			return NULL;
		}
		chmod(path, 0660);
		srv = http_server_launch(sock, ops, exit_flag, 1, path,
					 errbuf, errbuf_len);
		if (srv)
			fprintf(stderr, "Control socket: %s\n", path);
		return srv;
	}
#else
	(void)path;
	(void)ops;
	(void)exit_flag;
	if (errbuf && errbuf_len)
		snprintf(errbuf, errbuf_len, "unix sockets are not supported on Windows");
	return NULL;
#endif
}

void rtl_tcp_http_stop(struct rtl_tcp_http_server *srv)
{
	int i;

	if (!srv)
		return;
	srv->stop = 1;
	if (srv->thread_started)
		pthread_join(srv->thread, NULL);
	for (i = 0; i < HTTP_MAX_SSE_CLIENTS; i++) {
		if (srv->sse[i].sock != SOCKET_INVALID)
			closesocket(srv->sse[i].sock);
	}
	for (i = 0; i < HTTP_MAX_WS_CLIENTS; i++) {
		if (srv->ws[i].sock != SOCKET_INVALID)
			closesocket(srv->ws[i].sock);
	}
	closesocket(srv->sock);
#ifndef _WIN32
	if (srv->is_unix && srv->unix_path[0])
		unlink(srv->unix_path);
#endif
	free(srv);
}
