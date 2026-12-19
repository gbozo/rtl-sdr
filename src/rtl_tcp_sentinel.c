/*
 * rtl_tcp_sentinel — multi-dongle supervisor and aggregated web control.
 *
 * Spawns one rtl_tcp child per [section] in a single configuration file,
 * supervising/restarting them, and exposes one HTTP API/UI that proxies
 * per-instance control over each child's Unix control socket.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>

#include "rtl_tcp_sentinel_page.h"

#define SENTINEL_MAX_INSTANCES 32
#define SENTINEL_MAX_CONF_LINE 1024
#define SENTINEL_MAX_REQUEST 16384
#define SENTINEL_MAX_BODY 8192
#define SENTINEL_MAX_RESPONSE 131072
#define SENTINEL_PROXY_TIMEOUT 3

static volatile sig_atomic_t do_exit = 0;

struct sentinel_instance {
	char name[64];
	char socket_path[108];
	char conf_path[512];
	char *child_conf;
	size_t child_conf_len;
	size_t child_conf_cap;
	int enabled;
	int has_socket;
	int has_address;
	int has_http_port;
	pid_t pid;
	time_t next_restart;
};

struct sentinel_config {
	char address[128];
	int http_port;
	char rtl_tcp_bin[512];
	char socket_dir[512];
	int restart_delay;
	struct sentinel_instance instances[SENTINEL_MAX_INSTANCES];
	int instance_count;
};

struct http_result {
	int status;
	char content_type[128];
	char *body;
	size_t body_len;
};

static void sighandler(int signum)
{
	(void)signum;
	do_exit = 1;
}

static char *trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	end = s + strlen(s);
	while (end > s &&
	       (end[-1] == ' ' || end[-1] == '\t' ||
		end[-1] == '\r' || end[-1] == '\n'))
		end--;
	*end = '\0';
	return s;
}

static void lower_key(char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c >= 'A' && c <= 'Z')
			c = (unsigned char)(c - 'A' + 'a');
		if (c == '-')
			c = '_';
		*s = (char)c;
	}
}

static int parse_int_range(const char *value, long min, long max, long *out)
{
	char *end = NULL;
	long v;

	errno = 0;
	v = strtol(value, &end, 10);
	if (end == value || *end != '\0' || errno == ERANGE ||
	    v < min || v > max)
		return -1;
	*out = v;
	return 0;
}

static int parse_bool(const char *value, int *out)
{
	char buf[32];
	size_t i;

	if (strlen(value) >= sizeof(buf))
		return -1;
	for (i = 0; value[i] && i < sizeof(buf) - 1; i++)
		buf[i] = (char)tolower((unsigned char)value[i]);
	buf[i] = '\0';
	if (strcmp(buf, "true") == 0 || strcmp(buf, "on") == 0 ||
	    strcmp(buf, "yes") == 0 || strcmp(buf, "1") == 0) {
		*out = 1;
		return 0;
	}
	if (strcmp(buf, "false") == 0 || strcmp(buf, "off") == 0 ||
	    strcmp(buf, "no") == 0 || strcmp(buf, "0") == 0) {
		*out = 0;
		return 0;
	}
	return -1;
}

static int valid_instance_name(const char *name)
{
	const char *p;

	if (!name || !*name || strlen(name) >= 64)
		return 0;
	for (p = name; *p; p++) {
		if (!isalnum((unsigned char)*p) &&
		    *p != '_' && *p != '-' && *p != '.')
			return 0;
	}
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return 0;
	return 1;
}

static int append_child_conf(struct sentinel_instance *inst,
			     const char *text, size_t len)
{
	if (inst->child_conf_len + len + 1 > inst->child_conf_cap) {
		size_t cap = inst->child_conf_cap ? inst->child_conf_cap : 1024;
		char *buf;

		while (cap < inst->child_conf_len + len + 1)
			cap *= 2;
		buf = (char *)realloc(inst->child_conf, cap);
		if (!buf)
			return -1;
		inst->child_conf = buf;
		inst->child_conf_cap = cap;
	}
	memcpy(inst->child_conf + inst->child_conf_len, text, len);
	inst->child_conf_len += len;
	inst->child_conf[inst->child_conf_len] = '\0';
	return 0;
}

static int append_child_conf_line(struct sentinel_instance *inst,
				  const char *line)
{
	if (append_child_conf(inst, line, strlen(line)) < 0)
		return -1;
	return append_child_conf(inst, "\n", 1);
}

static int append_child_conf_kv(struct sentinel_instance *inst,
				const char *key, const char *value)
{
	char buf[640];
	int n = snprintf(buf, sizeof(buf), "%s = %s\n", key, value);

	if (n < 0 || (size_t)n >= sizeof(buf))
		return -1;
	return append_child_conf(inst, buf, (size_t)n);
}

static int mkdir_p(const char *path)
{
	char buf[512];
	char *p;
	size_t len = strlen(path);

	if (len == 0 || len >= sizeof(buf))
		return -1;
	memcpy(buf, path, len + 1);
	for (p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(buf, 0755) < 0 && errno != EEXIST)
				return -1;
			*p = '/';
		}
	}
	if (mkdir(buf, 0755) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

static struct sentinel_instance *find_instance(struct sentinel_config *cfg,
					       const char *name)
{
	int i;

	for (i = 0; i < cfg->instance_count; i++) {
		if (strcmp(cfg->instances[i].name, name) == 0)
			return &cfg->instances[i];
	}
	return NULL;
}

static int load_sentinel_config(const char *path, struct sentinel_config *cfg)
{
	FILE *f;
	char line[SENTINEL_MAX_CONF_LINE];
	int line_no = 0;
	int cur = -1; /* -1 global, >=0 instance index */

	memset(cfg, 0, sizeof(*cfg));
	snprintf(cfg->address, sizeof(cfg->address), "127.0.0.1");
	cfg->http_port = 8090;
	snprintf(cfg->rtl_tcp_bin, sizeof(cfg->rtl_tcp_bin), "rtl_tcp");
	snprintf(cfg->socket_dir, sizeof(cfg->socket_dir),
		 "/tmp/rtl_tcp_sentinel");
	cfg->restart_delay = 2;

	f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to open config %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	while (fgets(line, sizeof(line), f)) {
		char *p;
		char *key;
		char *value;
		char *eq;
		char original_line[SENTINEL_MAX_CONF_LINE];
		long iv;

		line_no++;
		if (strlen(line) == sizeof(line) - 1 && line[sizeof(line) - 2] != '\n') {
			fprintf(stderr, "%s:%d: line too long\n", path, line_no);
			fclose(f);
			return -1;
		}
		p = trim(line);
		if (*p == '\0' || *p == '#' || *p == ';')
			continue;
		snprintf(original_line, sizeof(original_line), "%s", p);

		if (*p == '[') {
			char *close = strchr(p, ']');
			char *name;
			if (!close) {
				fprintf(stderr, "%s:%d: missing ']'\n", path, line_no);
				fclose(f);
				return -1;
			}
			*close = '\0';
			name = trim(p + 1);
			if (*name == '\0') {
				fprintf(stderr, "%s:%d: empty section name\n",
					path, line_no);
				fclose(f);
				return -1;
			}
			if (strcmp(name, "global") == 0 ||
			    strcmp(name, "sentinel") == 0) {
				cur = -1;
				continue;
			}
			if (!valid_instance_name(name)) {
				fprintf(stderr, "%s:%d: invalid instance name '%s'\n",
					path, line_no, name);
				fclose(f);
				return -1;
			}
			if (find_instance(cfg, name)) {
				fprintf(stderr, "%s:%d: duplicate instance '%s'\n",
					path, line_no, name);
				fclose(f);
				return -1;
			}
			if (cfg->instance_count >= SENTINEL_MAX_INSTANCES) {
				fprintf(stderr, "%s:%d: too many instances (max %d)\n",
					path, line_no, SENTINEL_MAX_INSTANCES);
				fclose(f);
				return -1;
			}
			cur = cfg->instance_count++;
			memset(&cfg->instances[cur], 0, sizeof(cfg->instances[cur]));
			snprintf(cfg->instances[cur].name,
				 sizeof(cfg->instances[cur].name), "%s", name);
			cfg->instances[cur].enabled = 1;
			continue;
		}

		eq = strchr(p, '=');
		if (eq) {
			*eq = '\0';
			key = p;
			value = eq + 1;
		} else {
			char *q = p;
			while (*q && !isspace((unsigned char)*q))
				q++;
			key = p;
			if (!*q) {
				fprintf(stderr, "%s:%d: expected key = value\n",
					path, line_no);
				fclose(f);
				return -1;
			}
			*q = '\0';
			value = q + 1;
		}
		key = trim(key);
		value = trim(value);
		if (*key == '\0' || *value == '\0') {
			fprintf(stderr, "%s:%d: expected key = value\n",
				path, line_no);
			fclose(f);
			return -1;
		}
		lower_key(key);

		if (cur < 0) {
			if (strcmp(key, "address") == 0 ||
			    strcmp(key, "listen_address") == 0 ||
			    strcmp(key, "listen") == 0) {
				snprintf(cfg->address, sizeof(cfg->address), "%s", value);
			} else if (strcmp(key, "http_port") == 0 ||
				   strcmp(key, "web_port") == 0) {
				if (parse_int_range(value, 1, 65535, &iv) < 0) {
					fprintf(stderr, "%s:%d: invalid http_port: %s\n",
						path, line_no, value);
					fclose(f);
					return -1;
				}
				cfg->http_port = (int)iv;
			} else if (strcmp(key, "rtl_tcp") == 0 ||
				   strcmp(key, "rtl_tcp_bin") == 0 ||
				   strcmp(key, "binary") == 0) {
				snprintf(cfg->rtl_tcp_bin, sizeof(cfg->rtl_tcp_bin),
					 "%s", value);
			} else if (strcmp(key, "socket_dir") == 0 ||
				   strcmp(key, "runtime_dir") == 0) {
				snprintf(cfg->socket_dir, sizeof(cfg->socket_dir),
					 "%s", value);
			} else if (strcmp(key, "restart_delay") == 0) {
				if (parse_int_range(value, 0, 3600, &iv) < 0) {
					fprintf(stderr, "%s:%d: invalid restart_delay: %s\n",
						path, line_no, value);
					fclose(f);
					return -1;
				}
				cfg->restart_delay = (int)iv;
			} else {
				fprintf(stderr, "%s:%d: unknown global option: %s\n",
					path, line_no, key);
				fclose(f);
				return -1;
			}
			continue;
		}

		{
			struct sentinel_instance *inst = &cfg->instances[cur];

			if (strcmp(key, "enabled") == 0) {
				int b;
				if (parse_bool(value, &b) < 0) {
					fprintf(stderr, "%s:%d: invalid enabled: %s\n",
						path, line_no, value);
					fclose(f);
					return -1;
				}
				inst->enabled = b;
			} else if (strcmp(key, "socket") == 0 ||
				   strcmp(key, "control_socket") == 0 ||
				   strcmp(key, "unix_socket") == 0) {
				if (value[0] == '/') {
					snprintf(inst->socket_path,
						 sizeof(inst->socket_path),
						 "%s", value);
				} else {
					snprintf(inst->socket_path,
						 sizeof(inst->socket_path),
						 "%s/%s", cfg->socket_dir, value);
				}
				inst->has_socket = 1;
			} else if (strcmp(key, "address") == 0 ||
				   strcmp(key, "listen_address") == 0 ||
				   strcmp(key, "listen") == 0) {
				inst->has_address = 1;
				if (append_child_conf_line(inst, original_line) < 0) {
					fprintf(stderr, "%s:%d: out of memory\n",
						path, line_no);
					fclose(f);
					return -1;
				}
			} else if (strcmp(key, "http_port") == 0 ||
				   strcmp(key, "web_port") == 0) {
				inst->has_http_port = 1;
				if (append_child_conf_line(inst, original_line) < 0) {
					fprintf(stderr, "%s:%d: out of memory\n",
						path, line_no);
					fclose(f);
					return -1;
				}
			} else {
				if (append_child_conf_line(inst, original_line) < 0) {
					fprintf(stderr, "%s:%d: out of memory\n",
						path, line_no);
					fclose(f);
					return -1;
				}
			}
		}
	}
	if (ferror(f)) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to read %s: %s\n",
			path, strerror(errno));
		fclose(f);
		return -1;
	}
	fclose(f);

	if (cfg->instance_count == 0) {
		fprintf(stderr, "rtl_tcp_sentinel: no [instance] sections in %s\n", path);
		return -1;
	}

	if (mkdir_p(cfg->socket_dir) < 0) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to create socket_dir %s: %s\n",
			cfg->socket_dir, strerror(errno));
		return -1;
	}

	{
		int i;
		for (i = 0; i < cfg->instance_count; i++) {
			struct sentinel_instance *inst = &cfg->instances[i];

			if (!inst->has_socket) {
				int n = snprintf(inst->socket_path,
						 sizeof(inst->socket_path),
						 "%s/%s.sock",
						 cfg->socket_dir, inst->name);
				if (n < 0 || (size_t)n >= sizeof(inst->socket_path)) {
					fprintf(stderr,
						"rtl_tcp_sentinel: socket path too long for %s\n",
						inst->name);
					return -1;
				}
			}
			if (strlen(inst->socket_path) >=
			    sizeof(((struct sockaddr_un *)0)->sun_path)) {
				fprintf(stderr,
					"rtl_tcp_sentinel: socket path too long for %s\n",
					inst->name);
				return -1;
			}
			{
				int n = snprintf(inst->conf_path,
						 sizeof(inst->conf_path),
						 "%s/%s.conf",
						 cfg->socket_dir, inst->name);
				if (n < 0 || (size_t)n >= sizeof(inst->conf_path)) {
					fprintf(stderr,
						"rtl_tcp_sentinel: config path too long for %s\n",
						inst->name);
					return -1;
				}
			}
			if (!inst->has_address &&
			    append_child_conf_kv(inst, "address", cfg->address) < 0) {
				fprintf(stderr, "rtl_tcp_sentinel: out of memory\n");
				return -1;
			}
			if (!inst->has_http_port &&
			    append_child_conf_kv(inst, "http_port", "0") < 0) {
				fprintf(stderr, "rtl_tcp_sentinel: out of memory\n");
				return -1;
			}
			if (append_child_conf_kv(inst, "control_socket",
						 inst->socket_path) < 0) {
				fprintf(stderr, "rtl_tcp_sentinel: out of memory\n");
				return -1;
			}
		}
	}
	return 0;
}

static int write_instance_config(const struct sentinel_instance *inst)
{
	FILE *f = fopen(inst->conf_path, "w");
	size_t written;

	if (!f) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to write %s: %s\n",
			inst->conf_path, strerror(errno));
		return -1;
	}
	written = fwrite(inst->child_conf, 1, inst->child_conf_len, f);
	if (written != inst->child_conf_len || fclose(f) != 0) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to write %s\n",
			inst->conf_path);
		return -1;
	}
	chmod(inst->conf_path, 0600);
	return 0;
}

static int spawn_instance(const struct sentinel_config *cfg,
			  struct sentinel_instance *inst)
{
	pid_t pid;

	if (!inst->enabled)
		return 0;
	if (write_instance_config(inst) < 0) {
		inst->next_restart = time(NULL) + cfg->restart_delay;
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "rtl_tcp_sentinel: fork failed for %s: %s\n",
			inst->name, strerror(errno));
		inst->next_restart = time(NULL) + cfg->restart_delay;
		return -1;
	}
	if (pid == 0) {
		char *argv[4];
		argv[0] = (char *)cfg->rtl_tcp_bin;
		argv[1] = (char *)"-C";
		argv[2] = inst->conf_path;
		argv[3] = NULL;
		execvp(cfg->rtl_tcp_bin, argv);
		fprintf(stderr, "rtl_tcp_sentinel: exec %s failed: %s\n",
			cfg->rtl_tcp_bin, strerror(errno));
		_exit(127);
	}
	inst->pid = pid;
	fprintf(stderr, "rtl_tcp_sentinel: started %s (pid %ld, socket %s)\n",
		inst->name, (long)pid, inst->socket_path);
	return 0;
}

static int send_all_fd(int fd, const void *data, size_t len)
{
	const char *p = (const char *)data;
	size_t sent = 0;

	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		sent += (size_t)n;
	}
	return 0;
}

static void free_http_result(struct http_result *res)
{
	free(res->body);
	res->body = NULL;
	res->body_len = 0;
}

static int proxy_request(const char *socket_path, const char *method,
			 const char *path, const char *content_type,
			 const char *body, size_t body_len,
			 struct http_result *out)
{
	int fd;
	struct sockaddr_un sun;
	struct timeval tv = { SENTINEL_PROXY_TIMEOUT, 0 };
	char header[1024];
	int hn;
	char *raw = NULL;
	size_t raw_len = 0, raw_cap = 0;
	char *header_end;
	char *body_start;
	char status_line[128];
	size_t i;

	memset(out, 0, sizeof(*out));
	memset(&sun, 0, sizeof(sun));
	if (strlen(socket_path) >= sizeof(sun.sun_path))
		return -1;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", socket_path);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return -1;
	}

	hn = snprintf(header, sizeof(header),
		      "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n",
		      method, path);
	if (hn < 0 || (size_t)hn >= sizeof(header)) {
		close(fd);
		return -1;
	}
	if (content_type && *content_type) {
		int n = snprintf(header + hn, sizeof(header) - (size_t)hn,
				 "Content-Type: %s\r\n", content_type);
		if (n < 0 || (size_t)(hn + n) >= sizeof(header)) {
			close(fd);
			return -1;
		}
		hn += n;
	}
	if (body_len > 0 || strcmp(method, "POST") == 0 ||
	    strcmp(method, "PUT") == 0) {
		int n = snprintf(header + hn, sizeof(header) - (size_t)hn,
				 "Content-Length: %zu\r\n", body_len);
		if (n < 0 || (size_t)(hn + n) >= sizeof(header)) {
			close(fd);
			return -1;
		}
		hn += n;
	}
	if (hn + 2 >= (int)sizeof(header)) {
		close(fd);
		return -1;
	}
	header[hn++] = '\r';
	header[hn++] = '\n';
	if (send_all_fd(fd, header, (size_t)hn) < 0 ||
	    (body_len > 0 && send_all_fd(fd, body, body_len) < 0)) {
		close(fd);
		return -1;
	}

	for (;;) {
		char tmp[4096];
		ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(raw);
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		if (raw_len + (size_t)n + 1 > raw_cap) {
			size_t cap = raw_cap ? raw_cap * 2 : 4096;
			char *buf;
			while (cap < raw_len + (size_t)n + 1)
				cap *= 2;
			if (cap > SENTINEL_MAX_RESPONSE) {
				free(raw);
				close(fd);
				return -1;
			}
			buf = (char *)realloc(raw, cap);
			if (!buf) {
				free(raw);
				close(fd);
				return -1;
			}
			raw = buf;
			raw_cap = cap;
		}
		memcpy(raw + raw_len, tmp, (size_t)n);
		raw_len += (size_t)n;
		raw[raw_len] = '\0';
	}
	close(fd);
	if (!raw)
		return -1;
	header_end = strstr(raw, "\r\n\r\n");
	if (!header_end) {
		free(raw);
		return -1;
	}
	i = (size_t)(header_end - raw);
	if (i >= sizeof(status_line))
		i = sizeof(status_line) - 1;
	memcpy(status_line, raw, i);
	status_line[i] = '\0';
	{
		char *sp = strchr(status_line, ' ');
		if (!sp) {
			free(raw);
			return -1;
		}
		out->status = atoi(sp + 1);
	}
	body_start = header_end + 4;
	out->body_len = raw_len - (size_t)(body_start - raw);
	memmove(raw, body_start, out->body_len);
	raw[out->body_len] = '\0';
	out->body = raw;
	snprintf(out->content_type, sizeof(out->content_type),
		 "application/json");
	return 0;
}

static int child_health(struct sentinel_instance *inst)
{
	struct http_result res;

	if (!inst->enabled || inst->pid <= 0)
		return 0;
	if (proxy_request(inst->socket_path, "GET", "/health",
			  NULL, NULL, 0, &res) < 0)
		return 0;
	if (res.status == 200) {
		free_http_result(&res);
		return 1;
	}
	free_http_result(&res);
	return 0;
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
	case 502: *text = "Bad Gateway"; return 0;
	case 503: *text = "Service Unavailable"; return 0;
	default: *text = "Error"; return 0;
	}
}

static void send_response(int fd, int status, const char *content_type,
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
	send_all_fd(fd, header, (size_t)n);
	if (body && body_len)
		send_all_fd(fd, body, body_len);
}

static void send_json(int fd, int status, const char *json)
{
	send_response(fd, status, "application/json", json, strlen(json));
}

static int json_append(char *buf, size_t size, size_t *off, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*off >= size)
		return -1;
	va_start(ap, fmt);
	n = vsnprintf(buf + *off, size - *off, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= size - *off)
		return -1;
	*off += (size_t)n;
	return 0;
}

static int json_append_escaped(char *buf, size_t size, size_t *off,
			       const char *s)
{
	const char *p;

	for (p = s; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (c == '"' || c == '\\') {
			if (json_append(buf, size, off, "\\%c", c) < 0)
				return -1;
		} else if (c < 0x20) {
			if (json_append(buf, size, off, "\\u%04x", c) < 0)
				return -1;
		} else {
			if (json_append(buf, size, off, "%c", c) < 0)
				return -1;
		}
	}
	return 0;
}

static int parse_request(int fd, char *method, size_t method_sz,
			 char *path, size_t path_sz,
			 char *content_type, size_t ct_sz,
			 char *body, size_t *body_len, size_t body_sz)
{
	char req[SENTINEL_MAX_REQUEST];
	char *header_end;
	size_t used = 0;
	size_t header_len;
	long content_length = 0;
	const char *line;

	for (;;) {
		ssize_t n;
		if (used >= sizeof(req) - 1) {
			send_json(fd, 413, "{\"ok\":false,\"error\":\"request too large\"}\n");
			return -1;
		}
		n = recv(fd, req + used, (int)(sizeof(req) - 1 - used), 0);
		if (n <= 0)
			return -1;
		used += (size_t)n;
		req[used] = '\0';
		header_end = strstr(req, "\r\n\r\n");
		if (header_end)
			break;
	}
	header_len = (size_t)(header_end - req) + 4;
	line = strstr(req, "\r\n");
	{
		char *sp1 = strchr(req, ' ');
		char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
		if (!sp1 || !sp2) {
			send_json(fd, 400, "{\"ok\":false,\"error\":\"malformed request\"}\n");
			return -1;
		}
		*sp1 = '\0';
		*sp2 = '\0';
		snprintf(method, method_sz, "%s", req);
		snprintf(path, path_sz, "%s", sp1 + 1);
		{
			char *q = strchr(path, '?');
			if (q)
				*q = '\0';
		}
	}
	content_type[0] = '\0';
	while (line) {
		const char *next = strstr(line + 2, "\r\n");
		if (!next || next == line + 2)
			break;
		if (strncasecmp(line + 2, "Content-Length:", 15) == 0) {
			content_length = strtol(line + 17, NULL, 10);
		} else if (strncasecmp(line + 2, "Content-Type:", 13) == 0) {
			const char *v = line + 15;
			size_t n = (size_t)(next - v);
			while (n > 0 && (*v == ' ' || *v == '\t')) {
				v++;
				n--;
			}
			while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t'))
				n--;
			if (n >= ct_sz)
				n = ct_sz - 1;
			memcpy(content_type, v, n);
			content_type[n] = '\0';
		}
		line = next;
	}
	if (content_length < 0 || (size_t)content_length >= body_sz) {
		send_json(fd, 413, "{\"ok\":false,\"error\":\"body too large\"}\n");
		return -1;
	}
	{
		size_t have = used - header_len;
		if (have > (size_t)content_length)
			have = (size_t)content_length;
		if (have)
			memcpy(body, req + header_len, have);
		body[have] = '\0';
		while (have < (size_t)content_length) {
			ssize_t n = recv(fd, body + have,
					 (int)((size_t)content_length - have), 0);
			if (n <= 0)
				return -1;
			have += (size_t)n;
		}
		body[have] = '\0';
		*body_len = have;
	}
	return 0;
}

static void handle_client(struct sentinel_config *cfg, int fd)
{
	char method[16];
	char path[512];
	char content_type[128];
	char body[SENTINEL_MAX_BODY + 1];
	size_t body_len = 0;
	struct timeval tv = { 3, 0 };

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (parse_request(fd, method, sizeof(method), path, sizeof(path),
			  content_type, sizeof(content_type),
			  body, &body_len, sizeof(body)) < 0)
		return;

	if (strcmp(method, "OPTIONS") == 0) {
		send_response(fd, 204, "text/plain", "", 0);
		return;
	}

	if (strcmp(method, "GET") == 0 &&
	    (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
		send_response(fd, 200, "text/html; charset=utf-8",
			      RTL_TCP_SENTINEL_HTML,
			      sizeof(RTL_TCP_SENTINEL_HTML) - 1);
		return;
	}

	if (strcmp(method, "GET") == 0 &&
	    (strcmp(path, "/health") == 0 || strcmp(path, "/api/health") == 0)) {
		int i, healthy = 0, total = 0;
		char json[512];

		for (i = 0; i < cfg->instance_count; i++) {
			if (!cfg->instances[i].enabled)
				continue;
			total++;
			if (child_health(&cfg->instances[i]))
				healthy++;
		}
		snprintf(json, sizeof(json),
			 "{\"ok\":%s,\"status\":\"%s\",\"instances\":%d,\"healthy_instances\":%d}\n",
			 (total > 0 && healthy == total) ? "true" : "false",
			 (total > 0 && healthy == total) ? "healthy" : "unhealthy",
			 total, healthy);
		send_json(fd, (total > 0 && healthy == total) ? 200 : 503, json);
		return;
	}

	if (strcmp(method, "GET") == 0 &&
	    strcmp(path, "/api/instances") == 0) {
		char *json = (char *)malloc(65536);
		size_t off = 0;
		int i;

		if (!json) {
			send_json(fd, 500, "{\"ok\":false,\"error\":\"out of memory\"}\n");
			return;
		}
		if (json_append(json, 65536, &off,
				"{\"ok\":true,\"instances\":[") < 0) {
			free(json);
			send_json(fd, 500, "{\"ok\":false,\"error\":\"out of memory\"}\n");
			return;
		}
		for (i = 0; i < cfg->instance_count; i++) {
			struct sentinel_instance *inst = &cfg->instances[i];
			int healthy = child_health(inst);
			struct http_result res;
			int have_settings = 0;

			memset(&res, 0, sizeof(res));
			if (inst->enabled && inst->pid > 0 &&
			    proxy_request(inst->socket_path, "GET", "/api/settings",
					  NULL, NULL, 0, &res) == 0 &&
			    res.status == 200 && res.body) {
				have_settings = 1;
			}
			if (json_append(json, 65536, &off,
					"%s{\"name\":\"",
					i ? "," : "") < 0 ||
			    json_append_escaped(json, 65536, &off, inst->name) < 0 ||
			    json_append(json, 65536, &off,
					"\",\"enabled\":%s,\"pid\":%ld,\"socket\":\"",
					inst->enabled ? "true" : "false",
					(long)inst->pid) < 0 ||
			    json_append_escaped(json, 65536, &off,
						inst->socket_path) < 0 ||
			    json_append(json, 65536, &off,
					"\",\"healthy\":%s,\"settings\":",
					healthy ? "true" : "false") < 0) {
				if (have_settings)
					free_http_result(&res);
				free(json);
				send_json(fd, 500, "{\"ok\":false,\"error\":\"response too large\"}\n");
				return;
			}
			if (have_settings) {
				size_t blen = res.body_len;
				while (blen > 0 &&
				       (res.body[blen - 1] == '\n' ||
					res.body[blen - 1] == '\r'))
					blen--;
				if (json_append(json, 65536, &off, "%.*s",
						(int)blen, res.body) < 0) {
					free_http_result(&res);
					free(json);
					send_json(fd, 500, "{\"ok\":false,\"error\":\"response too large\"}\n");
					return;
				}
				free_http_result(&res);
			} else {
				if (json_append(json, 65536, &off, "null") < 0) {
					free(json);
					send_json(fd, 500, "{\"ok\":false,\"error\":\"response too large\"}\n");
					return;
				}
			}
			if (json_append(json, 65536, &off, "}") < 0) {
				free(json);
				send_json(fd, 500, "{\"ok\":false,\"error\":\"response too large\"}\n");
				return;
			}
		}
		if (json_append(json, 65536, &off, "]}\n") < 0) {
			free(json);
			send_json(fd, 500, "{\"ok\":false,\"error\":\"response too large\"}\n");
			return;
		}
		send_json(fd, 200, json);
		free(json);
		return;
	}

	if (strncmp(path, "/api/instances/", 15) == 0) {
		const char *p = path + 15;
		char name[64];
		const char *slash = strchr(p, '/');
		size_t nlen = slash ? (size_t)(slash - p) : strlen(p);
		const char *rest = slash ? slash + 1 : "";
		char child_path[512];
		struct sentinel_instance *inst;
		struct http_result res;

		if (nlen >= sizeof(name)) {
			send_json(fd, 404, "{\"ok\":false,\"error\":\"unknown instance\"}\n");
			return;
		}
		memcpy(name, p, nlen);
		name[nlen] = '\0';
		inst = find_instance(cfg, name);
		if (!inst) {
			send_json(fd, 404, "{\"ok\":false,\"error\":\"unknown instance\"}\n");
			return;
		}
		if (*rest == '\0' || strcmp(rest, "settings") == 0 ||
		    strcmp(rest, "status") == 0)
			snprintf(child_path, sizeof(child_path), "/api/settings");
		else if (strcmp(rest, "health") == 0)
			snprintf(child_path, sizeof(child_path), "/api/health");
		else
			snprintf(child_path, sizeof(child_path), "/api/%s", rest);

		if (strcmp(method, "GET") != 0 &&
		    strcmp(method, "POST") != 0 &&
		    strcmp(method, "PUT") != 0) {
			send_json(fd, 405, "{\"ok\":false,\"error\":\"method not allowed\"}\n");
			return;
		}
		if (!inst->enabled || inst->pid <= 0 ||
		    proxy_request(inst->socket_path, method, child_path,
				  content_type, body, body_len, &res) < 0) {
			char err[256];
			snprintf(err, sizeof(err),
				 "{\"ok\":false,\"error\":\"instance %s unavailable\"}\n",
				 name);
			send_json(fd, 502, err);
			return;
		}
		send_response(fd, res.status,
			      res.content_type[0] ? res.content_type : "application/json",
			      res.body ? res.body : "", res.body_len);
		free_http_result(&res);
		return;
	}

	send_json(fd, 404, "{\"ok\":false,\"error\":\"not found\"}\n");
}

static int create_listener(const char *addr, int port)
{
	struct addrinfo hints;
	struct addrinfo *ai = NULL, *rp;
	char portstr[16];
	int sock = -1;
	int gai;

	snprintf(portstr, sizeof(portstr), "%d", port);
	memset(&hints, 0, sizeof(hints));
	hints.ai_flags = AI_PASSIVE;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	gai = getaddrinfo(addr, portstr, &hints, &ai);
	if (gai != 0) {
		fprintf(stderr, "rtl_tcp_sentinel: address %s: %s\n",
			addr, gai_strerror(gai));
		return -1;
	}
	for (rp = ai; rp; rp = rp->ai_next) {
		int yes = 1;
		sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if (sock < 0)
			continue;
		fcntl(sock, F_SETFD, FD_CLOEXEC);
		setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
		if (bind(sock, rp->ai_addr, rp->ai_addrlen) == 0 &&
		    listen(sock, 16) == 0)
			break;
		close(sock);
		sock = -1;
	}
	freeaddrinfo(ai);
	return sock;
}

static void reap_children(struct sentinel_config *cfg, time_t now)
{
	int i;

	for (i = 0; i < cfg->instance_count; i++) {
		struct sentinel_instance *inst = &cfg->instances[i];

		if (!inst->enabled)
			continue;
		if (inst->pid > 0) {
			int status;
			pid_t r = waitpid(inst->pid, &status, WNOHANG);
			if (r == inst->pid) {
				if (WIFEXITED(status))
					fprintf(stderr,
						"rtl_tcp_sentinel: %s exited with status %d\n",
						inst->name, WEXITSTATUS(status));
				else if (WIFSIGNALED(status))
					fprintf(stderr,
						"rtl_tcp_sentinel: %s killed by signal %d\n",
						inst->name, WTERMSIG(status));
				else
					fprintf(stderr,
						"rtl_tcp_sentinel: %s exited\n",
						inst->name);
				inst->pid = 0;
				inst->next_restart = now + cfg->restart_delay;
			}
		} else if (now >= inst->next_restart) {
			spawn_instance(cfg, inst);
		}
	}
}

static void shutdown_children(struct sentinel_config *cfg)
{
	int i;
	int remaining;
	time_t deadline = time(NULL) + 5;

	for (i = 0; i < cfg->instance_count; i++) {
		if (cfg->instances[i].enabled && cfg->instances[i].pid > 0)
			kill(cfg->instances[i].pid, SIGTERM);
	}
	do {
		remaining = 0;
		for (i = 0; i < cfg->instance_count; i++) {
			struct sentinel_instance *inst = &cfg->instances[i];
			if (inst->pid > 0) {
				int status;
				pid_t r = waitpid(inst->pid, &status, WNOHANG);
				if (r == inst->pid)
					inst->pid = 0;
				else
					remaining++;
			}
		}
		if (remaining > 0 && time(NULL) < deadline)
			usleep(100000);
	} while (remaining > 0 && time(NULL) < deadline);
	for (i = 0; i < cfg->instance_count; i++) {
		struct sentinel_instance *inst = &cfg->instances[i];
		if (inst->pid > 0) {
			kill(inst->pid, SIGKILL);
			waitpid(inst->pid, NULL, 0);
			inst->pid = 0;
		}
		unlink(inst->socket_path);
		unlink(inst->conf_path);
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s -C <config-file>\n"
		"  Multi-dongle rtl_tcp supervisor and aggregated web control.\n"
		"  Config supports [global] plus one [instance] section per dongle.\n",
		prog);
}

int main(int argc, char **argv)
{
	struct sentinel_config cfg;
	const char *config_path = NULL;
	struct sigaction sa;
	int listen_fd;
	int i;
	int opt;

	while ((opt = getopt(argc, argv, "C:h")) != -1) {
		switch (opt) {
		case 'C':
			config_path = optarg;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}
	if (!config_path) {
		usage(argv[0]);
		return 1;
	}
	if (load_sentinel_config(config_path, &cfg) < 0)
		return 1;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sighandler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	listen_fd = create_listener(cfg.address, cfg.http_port);
	if (listen_fd < 0) {
		fprintf(stderr, "rtl_tcp_sentinel: failed to listen on %s:%d: %s\n",
			cfg.address, cfg.http_port, strerror(errno));
		return 1;
	}

	fprintf(stderr,
		"rtl_tcp_sentinel: managing %d instance(s); web control on http://%s:%d/\n",
		cfg.instance_count, cfg.address, cfg.http_port);
	for (i = 0; i < cfg.instance_count; i++)
		spawn_instance(&cfg, &cfg.instances[i]);

	while (!do_exit) {
		fd_set readfds;
		struct timeval tv;
		time_t now = time(NULL);
		int r;

		reap_children(&cfg, now);
		if (do_exit)
			break;
		FD_ZERO(&readfds);
		FD_SET(listen_fd, &readfds);
		tv.tv_sec = 0;
		tv.tv_usec = 250000;
		r = select(listen_fd + 1, &readfds, NULL, NULL, &tv);
		if (r > 0 && FD_ISSET(listen_fd, &readfds)) {
			int client = accept(listen_fd, NULL, NULL);
			if (client >= 0) {
				fcntl(client, F_SETFD, FD_CLOEXEC);
				handle_client(&cfg, client);
				close(client);
			}
		}
	}

	close(listen_fd);
	shutdown_children(&cfg);
	for (i = 0; i < cfg.instance_count; i++)
		free(cfg.instances[i].child_conf);
	fprintf(stderr, "rtl_tcp_sentinel: bye\n");
	return 0;
}
