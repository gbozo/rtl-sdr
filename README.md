# rtl-sdr — One Dongle. Many Clients.

[![Build](https://github.com/gbozo/rtl-sdr/actions/workflows/build.yml/badge.svg)](https://github.com/gbozo/rtl-sdr/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/gbozo/rtl-sdr)](https://github.com/gbozo/rtl-sdr/releases)
[![License](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](COPYING)
[![Container](https://img.shields.io/badge/container-ghcr.io-2496ED?logo=docker&logoColor=white)](https://github.com/gbozo/rtl-sdr/pkgs/container/rtl-sdr)

This repository is an actively developed continuation of the original
[Osmocom rtl-sdr](https://github.com/osmocom/rtl-sdr) driver for Realtek
RTL2832/RTL2838 based DVB-T USB dongles. It keeps the familiar `librtlsdr`
API and command-line tools while pushing the driver toward modern multi-client
and multi-channel SDR workflows.

## 📚 Documentation

- **[rtl_tcp guide](docs/rtl_tcp.md)** — full CLI/config/API reference, web
  control screenshots, upconverter and health behavior, Unix control socket,
  systemd, Docker Compose and old-Linux-via-Docker guidance.
- **[rtl_tcp_sentinel guide](docs/rtl_tcp_sentinel.md)** — multi-dongle
  supervisor, aggregated web control, config reference, screenshots, Docker
  Compose + WebSDR (PA3FWM) example and systemd.
- **[Docker Compose guide](docs/docker_compose.md)** — step-by-step recipe for
  radio amateurs, single-dongle and two-dongle configurations, config files,
  healthchecks, WebSDR and old-PC notes.
- Ready-to-use Compose folders with config files:
  [`contrib/compose/rtl_tcp/`](contrib/compose/rtl_tcp/),
  [`contrib/compose/sentinel/`](contrib/compose/sentinel/), and
  [`contrib/compose/rtl_tcp-websdr/`](contrib/compose/rtl_tcp-websdr/)
  (PA3FWM WebSDR runs in the same container image on old hardware).

---

## ⭐ Multi-client `rtl_tcp` — share one dongle with up to 8 clients

The headline feature of this fork is a reworked `rtl_tcp` server built to be
shared. Instead of accepting one TCP connection and locking everyone else
out, one RTL-SDR dongle can stream live I/Q data to **up to 8 concurrent
clients** at the same time — for example WebSDR, SDR#, GQRX, SDR++, or your
own scripts all connected to the same receiver.

**One dongle. Up to 8 clients. All listening at once.**

![rtl_tcp control page](docs/rtl_tcp_control.png)

*Built-in `rtl_tcp` control page — live frequency, sample-rate presets, gain,
direct sampling, PPM, bias-T, IQ client count, and port status, backed by the
JSON/SSE/WebSocket API.*

```text
                         ┌──────────────────────────────────────┐
                         │             rtl_tcp                  │
                         │                                      │
  RTL2832U / RTL2838     │  ┌────────────────────────────────┐  │
  USB dongle             │  │  Shared ring buffer            │  │
  ┌───────────┐  USB     │  │  configurable slots × 256 KB   │  │
  │  RTL-SDR  ├──────────┼─▶│  USB callback writes I/Q once  │  │
  └───────────┘  I/Q     │  └───────┬────────┬────────┬──────┘  │
                         │          │        │        │         │
                         │     sender 0  sender 1  ... sender 7 │
                         └──────────┼────────┼────────┼─────────┘
                                    │ TCP    │ TCP    │ TCP
                              ┌─────▼──┐ ┌───▼────┐ ┌─▼──────┐
                              │ client │ │ client │ │ client │  ... up to 8
                              │  SDR#  │ │ GQRX   │ │ WebSDR │
                              └────────┘ └────────┘ └────────┘
```

### Why it is different

- **Up to 8 concurrent clients** (`-c`, default `8`) — each gets the full
  RTL0 header and its own independent TCP stream.
- **Two IQ ports** — control port on `1234` (`-p`) accepts the standard
  rtl_tcp command protocol; read-only stream port on `1235` (`-r`) streams the
  same I/Q data but ignores all client commands. Both ports share the same
  client limit, ring buffer, and tuner state. Set `-r 0` to disable the
  read-only port.
- **One USB reader, many independent senders** — the USB callback publishes
  data into a shared ring buffer once; each client has its own sender thread
  and read cursor, so a slow client does not stall the others.
- **Large configurable ring buffer** — controlled by `-n` (rounded up to a
  power of two). The default is 512 slots × 256 KB = 128 MB; `-n 1000` gives
  1024 slots = 256 MB.
- **Tuned streaming path** — TCP_NODELAY follows the standard rtl_tcp
  protocol, outgoing ring slots are batched with `sendmsg()`/iovecs when
  possible, and the client send buffer is increased for smoother bursts.
- **Configurable USB transfers** — `-b` sets the number of USB transfer
  buffers and `-L` sets their length (default 64 KB, max 256 KB), reducing
  USB callback and wake-up overhead.
- **Direct sampling support** — start the server with `-D` for direct
  sampling (Q branch / input 2), and clients can also switch direct sampling
  at runtime with the standard rtl_tcp command `0x09`.
- **JSON control API + built-in web UI** — control frequency, sample rate,
  tuner gain/gain mode, RTL2832 digital AGC, direct sampling, PPM correction,
  and bias-T over HTTP,
  either from the bundled web page or from scripts/Python on a remote PC.
  An optional upconverter offset (`-u <Hz>`) keeps tune requests relative to
  the converter while exposing both relative and actual hardware frequencies.
  Live changes are pushed to the page over Server-Sent Events (`/api/events`);
  a WebSocket endpoint (`/api/ws`) is also available for bidirectional control.
- **Thread-safe client lifecycle** — disconnected clients are reaped
  promptly, sockets and threads are joined/closed, and slots are reclaimed
  instead of leaking until the client limit is exhausted.

> **Shared receiver note:** all clients share the same physical dongle, so
> frequency, sample rate, gain, PPM correction, bias-T, and direct sampling
> are global device settings. A command sent by one client changes the
> configuration for every connected client.
>
> **Network safety:** `rtl_tcp` has no TLS or authentication and binds the
> configured listen address (default `127.0.0.1`). Only expose it on a
> trusted network or protect it with a firewall.

### Parameters

See [`docs/rtl_tcp.md`](docs/rtl_tcp.md) for the complete option and
configuration-file reference, examples, and Docker guidance.

| Option | Meaning | Default |
|--------|---------|---------|
| `-a <addr>` | Listen address | `127.0.0.1` |
| `-p <port>` | Control + IQ listen port | `1234` |
| `-r <port>` | Read-only IQ stream port; commands ignored; `0` disables | `1235` |
| `-f <Hz>` | Center frequency to tune to, relative to upconverter | `100000000` |
| `-u <Hz>` | Upconverter offset; added to all tune requests (`-f`, rtl_tcp commands, HTTP API) | `0` |
| `-g <dB>` | Tuner gain; `0` = automatic gain | `0` |
| `-s <Hz>` | Sample rate | `2048000` |
| `-d <index\|serial>` | Device index or serial number | `0` |
| `-P <ppm>` | Frequency correction in ppm | `0` |
| `-A` | Enable the RTL2832 demodulator digital AGC | off |
| `-T` | Enable bias-T on GPIO pin 0 (supported dongles) | off |
| `-D` | Enable direct sampling at startup (input 2 / Q branch) | off |
| `-b <n>` | Number of USB transfer buffers | `15` (library default) |
| `-L <bytes>` | USB transfer buffer length; multiple of 512, max 262144 | `65536` |
| `-n <slots>` | Ring buffer slots; rounded up to a power of two | `512` |
| `-c <clients>` | Maximum concurrent clients (1–8) | `8` |
| `-w <port>` | HTTP JSON/web control port; `0` disables | `8090` |
| `-S <path>` | Optional Unix-domain socket serving the same JSON/health API | disabled |
| `-C <file>` | Read options from a key=value config file; CLI options override it | — |

Example command matching the recommended production configuration:

```bash
rtl_tcp -L 262144 -a 0.0.0.0 -p 1234 -b32 -n 1000 -g 0 -d 0 -P 999 -c 8 -D 2
```

### Configuration file

`rtl_tcp -C /etc/rtl_tcp.conf` (or `--config`) loads options from a simple
`key=value` or `key value` file before parsing the command line, so command-line
options override file values. Lines starting with `#` or `;` are comments.
Frequency values accept the same `k`/`M`/`G` suffixes as `-f`.

```ini
# /etc/rtl_tcp.conf
address = 0.0.0.0
port = 1234
readonly_port = 1235
http_port = 8090
frequency = 7100000
upconverter = 125M
sample_rate = 2048000
gain = 0
device = 0
ppm = 999
digital_agc = false
bias_tee = false
direct_sampling = 2
buffers = 32
transfer_buffer_length = 262144
ring_slots = 1000
max_clients = 8
```

Supported keys: `address`, `port`, `readonly_port`, `http_port`,
`control_socket` (aliases `socket`, `unix_socket`), `frequency`, `upconverter`,
`sample_rate`, `gain` (dB), `device`, `ppm`, `digital_agc`, `bias_tee`,
`direct_sampling` (`0`/`1`/`2` or boolean), `buffers`,
`transfer_buffer_length`, `ring_slots`, and `max_clients`. Common aliases such
as `addr`, `ro_port`, `web_port`, `freq`, `samplerate`, `dev`, `agc`, `slots`,
and `clients` are also accepted. Invalid keys or values cause startup failure
with a file/line error.

### Local control socket

`-S /run/rtl_tcp/dongle0.sock` (or `control_socket = ...` in the config file)
exposes the same HTTP JSON/SSE/WebSocket/health API over a Unix-domain socket,
independent of the TCP web port. This lets a local supervisor control an
instance even when `-w 0` disables its TCP web interface:

```bash
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/health
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/api/settings
```

### Multi-dongle sentinel

![rtl_tcp_sentinel control page](docs/rtl_tcp_sentinel.png)

*Built-in sentinel control page for multiple dongles — device list with index,
serial, tuner, frequencies/upconverter, sample rate, AGC and clients, plus
per-instance controls.*

> **Full guide and configuration reference:** see
> [`docs/rtl_tcp_sentinel.md`](docs/rtl_tcp_sentinel.md) for screenshots, all
> sentinel/rtl_tcp config options, save/reload/health behavior, systemd, and a
> complete two-dongle Docker Compose + WebSDR (PA3FWM) example. Ready-to-run
> Compose files and example configs:
> [`contrib/compose/sentinel/`](contrib/compose/sentinel/) and
> [`contrib/compose/rtl_tcp/`](contrib/compose/rtl_tcp/), with a beginner-friendly
> walkthrough in [`docs/docker_compose.md`](docs/docker_compose.md).
> The guide also explains how old Linux distributions (for example Ubuntu 16)
> can run current binaries via Docker.

`rtl_tcp_sentinel` supervises multiple `rtl_tcp` processes from one
multi-section configuration file and provides one aggregated web control/API.
Each `[section]` becomes one instance with its own generated child config,
Unix control socket, and restart management:

```ini
[global]
address = 0.0.0.0
http_port = 8090
rtl_tcp = /usr/local/bin/rtl_tcp
socket_dir = /run/rtl_tcp
restart_delay = 2

[dongle0]
device = 0
port = 1234
readonly_port = 1235
frequency = 7.1M
upconverter = 125M
gain = 0

[dongle1]
device = 1
port = 1244
readonly_port = 1245
frequency = 14.2M
upconverter = 125M
gain = 0
```

Run with:

```bash
rtl_tcp_sentinel -C /etc/rtl_tcp_sentinel.conf
```

The sentinel exposes the aggregated UI on its `http_port`, e.g.
`http://<server-ip>:8090/`, plus:

| Method | Endpoint | Description |
|--------|----------|-------------|
| `GET` | `/health` | `200` only when all enabled instances are healthy; `503` otherwise |
| `GET` | `/api/instances` | All instances with health, PID, socket, and current settings |
| `GET/POST/PUT` | `/api/instances/<name>/settings` | Proxy to that instance's `/api/settings` |
| `GET/POST/PUT` | `/api/instances/<name>/<field>` | Proxy to that instance's `/api/<field>` |
| `GET` | `/api/instances/<name>/health` | Proxy to that instance's `/health` |
| `POST/PUT` | `/api/instances/<name>/save` | Save that instance's current settings into the sentinel config file |
| `POST/PUT` | `/api/save` (alias `/api/config/save`) | Save all enabled instances' current settings into the sentinel config file |
| `POST/PUT` | `/api/reload` (alias `/api/config/reload`) | Reload the config file and apply changes to instances |

Children get `http_port = 0` by default so only the sentinel owns the aggregate
web port; set `http_port` explicitly in a section if you also want that child's
own web UI. Each section may override `socket`/`control_socket`; otherwise
`<socket_dir>/<name>.sock` is used. The sentinel restarts exited children after
`restart_delay` seconds and terminates them on SIGINT/SIGTERM. Runtime controls
can be persisted with the web **Save to config** button or `POST /api/save`;
the sentinel rewrites the existing config file atomically while preserving
other keys, comments, and global settings. Configuration can be reloaded at
runtime with `kill -HUP <sentinel-pid>`, `systemctl reload` if configured with
`ExecReload=/bin/kill -HUP $MAINPID`, the web **Reload config** button, or
`POST /api/reload`. Unchanged running instances are kept; changed or removed
instances are stopped and changed/new enabled instances are restarted. This is a
prototype aggregation layer: it polls/proxies the child JSON API and does not
proxy SSE/WebSocket streams. See
[`contrib/rtl_tcp_sentinel.conf.example`](contrib/rtl_tcp_sentinel.conf.example)
and [`docs/rtl_tcp_sentinel.md`](docs/rtl_tcp_sentinel.md).

Clients connecting to the read-only port (`-r`, default `1235`) receive the
same RTL0 header and I/Q stream, but anything they send back is discarded:
frequency, gain, direct sampling, bias-T, and all other commands are ignored.
This is useful for giving display-only consumers a stream without allowing
them to retune the shared dongle.

Direct sampling is enabled with `-D` at startup. On the wire, the standard
rtl_tcp command byte `0x09` (`set direct sampling`) lets a client switch
between tuner mode, I-ADC, and Q-ADC at runtime; as with all tuner commands,
this affects the shared dongle for all connected clients.

### JSON control API and built-in web UI

Full API reference, health semantics, upconverter behavior, and examples:
[`docs/rtl_tcp.md`](docs/rtl_tcp.md).

`rtl_tcp` also starts a lightweight HTTP server on port `8090` by default
(same listen address as `-a`; use `-w 0` to disable the TCP web server entirely,
including its `/health` endpoint; a `-S` Unix control socket, if configured, is
started independently). Open:

```text
http://<server-ip>:8090/
```

for the mini control page with sliders/fields for frequency, sample rate,
gain, direct sampling, PPM, and bias-T, plus the live connected I/Q client
count. The sample-rate slider uses tick presets for common RTL-SDR rates from
0.25 MSPS to 3.2 MSPS (recommended stable defaults: 1.024, 2.048, and 2.4
MSPS) alongside a custom Hz field. Auto refresh is enabled by default and subscribes to the SSE stream
so setting changes and I/Q client connect/disconnect events update the page
live; it can be toggled off from the page.

<details>
<summary><strong>Full API definition — endpoints, methods, payloads and SSE</strong></summary>

#### Base URL and conventions

- Base URL: `http://<server-ip>:8090`
- Request/response bodies are JSON (`Content-Type: application/json`), except
  the HTML page and the SSE stream.
- Methods supported: `GET`, `POST`, `PUT`, `OPTIONS`.
- Successful JSON responses contain `"ok": true`; errors contain
  `"ok": false` and an `"error"` string.
- `POST` and `PUT` are interchangeable for updates.
- CORS is enabled (`Access-Control-Allow-Origin: *`).

#### Endpoints

| Method | Endpoint | Request body | Response |
|--------|----------|--------------|----------|
| `GET` | `/health` (alias `/api/health`) | — | `200` while initialized and USB capture is running; `503` before init, during shutdown, or if the dongle is unplugged/capture stops |
| `GET` | `/` or `/index.html` | — | Built-in HTML control page |
| `GET` | `/api/settings` | — | Full settings object |
| `GET` | `/api/status` | — | Alias for `/api/settings` |
| `GET` | `/api/<field>` | — | Single field object |
| `GET` | `/api/ports` | — | Configured control, read-only IQ, and HTTP ports |
| `GET` | `/api/actual_frequency` | — | Read-only actual hardware center frequency |
| `POST` / `PUT` | `/api/settings` | Partial settings JSON object | Updated full settings object |
| `POST` / `PUT` | `/api/<field>` | `{"value": ...}` or `{"<field>": ...}` | Updated full settings object |
| `GET` | `/api/events` | — | `text/event-stream` SSE stream |
| `GET` | `/api/ws` | WebSocket upgrade | Bidirectional settings JSON WebSocket |
| `OPTIONS` | any path | — | `204 No Content` with CORS headers |

#### Fields and JSON types

When `-u <Hz>` is configured (or `upconverter` is set at runtime via the API/web
page), `frequency` (including `-f`, rtl_tcp tune commands, and HTTP API writes)
is the requested frequency relative to the upconverter; the hardware tunes to
`frequency + upconverter`, reported as `actual_frequency`.

| Field | Type | Units / values | Read | Write |
|-------|------|----------------|------|-------|
| `device_index` | integer | Opened dongle index | yes | no |
| `serial` | string | USB serial string | yes | no |
| `listen_address` | string | Configured listen address for IQ/HTTP ports | yes | no |
| `frequency` | integer | Hz, unsigned 32-bit, relative to `upconverter` | yes | yes |
| `actual_frequency` | integer | Hz, hardware center frequency (`frequency + upconverter`) | yes | no |
| `upconverter` | integer | Upconverter offset in Hz (`0` = none); changing it retunes the hardware to keep `frequency` unchanged | yes | yes |
| `sample_rate` | integer | Hz, positive 32-bit | yes | yes |
| `gain` | integer | Tenths of a dB (e.g. `297` = 29.7 dB) | yes | yes |
| `gain_mode` | string | `"auto"` or `"manual"` (also accepts `0`/`1` or boolean) | yes | yes |
| `digital_agc` | boolean | RTL2832 demodulator digital AGC (`true`/`false`, also accepts `0`/`1` or `"on"`/`"off"`) | yes | yes |
| `direct_sampling` | integer | `0` = off/tuner, `1` = I-ADC input 1, `2` = Q-ADC input 2 | yes | yes |
| `ppm` | integer | Frequency correction in ppm | yes | yes |
| `bias_tee` | boolean | `true`/`false` (also accepts `0`/`1` or `"on"`/`"off"`) | yes | yes |
| `clients` | integer | Currently connected rtl_tcp I/Q clients | yes | no |
| `max_clients` | integer | Configured I/Q client limit | yes | no |
| `control_port` | integer | Configured control + IQ port | yes | no |
| `readonly_port` | integer | Configured read-only IQ port (`0` = disabled) | yes | no |
| `http_port` | integer | Configured HTTP API port (`0` = disabled) | yes | no |
| `tuner_type` | integer | `rtlsdr_tuner` enum value | yes | no |
| `gains` | array of integers | Supported tuner gains in tenths of a dB | yes | no |

#### `GET /api/settings`

Response:

```json
{
  "ok": true,
  "frequency": 100000000,
  "actual_frequency": 100000000,
  "upconverter": 0,
  "sample_rate": 2048000,
  "gain": 0,
  "gain_mode": "auto",
  "digital_agc": false,
  "direct_sampling": 2,
  "ppm": 999,
  "bias_tee": false,
  "clients": 0,
  "max_clients": 8,
  "control_port": 1234,
  "readonly_port": 1235,
  "http_port": 8090,
  "tuner_type": 5,
  "gains": [0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197,
            207, 229, 254, 280, 297, 328, 338, 364, 372, 386, 402,
            421, 434, 439, 445, 480, 496]
}
```

#### `GET /api/<field>`

Examples:

```bash
curl http://192.168.1.50:8090/api/frequency
# {"ok":true,"frequency":100000000}

curl http://192.168.1.50:8090/api/bias_tee
# {"ok":true,"bias_tee":false}

curl http://192.168.1.50:8090/api/clients
# {"ok":true,"clients":0,"max_clients":8}

curl http://192.168.1.50:8090/api/gains
# {"ok":true,"gains":[0,9,14,...]}
```

#### `POST` / `PUT /api/settings`

Any subset of writable fields may be sent. Omitted fields stay unchanged.
The response is the updated full settings object.

```bash
curl -X POST http://192.168.1.50:8090/api/settings \
  -H 'Content-Type: application/json' \
  -d '{
        "frequency": 7100000,
        "sample_rate": 2048000,
        "direct_sampling": 2,
        "gain_mode": "manual",
        "gain": 297,
        "digital_agc": false,
        "ppm": 999,
        "bias_tee": true
      }'
```

#### `POST` / `PUT /api/<field>`

Accepts either `{"value": ...}` or `{"<field>": ...}`:

```bash
curl -X POST http://192.168.1.50:8090/api/bias_tee \
  -H 'Content-Type: application/json' -d '{"value": true}'

curl -X POST http://192.168.1.50:8090/api/frequency \
  -H 'Content-Type: application/json' -d '{"frequency": 7100000}'

curl -X PUT http://192.168.1.50:8090/api/direct_sampling \
  -H 'Content-Type: application/json' -d '{"value": 0}'
```

#### `GET /api/events` (SSE)

Returns `200 OK` with `Content-Type: text/event-stream` and keeps the
connection open. Up to **16** concurrent SSE subscribers are supported; extra
subscribers receive `503`.

On connect the server sends an initial snapshot:

```text
retry: 2000
event: settings
data: {"ok":true,"frequency":100000000,...,"clients":0,"max_clients":8,...}

```

Every subsequent setting change or I/Q client connect/disconnect emits a new
event:

```text
event: settings
data: {"ok":true,"frequency":7100000,...,"clients":1,"max_clients":8,...}

```

The stream also sends a `: ping` comment every 15 seconds to keep the
connection alive. Test with:

```bash
curl -N http://192.168.1.50:8090/api/events
```

#### WebSocket `/api/ws`

Connect with a standard WebSocket upgrade. Up to **16** concurrent WebSocket
clients are supported. On connect the server sends the current full settings
JSON as a text frame. Clients may send JSON text frames containing any subset
of writable settings (multiple fields at once — for example frequency,
direct sampling, and bias-T together):

```json
{"frequency": 7100000, "bias_tee": true, "direct_sampling": 2}
```

Changes are applied and the updated full settings JSON is broadcast to all
WebSocket clients and SSE subscribers. Invalid JSON/fields receive an error
frame such as `{"ok":false,"error":"direct_sampling must be 0, 1, or 2"}`.
The server sends WebSocket ping frames every 15 seconds and handles pong/close
frames.

```javascript
const ws = new WebSocket("ws://192.168.1.50:8090/api/ws");
ws.onmessage = e => console.log(JSON.parse(e.data));
ws.onopen = () => ws.send(JSON.stringify({frequency: 7100000, bias_tee: true}));
```

#### Error responses

| HTTP status | Meaning |
|-------------|---------|
| `400` | Malformed HTTP/JSON, invalid field type/value, or missing value |
| `404` | Unknown path or endpoint |
| `405` | Method not allowed |
| `413` | Request body or `Content-Length` too large |
| `500` | Device rejected a setting or internal JSON build failed |
| `503` | Too many SSE subscribers |

Example error:

```json
{"ok":false,"error":"direct_sampling must be 0, 1, or 2"}
```

</details>

A tiny standard-library Python client is included in
[`contrib/rtl_tcp_api.py`](contrib/rtl_tcp_api.py).

<details>
<summary><strong>Python example — set bias-T from a remote PC</strong></summary>

```python
from rtl_tcp_api import RtlTcpApi

api = RtlTcpApi("192.168.1.50", port=8090)
print(api.get_settings())
print(api.set_bias_tee(True))        # enable bias-T
print(api.set_frequency(7_100_000))  # tune to 7.1 MHz
```

Or directly from the command line:

```bash
python3 contrib/rtl_tcp_api.py 192.168.1.50 bias-tee on
python3 contrib/rtl_tcp_api.py 192.168.1.50 bias-tee status
```

</details>

> The HTTP server has no authentication and binds the `-a` address. Expose
> port `8090` only on trusted networks or protect it with a firewall/reverse
> proxy.

---

## 🐳 Run with Docker Compose

The repository publishes release images on GHCR:

```text
ghcr.io/gbozo/rtl-sdr:latest
ghcr.io/gbozo/rtl-sdr:<release-tag>
```

The release image is based on Debian bookworm and contains the libraries,
headers, and all command-line utilities: `rtl_sdr`, `rtl_tcp`, `rtl_test`,
`rtl_fm`, `rtl_eeprom`, `rtl_adsb`, `rtl_power`, `rtl_biast`, `rtl_list`,
and `rtl_stream`.

### Install Docker (briefly)

On Debian/Ubuntu, install Docker Engine and the Compose plugin using Docker's
official convenience script or your distribution packages:

```bash
curl -fsSL https://get.docker.com | sudo sh
sudo systemctl enable --now docker
sudo usermod -aG docker "$USER"
newgrp docker
```

Verify with `docker run --rm hello-world`. See Docker's official installation
docs for other platforms.

### `docker-compose.yml`

The repo root [`docker-compose.yml`](docker-compose.yml) runs one `rtl_tcp`
container using [`contrib/compose/rtl_tcp/rtl_tcp.conf`](contrib/compose/rtl_tcp/rtl_tcp.conf)
and includes a `/health` curl healthcheck.

Ready-to-use folders:

- [`contrib/compose/rtl_tcp/`](contrib/compose/rtl_tcp/) — single dongle:
  `docker-compose.yml` + `rtl_tcp.conf`
- [`contrib/compose/sentinel/`](contrib/compose/sentinel/) — two dongles, one
  aggregated web control: `docker-compose.yml` + `rtl_tcp_sentinel.conf`

See the step-by-step guide for radio amateurs:
[`docs/docker_compose.md`](docs/docker_compose.md). It explains which config
values to edit (device, frequency, upconverter, ports), how to start/stop,
healthchecks, WebSDR, and old Ubuntu/Debian hosts.

Quick start from the repository root:

```bash
docker compose pull
docker compose up -d
docker compose ps
curl http://127.0.0.1:8090/health
```

The container needs access to the USB bus (`/dev/bus/usb`). If you use very
large USB transfers and the host has a tight usbfs limit, raise it on the
host:

```bash
echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb
```

Then point any rtl_tcp client at `<server-ip>:1234`, and open the control
page/API at `http://<server-ip>:8090/`. Up to 8 clients can connect
simultaneously; each client receives the standard RTL0 header and I/Q stream.

---

## 🔨 Build and test from source

Requirements: Linux/macOS, libusb-1.0, pthreads, and C11/C++11 compilers.

```bash
cmake -S . -B build -DBUILD_TESTING=ON -DENABLE_VKFFT=OFF
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure --timeout 60
(cd stream_client/go && go test -race -timeout 60s ./... && go vet ./...)
node stream_client/node/client.test.js
```

Hardware-free native tests can also be built without libusb:

```bash
cmake -S tests -B build-tests -DCMAKE_BUILD_TYPE=Release
cmake --build build-tests --parallel 4
ctest --test-dir build-tests --output-on-failure --timeout 60
```

`BUILD_TESTING` defaults to `OFF` for production-only C builds. CI covers
Linux GCC/Clang, macOS Clang, and Windows MSYS2/MinGW64 CPU builds, plus Linux
ASan/UBSan and TSan jobs for native tests. Go and Node client tests run
separately from CTest.

### Prebuilt release distributions

The release workflow (`.github/workflows/build.yml`) builds and attaches
driver + binaries archives to GitHub Releases for:

| Archive target | Platforms | Contents |
|----------------|-----------|----------|
| `linux-x86_64-gcc` / `linux-x86_64-clang` | Linux x86_64 | `librtlsdr.so` + static lib, headers, all CLI tools, udev rules |
| `linux-arm64` | Raspberry Pi OS/Debian arm64, Pi 3/4/5 64-bit | same Linux bundle |
| `linux-armhf` | Raspberry Pi OS/Debian armhf, Pi 2/3/4/5 32-bit | same Linux bundle |
| `macos-arm64` | Apple Silicon macOS | `librtlsdr.dylib` + static lib, headers, CLI tools |
| `macos-x86_64` | Intel macOS | same macOS bundle |
| `windows-x86_64` | Windows x86_64 (MSYS2/MinGW64 build) | `.exe` tools, `librtlsdr.dll` + import/static libs, headers, bundled `libusb`/winpthread runtime DLLs |

Each archive extracts to a staging root with `bin/`, `lib/`, `include/`,
`rtl-sdr.rules`, `README.md`, and `COPYING`; Linux/macOS binaries include a
relative runtime library path (`$ORIGIN/../lib` or `@loader_path/../lib`) so
the extracted folder works without installing to `/usr/local`. Linux/macOS
still need the system `libusb-1.0` runtime installed (or use the Docker image);
Windows includes the required MinGW runtime DLLs. `rtl_tcp_sentinel` and
`rtl_stream` are Unix-only and are not built on Windows. Raspberry Pi builds
use Debian bookworm glibc baseline; for older distros use the Docker image.

---

## 🚀 rtl_stream (alpha) — the next step

**Goal:** turn one dongle into a proper multi-channel SDR server. Instead of
forcing every client to receive the full raw capture rate and retune the
hardware, `rtl_stream` captures once and gives each client its own
independently channelized stream, plus an optional wideband FFT stream for
spectrum displays.

Implemented in this fork:

- Multiple independently channelized TCP clients over **RTLSTREAM/2**
  (`RT2R`, `RT2I`, `RT2F`, `RT2E` magic; big-endian headers and payloads).
- Per-client output rate selection with exact integer decimation ratios
  `1..4096`, multistage FIR filtering/decimation, frequency offset mixing via
  a signed NCO, and a nominal 10 Hz capture-center DC notch before mixing.
- Filtered bandwidth limits and validation of passband placement within the
  capture; raw mode is only allowed for equal input/output rate, full
  bandwidth, and zero offset (and still keeps the DC notch).
- Optional wideband FFT streaming: CPU backend by default, Blackman-Harris
  window, complex-sample hop continuity, configurable bin counts
  (`2..65536`). `ENABLE_VKFFT=ON` selects the experimental VkFFT/Vulkan
  backend at compile time; it is **not** a runtime CPU fallback.
- A mutex-protected copying ring between capture and clients. I/Q gaps
  disconnect affected readers; FFT gaps reset hop/accumulator/snapshot and
  disconnect old-generation subscribers. Retuning terminates the capture
  session and requires reconnecting after restarting with the new capture
  configuration.
- Rebuilt C, C++, Go, and Node clients under `stream_client/`, plus native
  tests and sanitizer CI coverage. See [`docs/rtl_stream.md`](docs/rtl_stream.md)
  and [`stream_client/README.md`](stream_client/README.md).

Try it locally:

```bash
rtl_list -j -p
rtl_stream -f 100.5M -s 2.4M -p 1234 -P 1235 -i 0
```

**Important limitations:** `rtl_stream` is experimental alpha software.
Sustained throughput, maximum client count, and real-hardware loss rates
have **not** been measured or guaranteed; synthetic unit tests do not prove
real-time capacity. The listener has no TLS or authentication and binds all
interfaces, so use it only on a trusted/protected network. RTLSTREAM/2 is
intentionally incompatible with version 1; rebuild clients from source
rather than using legacy tracked binaries.

---

## Historical upstream notes

The original project includes extensive notes on R820T tuner behavior,
extended tuning ranges, and low-side mixing heuristics. For upstream
documentation and historical context, see:

- https://gitea.osmocom.org/sdr/rtl-sdr
- https://github.com/osmocom/rtl-sdr
- http://sdr.osmocom.org/trac/wiki/rtl-sdr

This fork is maintained at https://github.com/gbozo/rtl-sdr.
