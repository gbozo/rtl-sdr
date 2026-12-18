/*
 * rtl-sdr, turns your Realtek RTL2832 based DVB dongle into a SDR receiver
 * Copyright (C) 2012 by Steve Markgraf <steve@steve-m.de>
 * Copyright (C) 2012-2013 by Hoernchen <la@tfc-server.de>
 *
 * Multi-client support, ring buffer, and zero-copy enhancements
 * Copyright (C) 2024-2026
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>

#ifndef _WIN32
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#ifdef __linux__
#include <sys/sendfile.h>
#endif
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#include "getopt/getopt.h"
#endif

#include <pthread.h>

#include "rtl-sdr.h"
#include "convenience/convenience.h"
#include "rtl_tcp_http.h"

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")

typedef int socklen_t;

#else
#define closesocket close
#define SOCKADDR struct sockaddr
#define SOCKET int
#define SOCKET_ERROR -1
#define SOCKET_INVALID (-1)
#endif
#ifdef _WIN32
#define SOCKET_INVALID INVALID_SOCKET
#endif

/* ======================================================================
 * Configuration defaults
 * ====================================================================== */

#define DEFAULT_PORT_STR        "1234"
#define DEFAULT_RO_PORT_STR     "1235"
#define DEFAULT_HTTP_PORT_STR   "8090"
#define DEFAULT_SAMPLE_RATE_HZ  2048000
#define DEFAULT_MAX_NUM_BUFFERS 500
#define DEFAULT_MAX_CLIENTS     8

/* Ring buffer: runtime power-of-2 slot count for fast modulo via bitmask */
#define DEFAULT_RING_SLOT_COUNT 512u
#define RING_SLOT_SIZE          (256 * 1024)  /* 256 KB per slot */
#define MAX_RING_SLOT_COUNT     65536u
#define DEFAULT_XFER_BUF_LEN    65536u
#define SEND_BATCH_MAX_IOV      32
#define CLIENT_SNDBUF_SIZE      (1024 * 1024)

/* ======================================================================
 * Ring buffer (lock-free SPSC between USB callback and send workers)
 * ====================================================================== */

struct ring_slot {
	uint32_t len;   /* actual bytes written (0..RING_SLOT_SIZE) */
};

struct ring_buffer {
	unsigned char  *data;          /* contiguous slot_count * RING_SLOT_SIZE bytes */
	struct ring_slot *slots;       /* per-slot metadata */
	unsigned int    slot_count;    /* power of 2 */
	unsigned int    slot_mask;     /* slot_count - 1 */
	atomic_uint     write_pos;     /* next slot to write (producer) */
	/* Per-client read positions are tracked in the client struct */
};

static struct ring_buffer ring;

static int ring_init(struct ring_buffer *rb, unsigned int requested_slots)
{
	unsigned int slots = requested_slots ? requested_slots : DEFAULT_RING_SLOT_COUNT;
	unsigned int power = 1;

	if (slots > MAX_RING_SLOT_COUNT)
		slots = MAX_RING_SLOT_COUNT;
	while (power < slots)
		power <<= 1;

	rb->slot_count = power;
	rb->slot_mask = power - 1;
	rb->data = (unsigned char *)malloc((size_t)rb->slot_count * RING_SLOT_SIZE);
	if (!rb->data)
		return -1;
	rb->slots = (struct ring_slot *)calloc(rb->slot_count, sizeof(struct ring_slot));
	if (!rb->slots) {
		free(rb->data);
		rb->data = NULL;
		return -1;
	}
	atomic_store(&rb->write_pos, 0);
	return 0;
}

static void ring_destroy(struct ring_buffer *rb)
{
	free(rb->data);
	free(rb->slots);
	rb->data = NULL;
	rb->slots = NULL;
	atomic_store(&rb->write_pos, 0);
}

/* Returns pointer to slot data for writing. Caller fills data, then calls ring_publish. */
static unsigned char *ring_write_ptr(struct ring_buffer *rb)
{
	unsigned int wp = atomic_load_explicit(&rb->write_pos, memory_order_relaxed);
	return rb->data + (size_t)(wp & rb->slot_mask) * RING_SLOT_SIZE;
}

static void ring_publish(struct ring_buffer *rb, uint32_t len)
{
	unsigned int wp = atomic_load_explicit(&rb->write_pos, memory_order_relaxed);
	rb->slots[wp & rb->slot_mask].len = len;
	atomic_store_explicit(&rb->write_pos, wp + 1, memory_order_release);
}

/* ======================================================================
 * Multi-client management
 * ====================================================================== */

enum client_slot_state {
	CLIENT_FREE = 0,
	CLIENT_ACTIVE,
	CLIENT_CLOSING
};

struct client_state {
	SOCKET        sock;
	unsigned int  read_pos;       /* this client's ring read cursor */
	uint32_t      read_off;       /* byte offset within read_pos slot */
	atomic_int    active;         /* 1 = connection alive, 0 = dead */
	int           state;          /* enum client_slot_state, guarded by clients_mutex */
	int           read_only;      /* 1 = stream-only port, ignore commands */
	int           overflows;      /* dropped buffers counter */
	pthread_t     send_thread;
	pthread_t     cmd_thread;
};

static struct client_state clients[DEFAULT_MAX_CLIENTS];
static int max_clients = DEFAULT_MAX_CLIENTS;
static pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;
static int client_count = 0;

/* ======================================================================
 * Globals
 * ====================================================================== */

static rtlsdr_dev_t *dev = NULL;
static int enable_biastee = 0;
static volatile int do_exit = 0;
static pthread_mutex_t dev_mutex = PTHREAD_MUTEX_INITIALIZER;
static int gain_mode_state = 0; /* 0 = auto, 1 = manual */
static int digital_agc_state = 0; /* RTL2832 digital AGC: 0 = off, 1 = on */
static int bias_tee_state = 0;  /* 0 = off, 1 = on */
static int control_port_state = 1234;
static int readonly_port_state = 1235;
static int http_port_state = 8090;

static pthread_cond_t data_cond;
static pthread_mutex_t data_mutex;

typedef struct { /* structure size must be multiple of 2 bytes */
	char magic[4];
	uint32_t tuner_type;
	uint32_t tuner_gain_count;
} dongle_info_t;

/* ======================================================================
 * Platform helpers
 * ====================================================================== */

#ifdef _WIN32
int gettimeofday(struct timeval *tv, void* ignored)
{
	FILETIME ft;
	unsigned __int64 tmp = 0;
	if (NULL != tv) {
		GetSystemTimeAsFileTime(&ft);
		tmp |= ft.dwHighDateTime;
		tmp <<= 32;
		tmp |= ft.dwLowDateTime;
		tmp /= 10;
#ifdef _MSC_VER
		tmp -= 11644473600000000Ui64;
#else
		tmp -= 11644473600000000ULL;
#endif
		tv->tv_sec = (long)(tmp / 1000000UL);
		tv->tv_usec = (long)(tmp % 1000000UL);
	}
	return 0;
}

BOOL WINAPI sighandler(int signum)
{
	if (CTRL_C_EVENT == signum) {
		fprintf(stderr, "Signal caught, exiting!\n");
		do_exit = 1;
		rtlsdr_cancel_async(dev);
		return TRUE;
	}
	return FALSE;
}
#else
static void sighandler(int signum)
{
	(void)signum;
	signal(SIGPIPE, SIG_IGN);
	fprintf(stderr, "Signal caught, exiting!\n");
	rtlsdr_cancel_async(dev);
	do_exit = 1;
}
#endif

/* ======================================================================
 * Send all bytes to socket (handles partial sends)
 * ====================================================================== */

static int send_all(SOCKET sock, const void *buf, int len)
{
	const char *ptr = (const char *)buf;
	int left = len;
	int sent;
	struct timeval tv = {1, 0};
	fd_set writefds;

	while (left > 0) {
		if (do_exit)
			return -1;

		FD_ZERO(&writefds);
		FD_SET(sock, &writefds);
		tv.tv_sec = 1;
		tv.tv_usec = 0;

		if (select(sock + 1, NULL, &writefds, NULL, &tv) <= 0)
			continue;

		sent = send(sock, ptr, left, 0);
		if (sent == SOCKET_ERROR || sent <= 0)
			return -1;

		ptr += sent;
		left -= sent;
	}
	return len;
}

/* ======================================================================
 * USB async callback -> ring buffer (zero-malloc hot path)
 * ====================================================================== */

static void rtlsdr_callback(unsigned char *buf, uint32_t len, void *ctx)
{
	(void)ctx;
	unsigned char *dest;
	uint32_t to_copy;

	if (do_exit || len == 0)
		return;

	/* Write directly into ring buffer slot — no malloc, no linked list */
	dest = ring_write_ptr(&ring);
	to_copy = (len <= RING_SLOT_SIZE) ? len : RING_SLOT_SIZE;
	memcpy(dest, buf, to_copy);
	ring_publish(&ring, to_copy);

	/* Wake all client send threads */
	pthread_mutex_lock(&data_mutex);
	pthread_cond_broadcast(&data_cond);
	pthread_mutex_unlock(&data_mutex);
}

/* ======================================================================
 * Per-client send path
 * ====================================================================== */

#ifndef _WIN32
static int wait_socket_writable(SOCKET sock, struct client_state *cl)
{
	fd_set writefds;
	struct timeval tv;
	int r;

	while (!do_exit && atomic_load(&cl->active)) {
		FD_ZERO(&writefds);
		FD_SET(sock, &writefds);
		tv.tv_sec = 1;
		tv.tv_usec = 0;
		r = select(sock + 1, NULL, &writefds, NULL, &tv);
		if (r > 0)
			return 0;
		if (r < 0 && errno != EINTR)
			return -1;
	}
	return -1;
}
#endif

/* Send all currently available ring slots, batching contiguous vectors. */
static int send_ring_slots(struct client_state *cl)
{
	unsigned int wp;
	unsigned int rp;
	unsigned int behind;
	unsigned int skipped;
	uint32_t off;
#ifndef _WIN32
	struct iovec iov[SEND_BATCH_MAX_IOV];
	struct msghdr msg;
	unsigned int crp;
	unsigned int idx;
	uint32_t coff;
	uint32_t slot_len;
	uint32_t avail;
	int iovcnt;
	ssize_t sent;
	size_t rem;
#else
	unsigned int idx;
	uint32_t slot_len;
	unsigned char *slot_data;
#endif

	while (!do_exit && atomic_load(&cl->active)) {
		wp = atomic_load_explicit(&ring.write_pos, memory_order_acquire);
		rp = cl->read_pos;
		off = cl->read_off;
		behind = wp - rp;

		/* Check if we're too far behind (ring wrapped) */
		if (behind >= ring.slot_count) {
			skipped = behind - ring.slot_count / 4;
			cl->overflows += (int)skipped;
			rp = wp - ring.slot_count / 4;
			off = 0;
			cl->read_pos = rp;
			cl->read_off = off;
			fprintf(stderr, "client overflow, skipped %u buffers\n",
				skipped);
		}
		if (rp == wp)
			return 0;

#ifndef _WIN32
		crp = rp;
		coff = off;
		iovcnt = 0;

		while (crp != wp && iovcnt < SEND_BATCH_MAX_IOV) {
			idx = crp & ring.slot_mask;
			slot_len = ring.slots[idx].len;

			if (coff >= slot_len) {
				crp++;
				coff = 0;
				continue;
			}
			iov[iovcnt].iov_base = ring.data +
				(size_t)idx * RING_SLOT_SIZE + coff;
			iov[iovcnt].iov_len = slot_len - coff;
			iovcnt++;
			crp++;
			coff = 0;
		}

		if (iovcnt == 0) {
			/* Only empty slots; advance cursor */
			cl->read_pos = crp;
			cl->read_off = coff;
			continue;
		}

		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = iov;
		msg.msg_iovlen = (size_t)iovcnt;
		sent = sendmsg(cl->sock, &msg, MSG_DONTWAIT);
		if (sent < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				if (wait_socket_writable(cl->sock, cl) < 0)
					return -1;
				continue;
			}
			return -1;
		}
		if (sent == 0)
			return -1;

		rem = (size_t)sent;
		while (rem > 0 && rp != wp) {
			idx = rp & ring.slot_mask;
			slot_len = ring.slots[idx].len;

			if (off >= slot_len) {
				rp++;
				off = 0;
				continue;
			}
			avail = slot_len - off;
			if (rem >= avail) {
				rem -= avail;
				rp++;
				off = 0;
			} else {
				off += (uint32_t)rem;
				rem = 0;
			}
		}
		cl->read_pos = rp;
		cl->read_off = off;
#else
		idx = rp & ring.slot_mask;
		slot_len = ring.slots[idx].len;
		slot_data = ring.data + (size_t)idx * RING_SLOT_SIZE;

		if (send_all(cl->sock, slot_data, (int)slot_len) < 0)
			return -1;
		cl->read_pos = rp + 1;
		cl->read_off = 0;
#endif
	}
	return 0;
}

static void *client_send_worker(void *arg)
{
	struct client_state *cl = (struct client_state *)arg;
	unsigned int wp;

	while (!do_exit && atomic_load(&cl->active)) {
		pthread_mutex_lock(&data_mutex);

		/* Wait for new data */
		wp = atomic_load_explicit(&ring.write_pos, memory_order_acquire);
		if (wp == cl->read_pos) {
			struct timespec ts;
			struct timeval tp;
			gettimeofday(&tp, NULL);
			ts.tv_sec = tp.tv_sec + 2;
			ts.tv_nsec = tp.tv_usec * 1000;
			pthread_cond_timedwait(&data_cond, &data_mutex, &ts);
		}
		pthread_mutex_unlock(&data_mutex);

		if (do_exit || !atomic_load(&cl->active))
			break;

		if (send_ring_slots(cl) < 0) {
			if (!do_exit && atomic_load(&cl->active)) {
				fprintf(stderr, "client send error, disconnecting\n");
				atomic_store(&cl->active, 0);
			}
			break;
		}
	}

	return NULL;
}

/* ======================================================================
 * Per-client command reader thread
 * ====================================================================== */

#ifdef _WIN32
#define __attribute__(x)
#pragma pack(push, 1)
#endif
struct command {
	unsigned char cmd;
	unsigned int param;
}__attribute__((packed));
#ifdef _WIN32
#pragma pack(pop)
#endif

static int set_gain_by_index(rtlsdr_dev_t *_dev, unsigned int index)
{
	int res = 0;
	int *gains;
	int count = rtlsdr_get_tuner_gains(_dev, NULL);

	if (count > 0 && (unsigned int)count > index) {
		gains = malloc(sizeof(int) * count);
		count = rtlsdr_get_tuner_gains(_dev, gains);
		res = rtlsdr_set_tuner_gain(_dev, gains[index]);
		free(gains);
	}

	return res;
}

static void *client_cmd_worker(void *arg)
{
	struct client_state *cl = (struct client_state *)arg;
	int left, received;
	fd_set readfds;
	struct command cmd = {0, 0};
	struct timeval tv = {1, 0};
	int r;
	uint32_t tmp;

	if (cl->read_only) {
		char discard[256];
		while (!do_exit && atomic_load(&cl->active)) {
			FD_ZERO(&readfds);
			FD_SET(cl->sock, &readfds);
			tv.tv_sec = 1;
			tv.tv_usec = 0;
			r = select(cl->sock + 1, &readfds, NULL, NULL, &tv);
			if (do_exit || !atomic_load(&cl->active))
				break;
			if (r > 0) {
				received = recv(cl->sock, discard, sizeof(discard), 0);
				if (received <= 0) {
					atomic_store(&cl->active, 0);
					break;
				}
			}
		}
		return NULL;
	}

	while (!do_exit && atomic_load(&cl->active)) {
		left = sizeof(cmd);
		while (left > 0) {
			FD_ZERO(&readfds);
			FD_SET(cl->sock, &readfds);
			tv.tv_sec = 1;
			tv.tv_usec = 0;
			r = select(cl->sock + 1, &readfds, NULL, NULL, &tv);

			if (do_exit || !atomic_load(&cl->active))
				goto cmd_exit;

			if (r > 0) {
				received = recv(cl->sock,
					(char *)&cmd + (sizeof(cmd) - left), left, 0);
				if (received <= 0) {
					fprintf(stderr, "client command recv error\n");
					atomic_store(&cl->active, 0);
					goto cmd_exit;
				}
				left -= received;
			}
		}

		pthread_mutex_lock(&dev_mutex);
		switch (cmd.cmd) {
		case 0x01:
			printf("set freq %u\n", ntohl(cmd.param));
			rtlsdr_set_center_freq(dev, ntohl(cmd.param));
			break;
		case 0x02:
			printf("set sample rate %u\n", ntohl(cmd.param));
			rtlsdr_set_sample_rate(dev, ntohl(cmd.param));
			break;
		case 0x03: {
			unsigned int mode = ntohl(cmd.param);
			printf("set gain mode %u\n", mode);
			if (rtlsdr_set_tuner_gain_mode(dev, (int)mode) == 0)
				gain_mode_state = mode ? 1 : 0;
			break;
		}
		case 0x04:
			printf("set gain %u\n", ntohl(cmd.param));
			rtlsdr_set_tuner_gain(dev, ntohl(cmd.param));
			break;
		case 0x05:
			printf("set freq correction %u\n", ntohl(cmd.param));
			rtlsdr_set_freq_correction(dev, (int)ntohl(cmd.param));
			break;
		case 0x06:
			tmp = ntohl(cmd.param);
			printf("set if stage %u gain %d\n", tmp >> 16, (short)(tmp & 0xffff));
			rtlsdr_set_tuner_if_gain(dev, tmp >> 16, (short)(tmp & 0xffff));
			break;
		case 0x07:
			printf("set test mode %u\n", ntohl(cmd.param));
			rtlsdr_set_testmode(dev, ntohl(cmd.param));
			break;
		case 0x08: {
			unsigned int on = ntohl(cmd.param);
			printf("set agc mode %u\n", on);
			if (rtlsdr_set_agc_mode(dev, (int)on) == 0)
				digital_agc_state = on ? 1 : 0;
			break;
		}
		case 0x09:
			printf("set direct sampling %u\n", ntohl(cmd.param));
			rtlsdr_set_direct_sampling(dev, ntohl(cmd.param));
			break;
		case 0x0a:
			printf("set offset tuning %u\n", ntohl(cmd.param));
			rtlsdr_set_offset_tuning(dev, ntohl(cmd.param));
			break;
		case 0x0b:
			printf("set rtl xtal %u\n", ntohl(cmd.param));
			rtlsdr_set_xtal_freq(dev, ntohl(cmd.param), 0);
			break;
		case 0x0c:
			printf("set tuner xtal %u\n", ntohl(cmd.param));
			rtlsdr_set_xtal_freq(dev, 0, ntohl(cmd.param));
			break;
		case 0x0d:
			printf("set tuner gain by index %u\n", ntohl(cmd.param));
			set_gain_by_index(dev, ntohl(cmd.param));
			break;
		case 0x0e: {
			unsigned int on = ntohl(cmd.param);
			printf("set bias tee %u\n", on);
			if (rtlsdr_set_bias_tee(dev, (int)on) == 0)
				bias_tee_state = on ? 1 : 0;
			break;
		}
		default:
			break;
		}
		pthread_mutex_unlock(&dev_mutex);
		cmd.cmd = 0xff;
	}

cmd_exit:
	return NULL;
}

/* ======================================================================
 * HTTP JSON API callbacks
 * ====================================================================== */

static void http_get_settings(void *ctx, struct rtl_tcp_settings *s,
			      int *gains, int max_gains, int *gain_count,
			      int *tuner_type)
{
	int count;
	int i;
	int active_clients = 0;
	int tmp[64];

	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	s->frequency = rtlsdr_get_center_freq(dev);
	s->sample_rate = rtlsdr_get_sample_rate(dev);
	s->gain = rtlsdr_get_tuner_gain(dev);
	s->gain_mode = gain_mode_state;
	s->digital_agc = digital_agc_state;
	s->direct_sampling = rtlsdr_get_direct_sampling(dev);
	s->ppm = rtlsdr_get_freq_correction(dev);
	s->bias_tee = bias_tee_state;
	*tuner_type = (int)rtlsdr_get_tuner_type(dev);
	pthread_mutex_lock(&clients_mutex);
	for (i = 0; i < max_clients; i++) {
		if (clients[i].state == CLIENT_ACTIVE &&
		    atomic_load(&clients[i].active))
			active_clients++;
	}
	s->clients = active_clients;
	s->max_clients = max_clients;
	s->control_port = control_port_state;
	s->readonly_port = readonly_port_state;
	s->http_port = http_port_state;
	pthread_mutex_unlock(&clients_mutex);

	count = rtlsdr_get_tuner_gains(dev, NULL);
	if (count < 0)
		count = 0;
	if (count > (int)(sizeof(tmp) / sizeof(tmp[0])))
		count = (int)(sizeof(tmp) / sizeof(tmp[0]));
	if (count > 0)
		count = rtlsdr_get_tuner_gains(dev, tmp);
	else
		count = 0;
	if (count < 0)
		count = 0;
	if (count > max_gains)
		count = max_gains;
	for (i = 0; i < count; i++)
		gains[i] = tmp[i];
	*gain_count = count;
	pthread_mutex_unlock(&dev_mutex);
}

static int http_set_frequency(void *ctx, uint32_t frequency)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_center_freq(dev, frequency);
	pthread_mutex_unlock(&dev_mutex);
	return r == -2 ? 0 : r;
}

static int http_set_sample_rate(void *ctx, uint32_t sample_rate)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_sample_rate(dev, sample_rate);
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static int http_set_gain(void *ctx, int gain)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_tuner_gain(dev, gain);
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static int http_set_gain_mode(void *ctx, int manual)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_tuner_gain_mode(dev, manual);
	if (r == 0)
		gain_mode_state = manual ? 1 : 0;
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static int http_set_digital_agc(void *ctx, int on)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_agc_mode(dev, on);
	if (r == 0)
		digital_agc_state = on ? 1 : 0;
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static int http_set_direct_sampling(void *ctx, int mode)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_direct_sampling(dev, mode);
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static int http_set_ppm(void *ctx, int ppm)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_freq_correction(dev, ppm);
	pthread_mutex_unlock(&dev_mutex);
	return r == -2 ? 0 : r;
}

static int http_set_bias_tee(void *ctx, int on)
{
	int r;
	(void)ctx;
	pthread_mutex_lock(&dev_mutex);
	r = rtlsdr_set_bias_tee(dev, on ? 1 : 0);
	if (r == 0)
		bias_tee_state = on ? 1 : 0;
	pthread_mutex_unlock(&dev_mutex);
	return r;
}

static const struct rtl_tcp_http_ops http_ops = {
	NULL,
	http_get_settings,
	http_set_frequency,
	http_set_sample_rate,
	http_set_gain,
	http_set_gain_mode,
	http_set_digital_agc,
	http_set_direct_sampling,
	http_set_ppm,
	http_set_bias_tee
};

/* ======================================================================
 * Client connection/disconnection
 * ====================================================================== */

static int add_client(SOCKET sock, int read_only)
{
	int i;
	int r;
	int total;
	dongle_info_t dongle_info;
	int nodelay = 1;
	int sndbuf = CLIENT_SNDBUF_SIZE;

	/* Set TCP_NODELAY for low-latency streaming and a larger send buffer */
	setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
		(const char *)&nodelay, sizeof(nodelay));
	setsockopt(sock, SOL_SOCKET, SO_SNDBUF,
		(const char *)&sndbuf, sizeof(sndbuf));

	/* Send dongle info header */
	memset(&dongle_info, 0, sizeof(dongle_info));
	memcpy(&dongle_info.magic, "RTL0", 4);

	r = rtlsdr_get_tuner_type(dev);
	if (r >= 0)
		dongle_info.tuner_type = htonl(r);

	r = rtlsdr_get_tuner_gains(dev, NULL);
	if (r >= 0)
		dongle_info.tuner_gain_count = htonl(r);

	if (send_all(sock, &dongle_info, sizeof(dongle_info)) < 0) {
		fprintf(stderr, "failed to send dongle info to new client\n");
		closesocket(sock);
		return -1;
	}

	pthread_mutex_lock(&clients_mutex);

	if (client_count >= max_clients) {
		pthread_mutex_unlock(&clients_mutex);
		fprintf(stderr, "max clients reached (%d), rejecting connection\n", max_clients);
		closesocket(sock);
		return -1;
	}

	/* Find a free slot */
	for (i = 0; i < max_clients; i++) {
		if (clients[i].state == CLIENT_FREE)
			break;
	}

	if (i >= max_clients) {
		pthread_mutex_unlock(&clients_mutex);
		closesocket(sock);
		return -1;
	}

	clients[i].sock = sock;
	atomic_store(&clients[i].active, 1);
	clients[i].state = CLIENT_ACTIVE;
	clients[i].read_only = read_only;
	clients[i].overflows = 0;
	/* Start reading from current write position (no backfill) */
	clients[i].read_pos = atomic_load_explicit(&ring.write_pos, memory_order_acquire);
	clients[i].read_off = 0;

	client_count++;
	total = client_count;
	pthread_mutex_unlock(&clients_mutex);

	/* Launch send and command threads for this client */
	if (pthread_create(&clients[i].send_thread, NULL, client_send_worker, &clients[i]) != 0) {
		pthread_mutex_lock(&clients_mutex);
		clients[i].state = CLIENT_FREE;
		clients[i].sock = -1;
		atomic_store(&clients[i].active, 0);
		client_count--;
		pthread_mutex_unlock(&clients_mutex);
		closesocket(sock);
		fprintf(stderr, "failed to start client send thread\n");
		return -1;
	}
	if (pthread_create(&clients[i].cmd_thread, NULL, client_cmd_worker, &clients[i]) != 0) {
		atomic_store(&clients[i].active, 0);
		pthread_mutex_lock(&data_mutex);
		pthread_cond_broadcast(&data_cond);
		pthread_mutex_unlock(&data_mutex);
		pthread_join(clients[i].send_thread, NULL);
		pthread_mutex_lock(&clients_mutex);
		clients[i].state = CLIENT_FREE;
		clients[i].sock = -1;
		client_count--;
		pthread_mutex_unlock(&clients_mutex);
		closesocket(sock);
		fprintf(stderr, "failed to start client command thread\n");
		return -1;
	}

	printf("client %d connected%s (total: %d)\n", i,
	       read_only ? " [read-only]" : "", total);
	return i;
}

static void remove_client(int idx)
{
	SOCKET sock;
	pthread_t send_thread;
	pthread_t cmd_thread;
	int total;

	if (idx < 0 || idx >= max_clients)
		return;

	pthread_mutex_lock(&clients_mutex);
	if (clients[idx].state != CLIENT_ACTIVE) {
		pthread_mutex_unlock(&clients_mutex);
		return;
	}
	clients[idx].state = CLIENT_CLOSING;
	atomic_store(&clients[idx].active, 0);
	sock = clients[idx].sock;
	send_thread = clients[idx].send_thread;
	cmd_thread = clients[idx].cmd_thread;
	pthread_mutex_unlock(&clients_mutex);

	/* Wake the send thread so it can exit */
	pthread_mutex_lock(&data_mutex);
	pthread_cond_broadcast(&data_cond);
	pthread_mutex_unlock(&data_mutex);

	pthread_join(send_thread, NULL);
	pthread_join(cmd_thread, NULL);

	closesocket(sock);

	pthread_mutex_lock(&clients_mutex);
	clients[idx].sock = -1;
	clients[idx].state = CLIENT_FREE;
	client_count--;
	total = client_count;
	pthread_mutex_unlock(&clients_mutex);

	printf("client %d disconnected (total: %d)\n", idx, total);
}

/* ======================================================================
 * Stale client reaper thread
 * ====================================================================== */

static void *reaper_thread(void *arg)
{
	(void)arg;
	int i;

	while (!do_exit) {
		/* Reclaim dead client slots promptly */
#ifdef _WIN32
		Sleep(250);
#else
		struct timespec ts = {0, 250 * 1000 * 1000};
		nanosleep(&ts, NULL);
#endif

		/* Clean up clients that marked themselves inactive */
		for (i = 0; i < max_clients; i++) {
			int dead;
			pthread_mutex_lock(&clients_mutex);
			dead = (clients[i].state == CLIENT_ACTIVE &&
				!atomic_load(&clients[i].active));
			pthread_mutex_unlock(&clients_mutex);
			if (dead)
				remove_client(i);
		}
	}
	return NULL;
}

/* ======================================================================
 * Async USB reader thread (wraps blocking rtlsdr_read_async)
 * ====================================================================== */

struct async_config {
	uint32_t num;
	uint32_t len;
};

static void *async_reader_thread(void *arg)
{
	struct async_config *cfg = (struct async_config *)arg;
	rtlsdr_read_async(dev, rtlsdr_callback, NULL, cfg->num, cfg->len);
	return NULL;
}

/* ======================================================================
 * Usage
 * ====================================================================== */

void usage(void)
{
	printf("rtl_tcp, an I/Q spectrum server for RTL2832 based DVB-T receivers\n\n");
	printf("Usage:\t[-a listen address]\n");
	printf("\t[-p listen port (default: %s)]\n", DEFAULT_PORT_STR);
	printf("\t[-r read-only IQ stream port, commands ignored (default: %s, 0 disables)]\n",
	       DEFAULT_RO_PORT_STR);
	printf("\t[-f frequency to tune to [Hz]]\n");
	printf("\t[-g gain (default: 0 for auto)]\n");
	printf("\t[-s samplerate in Hz (default: %d Hz)]\n", DEFAULT_SAMPLE_RATE_HZ);
	printf("\t[-b number of USB buffers (default: 15, set by library)]\n");
	printf("\t[-L USB transfer buffer length in bytes, multiple of 512, max %u (default: %u)]\n",
	       RING_SLOT_SIZE, DEFAULT_XFER_BUF_LEN);
	printf("\t[-n ring buffer slots, rounded up to power of two (default: %u)]\n",
	       DEFAULT_RING_SLOT_COUNT);
	printf("\t[-d device index or serial (default: 0)]\n");
	printf("\t[-P ppm_error (default: 0)]\n");
	printf("\t[-A enable RTL2832 digital AGC (default: off)]\n");
	printf("\t[-T enable bias-T on GPIO PIN 0 (works for rtl-sdr.com v3 dongles)]\n");
	printf("\t[-D enable direct sampling (default: off)]\n");
	printf("\t[-c max clients (default: %d)]\n", DEFAULT_MAX_CLIENTS);
	printf("\t[-w HTTP control port (default: %s, 0 disables)]\n",
	       DEFAULT_HTTP_PORT_STR);
	exit(1);
}

/* ======================================================================
 * Main
 * ====================================================================== */

int main(int argc, char **argv)
{
	int r, opt, i;
	char *addr = "127.0.0.1";
	const char *port = DEFAULT_PORT_STR;
	const char *ro_port = DEFAULT_RO_PORT_STR;
	const char *web_port = DEFAULT_HTTP_PORT_STR;
	struct rtl_tcp_http_server *http_server = NULL;
	uint32_t frequency = 100000000, samp_rate = DEFAULT_SAMPLE_RATE_HZ;
	struct sockaddr_storage local, remote;
	struct addrinfo *ai;
	struct addrinfo *aiHead;
	struct addrinfo hints = { 0 };
	char hostinfo[NI_MAXHOST];
	char portinfo[NI_MAXSERV];
	char remhostinfo[NI_MAXHOST];
	char remportinfo[NI_MAXSERV];
	int aiErr;
	uint32_t buf_num = 0;
	uint32_t xfer_buf_len = DEFAULT_XFER_BUF_LEN;
	unsigned int ring_slots = DEFAULT_RING_SLOT_COUNT;
	struct async_config async_cfg;
	int dev_index = 0;
	int dev_given = 0;
	int gain = 0;
	int ppm_error = 0;
	int enable_digital_agc = 0;
	int direct_sampling = 0;
	struct timeval tv = {1, 0};
	SOCKET listensocket = 0;
	SOCKET ro_listensocket = SOCKET_INVALID;
	int ro_enabled = 0;
	socklen_t rlen;
	fd_set readfds;
	pthread_t reaper_tid;
#ifdef _WIN32
	u_long blockmode = 1;
	WSADATA wsd;
	i = WSAStartup(MAKEWORD(2, 2), &wsd);
#else
	struct sigaction sigact, sigign;
#endif

	/* Initialize client slots */
	memset(clients, 0, sizeof(clients));
	for (i = 0; i < DEFAULT_MAX_CLIENTS; i++) {
		clients[i].sock = -1;
		atomic_store(&clients[i].active, 0);
		clients[i].state = CLIENT_FREE;
	}

	while ((opt = getopt(argc, argv, "a:p:r:f:g:s:b:L:n:d:P:TADc:w:")) != -1) {
		switch (opt) {
		case 'd':
			dev_index = verbose_device_search(optarg);
			dev_given = 1;
			break;
		case 'f':
			frequency = (uint32_t)atofs(optarg);
			break;
		case 'g':
			gain = (int)(atof(optarg) * 10); /* tenths of a dB */
			break;
		case 's':
			samp_rate = (uint32_t)atofs(optarg);
			break;
		case 'a':
			addr = strdup(optarg);
			break;
		case 'p':
			port = strdup(optarg);
			break;
		case 'r':
			ro_port = strdup(optarg);
			break;
		case 'b': {
			int v = atoi(optarg);
			if (v > 0)
				buf_num = (uint32_t)v;
			break;
		}
		case 'L':
			xfer_buf_len = (uint32_t)strtoul(optarg, NULL, 0);
			if (xfer_buf_len == 0 || xfer_buf_len % 512 != 0 ||
			    xfer_buf_len > RING_SLOT_SIZE) {
				fprintf(stderr,
					"Invalid USB buffer length %s (must be a multiple of 512 and <= %u)\n",
					optarg, RING_SLOT_SIZE);
				exit(1);
			}
			break;
		case 'n': {
			int v = atoi(optarg);
			if (v > 0)
				ring_slots = (unsigned int)v;
			break;
		}
		case 'P':
			ppm_error = atoi(optarg);
			break;
		case 'T':
			enable_biastee = 1;
			break;
		case 'A':
			enable_digital_agc = 1;
			break;
		case 'D':
			direct_sampling = 1;
			break;
		case 'c':
			max_clients = atoi(optarg);
			if (max_clients < 1) max_clients = 1;
			if (max_clients > DEFAULT_MAX_CLIENTS) max_clients = DEFAULT_MAX_CLIENTS;
			break;
		case 'w':
			web_port = strdup(optarg);
			break;
		default:
			usage();
			break;
		}
	}

	if (argc < optind)
		usage();

	control_port_state = atoi(port);
	readonly_port_state = (ro_port && strcmp(ro_port, "0") != 0) ?
		atoi(ro_port) : 0;
	http_port_state = (web_port && strcmp(web_port, "0") != 0) ?
		atoi(web_port) : 0;

	if (!dev_given) {
		dev_index = verbose_device_search("0");
	}

	if (dev_index < 0) {
		exit(1);
	}

	rtlsdr_open(&dev, (uint32_t)dev_index);
	if (NULL == dev) {
		fprintf(stderr, "Failed to open rtlsdr device #%d.\n", dev_index);
		exit(1);
	}

#ifndef _WIN32
	sigact.sa_handler = sighandler;
	sigemptyset(&sigact.sa_mask);
	sigact.sa_flags = 0;
	sigign.sa_handler = SIG_IGN;
	sigaction(SIGINT, &sigact, NULL);
	sigaction(SIGTERM, &sigact, NULL);
	sigaction(SIGQUIT, &sigact, NULL);
	sigaction(SIGPIPE, &sigign, NULL);
#else
	SetConsoleCtrlHandler((PHANDLER_ROUTINE)sighandler, TRUE);
#endif

	/* Set direct sampling */
	if (direct_sampling)
		verbose_direct_sampling(dev, 2);

	/* Set the tuner error */
	verbose_ppm_set(dev, ppm_error);

	/* Set the sample rate */
	r = rtlsdr_set_sample_rate(dev, samp_rate);
	if (r < 0)
		fprintf(stderr, "WARNING: Failed to set sample rate.\n");

	/* Set the frequency */
	r = rtlsdr_set_center_freq(dev, frequency);
	if (r < 0)
		fprintf(stderr, "WARNING: Failed to set center freq.\n");
	else
		fprintf(stderr, "Tuned to %u Hz.\n", frequency);

	if (0 == gain) {
		/* Enable automatic gain */
		r = rtlsdr_set_tuner_gain_mode(dev, 0);
		if (r < 0)
			fprintf(stderr, "WARNING: Failed to enable automatic gain.\n");
		gain_mode_state = 0;
	} else {
		/* Enable manual gain */
		r = rtlsdr_set_tuner_gain_mode(dev, 1);
		if (r < 0)
			fprintf(stderr, "WARNING: Failed to enable manual gain.\n");
		gain_mode_state = 1;

		/* Set the tuner gain */
		r = rtlsdr_set_tuner_gain(dev, gain);
		if (r < 0)
			fprintf(stderr, "WARNING: Failed to set tuner gain.\n");
		else
			fprintf(stderr, "Tuner gain set to %f dB.\n", gain / 10.0);
	}

	if (enable_digital_agc) {
		r = rtlsdr_set_agc_mode(dev, 1);
		if (r < 0) {
			fprintf(stderr, "WARNING: Failed to enable RTL2832 digital AGC.\n");
			digital_agc_state = 0;
		} else {
			digital_agc_state = 1;
		}
	} else {
		digital_agc_state = 0;
	}

	rtlsdr_set_bias_tee(dev, enable_biastee);
	bias_tee_state = enable_biastee ? 1 : 0;
	if (enable_biastee)
		fprintf(stderr, "activated bias-T on GPIO PIN 0\n");

	/* Reset endpoint before we start reading from it (mandatory) */
	r = rtlsdr_reset_buffer(dev);
	if (r < 0)
		fprintf(stderr, "WARNING: Failed to reset buffers.\n");

	/* Initialize synchronization primitives (no duplicates!) */
	pthread_mutex_init(&data_mutex, NULL);
	pthread_cond_init(&data_cond, NULL);

	/* Initialize ring buffer */
	if (ring_init(&ring, ring_slots) < 0) {
		fprintf(stderr, "Failed to allocate ring buffer (%u x %d = %zu bytes)\n",
			ring.slot_count, RING_SLOT_SIZE,
			(size_t)ring.slot_count * RING_SLOT_SIZE);
		rtlsdr_close(dev);
		exit(1);
	}
	fprintf(stderr, "Ring buffer: %u slots x %u KB = %zu MB\n",
		ring.slot_count, RING_SLOT_SIZE / 1024,
		(size_t)ring.slot_count * RING_SLOT_SIZE / (1024 * 1024));
	fprintf(stderr, "USB transfers: %u buffers x %u bytes, client send buffer: %d KB\n",
		buf_num ? buf_num : 15u, xfer_buf_len,
		CLIENT_SNDBUF_SIZE / 1024);

	/* Set up listening socket */
	hints.ai_flags = AI_PASSIVE;
	hints.ai_family = PF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;

	if ((aiErr = getaddrinfo(addr, port, &hints, &aiHead)) != 0) {
		fprintf(stderr, "local address %s ERROR - %s.\n",
			addr, gai_strerror(aiErr));
		ring_destroy(&ring);
		rtlsdr_close(dev);
		return -1;
	}
	memcpy(&local, aiHead->ai_addr, aiHead->ai_addrlen);

	for (ai = aiHead; ai != NULL; ai = ai->ai_next) {
		aiErr = getnameinfo((struct sockaddr *)ai->ai_addr, ai->ai_addrlen,
				    hostinfo, NI_MAXHOST,
				    portinfo, NI_MAXSERV, NI_NUMERICSERV | NI_NUMERICHOST);
		if (aiErr)
			fprintf(stderr, "getnameinfo ERROR - %s.\n", hostinfo);

		listensocket = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (listensocket < 0)
			continue;

		r = 1;
		setsockopt(listensocket, SOL_SOCKET, SO_REUSEADDR, (char *)&r, sizeof(int));

		if (bind(listensocket, (struct sockaddr *)&local, aiHead->ai_addrlen))
			fprintf(stderr, "rtl_tcp bind error: %s\n", strerror(errno));
		else
			break;
	}

	freeaddrinfo(aiHead);

#ifdef _WIN32
	{
		u_long blockmode = 1;
		ioctlsocket(listensocket, FIONBIO, &blockmode);
	}
#else
	r = fcntl(listensocket, F_GETFL, 0);
	r = fcntl(listensocket, F_SETFL, r | O_NONBLOCK);
#endif

	listen(listensocket, max_clients);

	printf("rtl_tcp: listening on %s:%s (max %d clients)\n", hostinfo, portinfo, max_clients);
	printf("Use the device argument 'rtl_tcp=%s:%s' in OsmoSDR "
	       "(gr-osmosdr) source\n"
	       "to receive samples in GRC and control "
	       "rtl_tcp parameters (frequency, gain, ...).\n",
	       hostinfo, portinfo);

	if (ro_port && strcmp(ro_port, "0") != 0) {
		ro_listensocket = SOCKET_INVALID;
		if ((aiErr = getaddrinfo(addr, ro_port, &hints, &aiHead)) != 0) {
			fprintf(stderr, "WARNING: read-only IQ port %s ERROR - %s.\n",
				ro_port, gai_strerror(aiErr));
		} else {
			for (ai = aiHead; ai != NULL; ai = ai->ai_next) {
				ro_listensocket = socket(ai->ai_family, ai->ai_socktype,
							 ai->ai_protocol);
				if (ro_listensocket == SOCKET_INVALID)
					continue;
				r = 1;
				setsockopt(ro_listensocket, SOL_SOCKET, SO_REUSEADDR,
					   (char *)&r, sizeof(int));
				if (bind(ro_listensocket, ai->ai_addr, ai->ai_addrlen) == 0)
					break;
				closesocket(ro_listensocket);
				ro_listensocket = SOCKET_INVALID;
			}
			freeaddrinfo(aiHead);
		}
		if (ro_listensocket != SOCKET_INVALID) {
#ifdef _WIN32
			{
				u_long ro_blockmode = 1;
				ioctlsocket(ro_listensocket, FIONBIO, &ro_blockmode);
			}
#else
			r = fcntl(ro_listensocket, F_GETFL, 0);
			r = fcntl(ro_listensocket, F_SETFL, r | O_NONBLOCK);
#endif
			listen(ro_listensocket, max_clients);
			ro_enabled = 1;
			printf("rtl_tcp: read-only IQ stream on %s:%s (commands ignored)\n",
			       addr, ro_port);
		} else {
			fprintf(stderr, "WARNING: failed to bind read-only IQ port %s:%s: %s\n",
				addr, ro_port, strerror(errno));
		}
	}

	if (web_port && strcmp(web_port, "0") != 0) {
		char http_err[256];
		http_server = rtl_tcp_http_start(addr, web_port, &http_ops,
						&do_exit, http_err, sizeof(http_err));
		if (!http_server)
			fprintf(stderr, "WARNING: failed to start web control on %s:%s: %s\n",
				addr, web_port, http_err);
	}

	/* Start the reaper thread for cleaning up dead clients */
	pthread_create(&reaper_tid, NULL, reaper_thread, NULL);

	/* Start async USB reading in a separate thread so we can accept connections */
	pthread_t async_thread;
	async_cfg.num = buf_num;
	async_cfg.len = xfer_buf_len;
	pthread_create(&async_thread, NULL, async_reader_thread, &async_cfg);

	/* Accept loop: continuously accept new clients */
	while (!do_exit) {
		SOCKET client_sock;
		SOCKET maxfd = listensocket;
		FD_ZERO(&readfds);
		FD_SET(listensocket, &readfds);
		if (ro_enabled) {
			FD_SET(ro_listensocket, &readfds);
			if (ro_listensocket > maxfd)
				maxfd = ro_listensocket;
		}
		tv.tv_sec = 1;
		tv.tv_usec = 0;

		r = select((int)maxfd + 1, &readfds, NULL, NULL, &tv);
		if (do_exit)
			break;
		if (r <= 0)
			continue;

		if (FD_ISSET(listensocket, &readfds)) {
			rlen = sizeof(remote);
			client_sock = accept(listensocket, (struct sockaddr *)&remote, &rlen);
			if (client_sock != SOCKET_ERROR && client_sock != SOCKET_INVALID) {
				getnameinfo((struct sockaddr *)&remote, rlen,
					    remhostinfo, NI_MAXHOST,
					    remportinfo, NI_MAXSERV, NI_NUMERICSERV);
				printf("client connecting: %s:%s\n", remhostinfo, remportinfo);
				add_client(client_sock, 0);
			}
		}

		if (ro_enabled && FD_ISSET(ro_listensocket, &readfds)) {
			rlen = sizeof(remote);
			client_sock = accept(ro_listensocket, (struct sockaddr *)&remote, &rlen);
			if (client_sock != SOCKET_ERROR && client_sock != SOCKET_INVALID) {
				getnameinfo((struct sockaddr *)&remote, rlen,
					    remhostinfo, NI_MAXHOST,
					    remportinfo, NI_MAXSERV, NI_NUMERICSERV);
				printf("client connecting (read-only): %s:%s\n",
				       remhostinfo, remportinfo);
				add_client(client_sock, 1);
			}
		}
	}

	/* Shutdown: cancel async reading */
	rtlsdr_cancel_async(dev);
	pthread_join(async_thread, NULL);

	if (http_server) {
		rtl_tcp_http_stop(http_server);
		http_server = NULL;
	}

	/* Disconnect all clients */
	for (i = 0; i < max_clients; i++) {
		int active_slot;
		pthread_mutex_lock(&clients_mutex);
		active_slot = (clients[i].state == CLIENT_ACTIVE);
		pthread_mutex_unlock(&clients_mutex);
		if (active_slot)
			remove_client(i);
	}

	pthread_join(reaper_tid, NULL);

	ring_destroy(&ring);
	rtlsdr_close(dev);
	if (ro_enabled)
		closesocket(ro_listensocket);
	closesocket(listensocket);

#ifdef _WIN32
	WSACleanup();
#endif

	printf("bye!\n");
	return 0;
}
