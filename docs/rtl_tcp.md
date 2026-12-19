# rtl_tcp — multi-client I/Q server, JSON API and web control

`rtl_tcp` is the multi-client I/Q streaming server in this repository. One RTL-SDR
dongle can be shared by several SDR clients at the same time, with optional
read-only streams, a built-in JSON/SSE/WebSocket control API, a browser control
page, upconverter offset support, health reporting, a Unix control socket, and
configuration files.

![rtl_tcp web control](rtl_tcp_control.png)

*The built-in `rtl_tcp` control page with full-width frequency controls,
relative/actual frequency readout, tuning-step buttons, upconverter panel, and
device controls.*

![rtl_tcp frequency and upconverter controls](rtl_tcp_frequency.png)

*Frequency and upconverter section: formatted relative and actual frequencies,
fine/coarse tuning, and live upconverter offset editing.*

## Features

- **Multi-client:** up to 8 concurrent I/Q clients (`-c`), each with its own
  sender thread and ring-buffer cursor. A slow client does not stall the others.
- **Two ports per dongle:** the control + IQ port (`-p`, default `1234`) accepts
  the standard rtl_tcp commands; the read-only IQ port (`-r`, default `1235`)
  streams the same data but ignores commands. Set `-r 0` to disable it.
- **Standard rtl_tcp protocol:** RTL0 header, unsigned 8-bit interleaved I/Q,
  and standard command bytes including `0x01` tune, `0x02` sample rate, `0x09`
  direct sampling, `0x0e` bias-T, etc.
- **Upconverter offset (`-u`):** all tune requests — startup `-f`, the rtl_tcp
  tune command, and HTTP API `frequency` writes — are treated as relative to the
  configured upconverter offset.
- **JSON control API + web UI:** `/api/settings`, individual `/api/<field>`
  endpoints, SSE `/api/events`, WebSocket `/api/ws`, and a built-in control page.
- **Health endpoint:** `/health` (alias `/api/health`) reports `200` only while
  initialized and USB capture is running, and `503` if not ready or capture stops.
- **Unix control socket (`-S`):** optional local socket exposing the same
  HTTP/JSON/health API, independent of the TCP web port (`-w`).
- **Configuration file (`-C` / `--config`):** key/value options loaded before
  CLI parsing, with CLI options overriding file values.
- **Docker image:** the release container image includes `rtl_tcp`,
  `rtl_tcp_sentinel`, and `curl`.

For multi-dongle supervision and one aggregated web UI across several dongles,
see the companion guide [`docs/rtl_tcp_sentinel.md`](rtl_tcp_sentinel.md).

## Build and install

From the repository root:

```bash
cmake -S . -B build -DBUILD_TESTING=ON -DENABLE_VKFFT=OFF
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure --timeout 60
sudo cmake --install build --prefix /usr/local
```

The installed binary is `/usr/local/bin/rtl_tcp`. Production-only builds can use
`-DBUILD_TESTING=OFF`.

## Quick start

```bash
# Tune to 7.1 MHz through a 125 MHz upconverter (hardware tunes 132.1 MHz),
# expose control + IQ on 1234, read-only IQ on 1235, web control on 8090.
rtl_tcp -a 0.0.0.0 -p 1234 -r 1235 -w 8090 \
  -f 7.1M -u 125M -s 2.048M -d 0 -P 0 -c 8
```

Open `http://<server-ip>:8090/` for the web page, or point an SDR client at
`<server-ip>:1234` (or `1235` for a display-only read-only stream).

## Command-line parameters

| Option | Meaning | Default |
|--------|---------|---------|
| `-a <addr>` | Listen address for IQ and HTTP servers | `127.0.0.1` |
| `-p <port>` | Control + IQ TCP port | `1234` |
| `-r <port>` | Read-only IQ stream port; `0` disables | `1235` |
| `-f <Hz>` | Startup center frequency, relative to `-u` | `100000000` |
| `-u <Hz>` | Upconverter offset added to all tune requests | `0` |
| `-g <dB>` | Tuner gain; `0` = automatic gain, non-zero = manual | `0` |
| `-s <Hz>` | Sample rate | `2048000` |
| `-b <n>` | Number of USB transfer buffers | library default (15) |
| `-L <bytes>` | USB transfer buffer length; multiple of 512, max 262144 | `65536` |
| `-n <slots>` | Ring buffer slots; rounded up to a power of two | `512` |
| `-d <index\|serial>` | Device index or USB serial | `0` |
| `-P <ppm>` | Frequency correction in ppm | `0` |
| `-A` | Enable RTL2832 digital AGC | off |
| `-T` | Enable bias-T on GPIO pin 0 (supported dongles) | off |
| `-D` | Enable direct sampling input 2/Q at startup | off |
| `-c <clients>` | Maximum concurrent IQ clients (1–8) | `8` |
| `-w <port>` | TCP HTTP JSON/web control port; `0` disables | `8090` |
| `-S <path>` | Unix-domain control socket serving the same HTTP/JSON/health API | disabled |
| `-C <file>` | Read `key = value` config file; CLI options override file | — |

`-f`, `-u`, and `-s` accept `k`/`M`/`G` suffixes (`7.1M`, `125M`, `2.048M`).
`-D` enables direct sampling mode 2 (Q input); the config file can also select
mode `0`, `1`, or `2`.

## Configuration file

`rtl_tcp -C /etc/rtl_tcp.conf`, `-C/etc/rtl_tcp.conf`, `--config <file>`, and
`--config=<file>` are supported. The config file is loaded before command-line
parsing, so any CLI option overrides the file regardless of argument order.

```ini
# /etc/rtl_tcp.conf
address = 0.0.0.0
port = 1234
readonly_port = 1235
http_port = 8090
control_socket = /run/rtl_tcp/dongle0.sock
frequency = 7.1M
upconverter = 125M
sample_rate = 2.048M
gain = 0
device = 0
ppm = 0
digital_agc = false
bias_tee = false
direct_sampling = 0
buffers = 32
transfer_buffer_length = 262144
ring_slots = 1000
max_clients = 8
```

Syntax and validation:

- One `key = value` or `key value` per line; blank lines and lines starting with
  `#` or `;` are ignored.
- Keys are case-insensitive; `-` and `_` are equivalent.
- Frequency values accept `k`/`M`/`G` suffixes.
- Invalid keys, malformed lines, or out-of-range values fail startup with a
  `file:line` error.
- A `device` may be an index or a serial string; serials are more stable across
  USB replug when unique.

### Config keys

| Key(s) | Meaning | Default / range |
|--------|---------|-----------------|
| `address`, `addr`, `listen`, `listen_address` | Listen address | `127.0.0.1` |
| `port`, `control_port` | Control + IQ port | `1234` |
| `readonly_port`, `ro_port` | Read-only IQ port; `0` disables | `1235` |
| `http_port`, `web_port` | TCP HTTP web/API port; `0` disables | `8090` |
| `control_socket`, `socket`, `unix_socket` | Unix control socket path (max 107 chars) | disabled |
| `frequency`, `freq` | Startup center frequency, relative to upconverter | `100000000` |
| `upconverter`, `upconverter_hz` | Upconverter offset added to all tune requests | `0` |
| `sample_rate`, `samplerate`, `srate` | Sample rate | `2048000` |
| `gain` | Tuner gain in dB; `0` = auto | `0` |
| `device`, `dev`, `device_index` | Device index or serial | `0` |
| `ppm`, `ppm_error` | Frequency correction in ppm | `0` |
| `digital_agc`, `agc` | RTL2832 digital AGC boolean | off |
| `bias_tee`, `biastee` | Bias-T boolean | off |
| `direct_sampling`, `direct` | `0` off, `1` I-ADC, `2` Q-ADC, or boolean (`true` = `2`) | `0` |
| `buffers`, `num_buffers`, `buf_num` | USB transfer buffers | library default |
| `transfer_buffer_length`, `xfer_buf_len`, `buf_len` | USB buffer length; multiple of 512 | `65536`, max `262144` |
| `ring_slots`, `slots` | Ring slots, rounded up to power of two | `512`, max `65536` |
| `max_clients`, `clients` | Concurrent IQ client limit | `8`, range 1–8 |

## Upconverter offset semantics

`-u <Hz>` / `upconverter = <Hz>` adds a fixed offset to every tune request:

- Startup `-f 1000000` with `-u 125000000` tunes hardware to `126000000` Hz.
- rtl_tcp protocol tune command `0x01` with `1000000` also tunes hardware to
  `126000000` Hz.
- HTTP `frequency` writes are also relative: `POST {"frequency":1000000}`
  tunes hardware to `126000000` Hz.

The HTTP settings JSON exposes both sides:

- `frequency` — requested/logical frequency relative to the upconverter
- `actual_frequency` — actual hardware center frequency (`frequency + upconverter`)
- `upconverter` — configured offset

Changing `upconverter` through the API/web UI applies live and retunes the
hardware to keep the relative `frequency` unchanged. Sums that exceed the
32-bit frequency range are rejected.

## Health endpoint

`GET /health` and `GET /api/health`:

Healthy after initialization, dongle open/configuration, and async USB capture
start:

```http
HTTP/1.1 200 OK
Content-Type: application/json

{"ok":true,"status":"healthy","dongle_initialized":true}
```

Unhealthy before init, during shutdown, or if USB capture stops (for example a
dongle unplug/USB device-lost error):

```http
HTTP/1.1 503 Service Unavailable
Content-Type: application/json

{"ok":false,"status":"unhealthy","dongle_initialized":false,"error":"not ready"}
```

When `rtlsdr_read_async()` stops unexpectedly, `rtl_tcp` logs a warning like
`WARNING: USB capture stopped (-1); health is now unhealthy.` The process stays
alive and unhealthy until restarted; it does not reinitialize the dongle
automatically. If you use `rtl_tcp_sentinel`, its aggregate `/health` becomes
`503` while any enabled child is unhealthy.

**Web port disabled:** `-w 0` / `http_port = 0` prevents the TCP HTTP server
(and its `/health`) from starting. A `-S <path>` Unix control socket is
independent and still serves `/health` when configured.

## Local control socket

`-S /run/rtl_tcp/dongle0.sock` (or `control_socket = ...`) starts a local
Unix-domain server exposing the same HTTP API, SSE/WebSocket endpoints, and
`/health`, without opening a TCP web port. The socket is created with mode
`0660`; an existing socket file is replaced, while an existing non-socket path
is rejected. It is removed on clean shutdown.

```bash
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/health
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/api/settings
curl --unix-socket /run/rtl_tcp/dongle0.sock \
  -X POST http://localhost/api/frequency \
  -H 'Content-Type: application/json' -d '{"value": 7100000}'
```

## Web control page

The built-in page is served at `/` or `/index.html` when `-w` is enabled:

- **Frequency:** full-width panel with formatted relative and actual frequency
  readouts plus exact Hz, a 1 Hz number input, tuning-step selector (`1 Hz` to
  `1 MHz`), slider with 100 Hz drag steps, and `−x10`, `−x2`, `−step`, `+step`,
  `+x2`, `+x10` buttons.
- **Upconverter:** editable offset in Hz; changing it applies live and retunes
  while keeping relative frequency unchanged; displays the configured offset.
- **Sample rate:** numeric Hz input.
- **Gain:** auto/manual mode, current gain in dB, gain slider, and independent
  RTL2832 digital AGC toggle.
- **Direct sampling:** off, I-ADC input 1, Q-ADC input 2.
- **Frequency correction and Bias-T:** PPM input and bias-T toggle.
- **IQ clients/ports:** connected client count and configured ports.
- **Auto refresh:** SSE stream enabled by default, or polling fallback.

The page has a collapsible full API reference and Python example embedded.

## JSON / HTTP API

Base URL: `http://<server-ip>:8090` (or use the Unix socket with
`curl --unix-socket`). Requests/responses are JSON; `POST` and `PUT` are
interchangeable. CORS is enabled (`Access-Control-Allow-Origin: *`). Successful
responses have `"ok": true`; errors have `"ok": false` and `"error"`.

### Endpoints

| Method | Endpoint | Description |
|--------|----------|-------------|
| `GET` | `/` or `/index.html` | Built-in HTML control page |
| `GET` | `/health` or `/api/health` | `200` healthy / `503` unhealthy |
| `GET` | `/api/settings`, `/api/status` | Full settings JSON |
| `GET` | `/api/<field>` | Single-field JSON for writable/read-only fields below |
| `GET` | `/api/ports` | Control/read-only/HTTP port object |
| `GET` | `/api/gains` | Supported gain values |
| `GET/POST/PUT` | `/api/settings` | Read or patch partial settings object |
| `POST/PUT` | `/api/<writable-field>` | `{"value": ...}` or `{"<field>": ...}` |
| `GET` | `/api/events` | SSE stream (`text/event-stream`) |
| `GET` | `/api/ws` | WebSocket upgrade |
| `OPTIONS` | any path | `204 No Content` + CORS headers |

Read-only fields can be fetched individually as `/api/<field>` or through
`/api/settings`: `actual_frequency`, `device_index`, `serial`,
`listen_address`, `clients`, `max_clients`, `control_port`, `readonly_port`,
`http_port`, `tuner_type`, `gains`.

### Settings fields

| Field | Type | Units / values | Read | Write |
|-------|------|----------------|------|-------|
| `device_index` | integer | Opened dongle index (`-1` if unknown) | yes | no |
| `serial` | string | USB serial string | yes | no |
| `listen_address` | string | Configured listen address for IQ/HTTP | yes | no |
| `frequency` | integer | Hz, uint32, relative to `upconverter` | yes | yes |
| `actual_frequency` | integer | Hz, hardware center frequency | yes | no |
| `upconverter` | integer | Hz, upconverter offset (`0` = none) | yes | yes |
| `sample_rate` | integer | Hz, positive uint32 | yes | yes |
| `gain` | integer | Tenths of a dB (`297` = 29.7 dB) | yes | yes |
| `gain_mode` | string | `"auto"` or `"manual"` (also `0`/`1`/bool) | yes | yes |
| `digital_agc` | boolean | RTL2832 digital AGC (`true`/`false`, `0`/`1`, `"on"`/`"off"`) | yes | yes |
| `direct_sampling` | integer | `0` off, `1` I-ADC, `2` Q-ADC | yes | yes |
| `ppm` | integer | Frequency correction in ppm | yes | yes |
| `bias_tee` | boolean | `true`/`false` (`0`/`1`, `"on"`/`"off"`) | yes | yes |
| `clients` | integer | Connected rtl_tcp I/Q clients | yes | no |
| `max_clients` | integer | Configured client limit | yes | no |
| `control_port` | integer | Control + IQ port | yes | no |
| `readonly_port` | integer | Read-only IQ port (`0` = disabled) | yes | no |
| `http_port` | integer | HTTP API port (`0` = disabled) | yes | no |
| `tuner_type` | integer | `rtlsdr_tuner` enum (5 = R820T) | yes | no |
| `gains` | array of int | Supported tuner gains in tenths dB | yes | no |

### Examples

```bash
# Full settings
curl http://192.168.1.50:8090/api/settings

# Read one field
curl http://192.168.1.50:8090/api/frequency
# {"ok":true,"frequency":7100000}

# Patch multiple settings (frequency is relative to upconverter)
curl -X POST http://192.168.1.50:8090/api/settings \
  -H 'Content-Type: application/json' \
  -d '{"frequency":7100000,"upconverter":125000000,"sample_rate":2048000,
       "gain_mode":"manual","gain":297,"digital_agc":false,"ppm":0,"bias_tee":true}'

# Single field with {"value": ...}
curl -X POST http://192.168.1.50:8090/api/bias_tee \
  -H 'Content-Type: application/json' -d '{"value": true}'

# Change upconverter live; hardware retunes to keep relative frequency
curl -X POST http://192.168.1.50:8090/api/upconverter \
  -H 'Content-Type: application/json' -d '{"value": 125000000}'
```

### SSE and WebSocket

- `GET /api/events`: up to 16 subscribers; initial snapshot then `event:
  settings` frames whenever settings or client count changes; `: ping`
  keepalive every 15 seconds. `curl -N http://host:8090/api/events`
- `GET /api/ws`: WebSocket upgrade, up to 16 clients; sends current full
  settings on connect, accepts full/partial JSON settings frames, broadcasts
  updated settings to all SSE/WebSocket subscribers, and sends ping frames every
  15 seconds.

Example WebSocket payload:

```json
{"frequency": 7100000, "bias_tee": true, "direct_sampling": 2}
```

### Errors

`400` invalid JSON/value, `404` unknown path, `405` method not allowed, `413`
payload too large, `500` device rejected setting, `503` too many SSE/WebSocket
subscribers.

## Example systemd service

```ini
[Unit]
Description=RTL-SDR TCP Server
Wants=network-online.target
After=network-online.target

[Service]
ExecStartPre=-/bin/echo 0 > /sys/module/usbcore/parameters/usbfs_memory_mb
ExecStartPre=/bin/sleep 2
ExecStart=/usr/local/bin/rtl_tcp -C /etc/rtl_tcp.conf
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
```

The `usbfs_memory_mb` write raises the USBFS buffer limit on the host; it is
needed when using large `-L` transfer buffers. For multiple dongles, see the
sentinel systemd unit in [`docs/rtl_tcp_sentinel.md`](rtl_tcp_sentinel.md).

## Docker Compose example

Use the ready-to-run folder
[`contrib/compose/rtl_tcp/`](../contrib/compose/rtl_tcp/), which contains
`docker-compose.yml` and `rtl_tcp.conf`. Edit `device`, frequency, upconverter,
gain and ports in `rtl_tcp.conf` for your station. Mount the config in the
container and expose the control/read-only IQ ports and web port:

```yaml
services:
  rtl-tcp:
    image: ghcr.io/gbozo/rtl-sdr:latest
    container_name: rtl-tcp
    restart: always
    devices:
      - /dev/bus/usb:/dev/bus/usb
    volumes:
      - ./rtl_tcp.conf:/etc/rtl_tcp.conf:ro
    ports:
      - "1234:1234/tcp" # control + IQ
      - "1235:1235/tcp" # read-only IQ
      - "8090:8090/tcp" # web control / API / health
    command: ["rtl_tcp", "-C", "/etc/rtl_tcp.conf"]
    healthcheck:
      test: ["CMD", "curl", "-fsS", "http://127.0.0.1:8090/health"]
      interval: 30s
      timeout: 5s
      retries: 3
      start_period: 15s
```

Notes:

- `curl` is installed in the release runtime image, so the healthcheck can use
  `/health` directly. The healthcheck fails with `503` until init/capture are
  ready and if the dongle becomes unhealthy.
- If `-w 0` / `http_port = 0` disables the web port, remove or replace the
  healthcheck (there is no HTTP `/health` listener then).
- Older Compose implementations that only support Compose file format `2.0`
  do not recognize the `healthcheck:` key. Use a newer Compose implementation,
  probe `/health` from the host/cron/monitoring, or use the readiness-wait loop
  shown below in the dependent container.
- Mount the config `:ro` if you want it read-only; `rtl_tcp` does not write its
  config file. Use the sentinel if you want **Save to config** support.
- Ready-to-use files are provided in
  [`contrib/compose/rtl_tcp/`](../contrib/compose/rtl_tcp/) and, for running
  PA3FWM WebSDR in the same container image, in
  [`contrib/compose/rtl_tcp-websdr/`](../contrib/compose/rtl_tcp-websdr/). A
  beginner-friendly walkthrough is in
  [`docs/docker_compose.md`](docker_compose.md).

Run:

```bash
docker compose up -d
docker compose logs -f rtl-tcp
curl http://127.0.0.1:8090/health
docker compose down
```

### Waiting for rtl_tcp from another container (old Compose)

If your Compose version does not support healthchecks/conditions, wait in the
consumer container instead:

```yaml
  consumer:
    depends_on:
      - rtl-tcp
    command: >
      sh -c "until wget -qO- http://rtl-tcp:8090/health >/dev/null 2>&1; do
      sleep 2; done; exec your-app"
```

Or with curl/readiness check appropriate to the consumer image, or start
`rtl-tcp` with systemd and use `After=rtl-tcp.service`.

### WebSDR / SDR client use

Point any rtl_tcp-compatible client (SDR#, GQRX, SDR++, gr-osmosdr, WebSDR
receivers with an rtl_tcp network source, etc.) at `<server-ip>:1234`. Use the
read-only port `1235` for display-only consumers that must not retune the
shared dongle. WebSDR (PA3FWM) can connect its rtl_tcp source to the host/port
shown above; each receiver sharing the port shares the same physical tuner
unless you run separate dongles (use `rtl_tcp_sentinel` for that).

## Old Linux distributions: run in Docker

You do not need to upgrade an old host distribution to run current
`rtl_tcp` binaries. The release container image brings its own userland and
libraries while using the host kernel and USB devices.

For an old Ubuntu 16.04 host, for example:

1. Install Docker Engine and Docker Compose using Docker's instructions for
   that release.
2. Create `rtl_tcp.conf` and `docker-compose.yml` as above.
3. Run `docker compose up -d`.
4. Make sure `/dev/bus/usb` is passed through with `devices:` and set
   `echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb` on the
   host if using large USB buffers.

This project's container images have been run on an Ubuntu 16 host with Docker,
avoiding old host glibc/library mismatches. The same approach works on other
old distributions with a Docker-capable kernel and USB passthrough.

## Notes and troubleshooting

- **Device busy / permissions:** install the udev rules (`rtl-sdr.rules`) or run
  with permissions for `/dev/bus/usb`. Only one process can open a given dongle
  at a time.
- **No websdr/API web page:** check `-w` is not `0`, the listen address is
  reachable, and the port is not already in use. If `-S` is used, check the
  Unix socket path and permissions.
- **Health stays `503`:** the API is up but the dongle/capture is not ready. Check
  the service log for `Failed to open`, `USB capture stopped`, or `WARNING`
  messages from `librtlsdr`. Unplugging sets health unhealthy; restart the
  process or sentinel to reopen the dongle after replug.
- **Upconverter math:** all tune requests are relative to `-u`; use
  `/api/actual_frequency` (or the web readout) to see the physical LO. Example:
  `-u 125M -f 1M` → actual `126M`.
- **Large buffers:** `-L 262144` can require raising
  `/sys/module/usbcore/parameters/usbfs_memory_mb`.
- **Multiple dongles:** use `rtl_tcp_sentinel` from
  [`docs/rtl_tcp_sentinel.md`](rtl_tcp_sentinel.md) to supervise one child per
  dongle with one web control, health aggregation, save/reload, and per-child
  Unix control sockets.
- **Security:** `rtl_tcp` has no TLS or authentication. Bind to `127.0.0.1` or
  expose only on a trusted/protected network.
