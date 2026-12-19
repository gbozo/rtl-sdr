# rtl_tcp_sentinel — multi-dongle supervisor and unified web control

`rtl_tcp_sentinel` runs multiple `rtl_tcp` instances from a single
configuration file, supervises and restarts them, talks to each child over a
private Unix-domain control socket, and exposes one aggregated web control
page and JSON API.

![rtl_tcp_sentinel web control](rtl_tcp_sentinel.png)

*The aggregated control page: device list, per-instance selection, frequency
and upconverter controls, sample rate, gain/AGC, direct sampling, PPM, bias-T,
and client/port information. The screenshot above is from a live instance
with an upconverter configured.*

![rtl_tcp_sentinel device list](rtl_tcp_sentinel_devices.png)

*The device list immediately under the header shows every dongle handled by the
sentinel, including its port-based identifier, device index, serial, tuner,
current actual/relative frequency and upconverter offset, sample rate, tuner
AGC, digital AGC, and connected client count.*

## How it works

```text
                    rtl_tcp_sentinel
              +---------------------------+
  Browser --->|  Aggregated HTTP/UI :8090 |--+--> /run/rtl_tcp/dongle0.sock --> rtl_tcp (device 0) --> 1234/1235
              |  /api/instances, /health  |  |
              +---------------------------+  +--> /run/rtl_tcp/dongle1.sock --> rtl_tcp (device 1) --> 1244/1245
                                                               |
                                                    generated child configs
```

- Each `[name]` section in the sentinel config becomes one `rtl_tcp` child
  process.
- The sentinel generates a per-child config file and writes it to
  `<socket_dir>/<name>.conf`. **Edit the sentinel config file, not the generated
  child configs.**
- Each child gets a Unix control socket (`<socket_dir>/<name>.sock` by default)
  and the same JSON API as `rtl_tcp`'s TCP web server. Children default to
  `http_port = 0` so the sentinel owns the single web port.
- The sentinel proxies `/api/instances/<name>/...` requests to the matching
  child socket, periodically polls instance health/settings for the web page,
  restarts exited children after `restart_delay` seconds, and terminates them
  on `SIGINT`/`SIGTERM`.
- **Save to config** persists runtime changes into the sentinel's own config
  file atomically. **Reload config** / `SIGHUP` re-reads the file and applies
  changes without restarting unchanged instances.

> The sentinel is a control/aggregation layer. It does **not** combine two
> dongles into one wider virtual I/Q stream; each child still has its own IQ
> ports and clients. Aggregated SSE/WebSocket proxying is not implemented — the
> web page polls `/api/instances`.

## Build and install

From the repository root:

```bash
cmake -S . -B build -DBUILD_TESTING=ON -DENABLE_VKFFT=OFF
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure --timeout 60
sudo cmake --install build --prefix /usr/local
```

This installs both `/usr/local/bin/rtl_tcp` (with Unix-socket support) and
`/usr/local/bin/rtl_tcp_sentinel`. The release container image in
`docker/Dockerfile.release` also installs both binaries (and `curl` for
container healthchecks).

## Quick start

Create `/etc/rtl_tcp_sentinel.conf`:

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
frequency = 100000000
upconverter = 0
sample_rate = 2048000
gain = 0
ppm = 0
direct_sampling = 0
buffers = 32
transfer_buffer_length = 262144
ring_slots = 1000
max_clients = 8

[dongle1]
device = 1
port = 1244
readonly_port = 1245
frequency = 100000000
upconverter = 0
sample_rate = 2048000
gain = 0
ppm = 0
direct_sampling = 0
buffers = 32
transfer_buffer_length = 262144
ring_slots = 1000
max_clients = 8
```

Run it in the foreground while testing:

```bash
sudo mkdir -p /run/rtl_tcp
sudo rtl_tcp_sentinel -C /etc/rtl_tcp_sentinel.conf
```

Then open `http://<server-ip>:8090/`. The device list will show
`dongle0:1234/1235` and `dongle1:1244/1245`, with each dongle's details.

Check health:

```bash
curl http://127.0.0.1:8090/health
# {"ok":true,"status":"healthy","instances":2,"healthy_instances":2}

curl http://127.0.0.1:8090/api/instances | python3 -m json.tool
```

Each child can also be queried directly over its Unix socket:

```bash
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/api/settings
curl --unix-socket /run/rtl_tcp/dongle0.sock http://localhost/health
```

## Configuration reference

Syntax:

- Sections are `[global]` (also `[sentinel]`) and one `[instance_name]` per
  dongle. Instance names may contain letters, digits, `_`, `-`, and `.`
  (maximum 63 characters); at most 32 instances.
- Keys are case-insensitive; `-` and `_` are interchangeable.
- Lines are `key = value` or `key value`. Lines starting with `#` or `;` are
  comments.
- Frequency values accept `k`/`M`/`G` suffixes (for example `7.1M`,
  `125M`).
- Boolean values accept `true/false`, `on/off`, `yes/no`, or `1/0`.

### Global options (`[global]` or before the first section)

| Key | Aliases | Default | Meaning |
|-----|---------|---------|---------|
| `address` | `listen`, `listen_address` | `127.0.0.1` | Sentinel web listen address; also the default child listen address when a section does not set `address` |
| `http_port` | `web_port` | `8090` | Sentinel aggregated web/API port (1–65535) |
| `rtl_tcp` | `rtl_tcp_bin`, `binary` | `rtl_tcp` | Path or executable name used to spawn children |
| `socket_dir` | `runtime_dir` | `/tmp/rtl_tcp_sentinel` | Directory for generated child configs and Unix control sockets; created if missing |
| `restart_delay` | — | `2` | Seconds to wait before restarting an exited child |

### Per-instance options (`[dongle0]`, `[dongle1]`, ...)

| Key | Meaning |
|-----|---------|
| `enabled` | Sentinel-only boolean; `false` keeps the section but does not start/proxy it |
| `socket` (aliases `control_socket`, `unix_socket`) | Optional Unix control socket path; relative paths are relative to `socket_dir`; default `<socket_dir>/<name>.sock`; max 107 characters |
| `address` | Child rtl_tcp listen address; defaults to the global `address` |
| `port` | Child control + IQ TCP port (default `1234` in rtl_tcp) |
| `readonly_port` | Child read-only IQ port; `0` disables (default `1235`) |
| `http_port` | Child's own TCP web port; **forced to `0` by default** so the sentinel owns the web port. Set explicitly only if you also want the child's own web UI |
| `frequency` | Startup center frequency in Hz, **relative to `upconverter`** |
| `upconverter` | Upconverter offset in Hz (added to all tune requests; default `0`) |
| `sample_rate` | Sample rate in Hz (default `2048000`) |
| `gain` | Tuner gain in dB; `0` = automatic tuner gain, non-zero = manual gain |
| `device` | Device index or USB serial (`0`, `1`, or a serial string) |
| `ppm` | Frequency correction in ppm |
| `digital_agc` | RTL2832 demodulator digital AGC boolean (default off) |
| `bias_tee` | Bias-T on GPIO pin 0 boolean (default off) |
| `direct_sampling` | `0` off/tuner, `1` I-ADC input 1, `2` Q-ADC input 2, or boolean (`true` = mode 2) |
| `buffers` | Number of USB transfer buffers |
| `transfer_buffer_length` | USB transfer buffer length in bytes; multiple of 512, max `262144` |
| `ring_slots` | Ring buffer slots (rounded up to a power of two) |
| `max_clients` | Maximum concurrent IQ clients (1–8) |

Additional aliases accepted by the child config parser include `addr`,
`ro_port`, `web_port`, `freq`, `samplerate`, `dev`, `agc`, `slots`, and
`clients`.

Notes:

- Child config files generated by the sentinel live at
  `<socket_dir>/<name>.conf` with mode `0600`.
- If several cheap RTL-SDR dongles report the same USB serial, use different
  `device` indices; if serials are unique, using a serial is more stable across
  USB unplug/replug.
- Every instance needs unique `port` and `readonly_port` values.

## Web control, API, save and reload

The aggregated page polls `/api/instances` every second. It shows the device
list after the header and per-instance controls below it.

| Method | Endpoint | Description |
|--------|----------|-------------|
| `GET` | `/` | Aggregated control page |
| `GET` | `/health` (alias `/api/health`) | `200` only when all enabled instances are healthy; `503` otherwise |
| `GET` | `/api/instances` | All instances: name, enabled, PID, socket, health, settings |
| `GET/POST/PUT` | `/api/instances/<name>/settings` | Proxy to that instance's `/api/settings` |
| `GET/POST/PUT` | `/api/instances/<name>/<field>` | Proxy to that instance's `/api/<field>` |
| `GET` | `/api/instances/<name>/health` | Proxy to that instance's `/health` |
| `POST/PUT` | `/api/instances/<name>/save` | Save that instance's current settings to the sentinel config |
| `POST/PUT` | `/api/save` (alias `/api/config/save`) | Save all enabled instances' current settings |
| `POST/PUT` | `/api/reload` (alias `/api/config/reload`) | Reload the config file and apply changes |

Health behavior:

- A child `/health` is `200` while the dongle initialized and USB capture is
  running; it changes to `503` before initialization, during shutdown, or if
  USB capture stops (for example after unplug).
- Sentinel `/health` is `200` only if all enabled instances are running and
  healthy. Disabled sections are ignored. If one enabled dongle is down, the
  body reports counts such as `"healthy_instances":1,"instances":2` and the
  HTTP status is `503`.
- An unplugged dongle leaves its `rtl_tcp` child process alive but unhealthy;
  the sentinel reports `503` and does not restart that child until the process
  exits.

**Save to config:**

- Web button **Save to config** or `POST /api/save`.
- Saves `frequency`, `upconverter`, `sample_rate`, `gain`, `ppm`,
  `digital_agc`, `direct_sampling`, and `bias_tee` into the existing sentinel
  config file.
- Rewrites atomically through a temp file + rename, preserving comments,
  global options, section order, and unrelated keys.
- The config file must be writable inside the container/bind mount. If mounted
  read-only, Save returns an error.

**Reload config:**

- Web button **Reload config**, `POST /api/reload`, or `kill -HUP <pid>`.
- Validates the new file first; on failure the old configuration keeps
  running.
- Unchanged running instances are kept (same PID and stream). Changed or
  removed instances are stopped; changed/new enabled instances are started.
- Global `address`/`http_port` changes rebind the sentinel listener.

## Systemd unit example

```ini
[Unit]
Description=RTL-SDR TCP Sentinel (multi-dongle)
Wants=network-online.target
After=network-online.target

[Service]
ExecStartPre=-/bin/echo 0 > /sys/module/usbcore/parameters/usbfs_memory_mb
ExecStartPre=/bin/sleep 2
ExecStart=/usr/local/bin/rtl_tcp_sentinel -C /etc/rtl_tcp_sentinel.conf
ExecReload=/bin/kill -HUP $MAINPID
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now rtl-tcp-sentinel.service
sudo systemctl reload rtl-tcp-sentinel.service   # sends SIGHUP
```

## Docker Compose with two dongles and WebSDR

The release image contains both `rtl_tcp` and `rtl_tcp_sentinel`. A single
sentinel container can manage both dongles on the host, while the sentinel
exposes one web control port and proxies control to each child internally.

A ready-to-run folder with these two files is provided at
[`contrib/compose/sentinel/`](../contrib/compose/sentinel/). The example
`rtl_tcp_sentinel.conf` for two dongles is:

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
sample_rate = 2.048M
gain = 0
ppm = 0
digital_agc = false
bias_tee = false

[dongle1]
device = 1
port = 1244
readonly_port = 1245
frequency = 14.2M
upconverter = 125M
sample_rate = 2.048M
gain = 0
ppm = 0
digital_agc = false
bias_tee = false
```

Example `docker-compose.yml`:

```yaml
services:
  rtl-tcp-sentinel:
    image: ghcr.io/gbozo/rtl-sdr:latest
    container_name: rtl-tcp-sentinel
    restart: always
    devices:
      - /dev/bus/usb:/dev/bus/usb
    volumes:
      - ./rtl_tcp_sentinel.conf:/etc/rtl_tcp_sentinel.conf
    ports:
      - "1234:1234/tcp" # dongle0 control + IQ
      - "1235:1235/tcp" # dongle0 read-only IQ
      - "1244:1244/tcp" # dongle1 control + IQ
      - "1245:1245/tcp" # dongle1 read-only IQ
      - "8090:8090/tcp" # sentinel aggregated web/API
    command: ["rtl_tcp_sentinel", "-C", "/etc/rtl_tcp_sentinel.conf"]
    healthcheck:
      test: ["CMD", "curl", "-fsS", "http://127.0.0.1:8090/health"]
      interval: 30s
      timeout: 5s
      retries: 3
      start_period: 15s

  # WebSDR (PA3FWM) example service. Replace the image/volume with your
  # WebSDR container or deployment. WebSDR connects to the children over
  # the compose network using the rtl_tcp network source:
  #   receiver/band 0 -> rtl-tcp-sentinel:1234  (control + IQ)
  #   receiver/band 1 -> rtl-tcp-sentinel:1244  (control + IQ)
  # or use the read-only ports 1235 / 1245 for display-only consumers.
  websdr:
    image: your-websdr-image:latest
    container_name: websdr
    restart: always
    depends_on:
      - rtl-tcp-sentinel
    ports:
      - "8080:8080/tcp" # WebSDR web UI
    volumes:
      - ./websdr.conf:/etc/websdr.conf:ro
```

Notes for the two-dongle + WebSDR setup:

- The `devices:` mapping passes the host USB bus into the sentinel container.
  On hosts with many USB devices, use `device` serials in the config if the
  kernel enumeration order is not stable.
- The bind mount for `rtl_tcp_sentinel.conf` is intentionally writable so the
  web **Save to config** button works. Use `:ro` only if you do not want saves.
- Both dongle IQ ports are published on the host; if only WebSDR needs them
  inside Compose, you can remove the host `ports:` for `1234`/`1235`/`1244`/
  `1245` and let containers use the compose service name.
- WebSDR talks directly to each child's rtl_tcp port for IQ/tuning. The
  sentinel's device list and health endpoint still reflect the children, and
  the sentinel web page can control either child. If a WebSDR receiver retunes
  a child directly, use **Save to config** in the sentinel if you want that
  tuning persisted for the next restart.
- If your WebSDR build uses direct RTL-SDR access instead of the `rtl_tcp`
  network source, do not give it the same dongles at the same time; run either
  WebSDR-direct or the sentinel's rtl_tcp children.
- The `rtl_tcp_sentinel` healthcheck uses `curl`, which is included in the
  runtime image. Use `-w 0` for a child only if you do not need its TCP web
  port; the sentinel still reaches it through its Unix socket.

Raise the host usbfs buffer allowance if you use large USB transfers:

```bash
echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb
```

Then:

```bash
docker compose pull
docker compose up -d
docker compose logs -f rtl-tcp-sentinel
docker compose down
```

A beginner-friendly Compose walkthrough (including config editing, healthchecks,
PA3FWM WebSDR in the same container image, old-PC Docker installation and
troubleshooting) is in [`docs/docker_compose.md`](docker_compose.md). The
ready-to-run files are
[`contrib/compose/sentinel/docker-compose.yml`](../contrib/compose/sentinel/docker-compose.yml)
and
[`contrib/compose/sentinel/rtl_tcp_sentinel.conf`](../contrib/compose/sentinel/rtl_tcp_sentinel.conf).
The optional sentinel Compose WebSDR block uses the same image and mount
pattern as [`contrib/compose/rtl_tcp-websdr/`](../contrib/compose/rtl_tcp-websdr/).

## Old Linux distributions: run inside Docker

You do not need to upgrade an old host distribution to run current `rtl_tcp`
and `rtl_tcp_sentinel` binaries. Docker containers bring their own userland
and libraries while using the host kernel and USB devices.

For example, on an old Ubuntu 16.04 machine:

1. Install Docker Engine and Docker Compose using Docker's instructions for
   that distribution.
2. Add your user to the `docker` group (or use `sudo`).
3. Put the `docker-compose.yml` and `rtl_tcp_sentinel.conf` above in a
   directory and run `docker compose up -d`.
4. Pass `/dev/bus/usb` through (`devices:` in Compose) and set
   `echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb` on the
   host if needed.

This project has been run on an Ubuntu 16 host with Docker, using the container
image to avoid old host-library/glibc mismatches. The same approach works on
other old distributions with a kernel recent enough for Docker and USB
passthrough.

## Security and limitations

- The sentinel HTTP API and child rtl_tcp/read-only ports have **no TLS or
  authentication**. Bind to `127.0.0.1` when only local access is needed, or
  firewall them and use them only on trusted networks.
- Unix control sockets are created with mode `0660`; control access to the
  socket directory accordingly.
- The sentinel is a prototype supervisor/aggregation layer: it does not
  proxy SSE/WebSocket streams, does not provide a channelizer/virtual wideband
  stream, and leaves real-time DSP to `rtl_tcp`/`rtl_stream` and external
  clients.
- An unplugged dongle makes its child report unhealthy (`/health` 503); the
  child process remains alive until restarted. The sentinel reports the
  aggregate as unhealthy while any enabled child is unhealthy.
