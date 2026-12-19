# Running rtl_tcp / rtl_tcp_sentinel with Docker Compose

This guide is written as a practical step-by-step recipe. You do not need to
build anything on the host, and you do not need a brand-new Linux installation.
Docker containers bring their own libraries, so they can run current binaries on
an old distribution (for example an Ubuntu 16 radio PC) as long as the host
kernel supports Docker and USB passthrough.

## Which example do I need?

There are two ready-to-use folders in this repository:

| Folder | Use it when | Web control |
|--------|-------------|-------------|
| `contrib/compose/rtl_tcp/` | You have **one** RTL-SDR dongle | One page on port `8090` |
| `contrib/compose/sentinel/` | You have **two or more** dongles and want one page for all of them | Aggregated page on port `8090` |
| `contrib/compose/rtl_tcp-websdr/` | You have one dongle and want to run **PA3FWM WebSDR** in the same container image | `rtl_tcp` page on `8090`, WebSDR on `8073` |

Each folder contains both files you need:

```text
contrib/compose/rtl_tcp/
  docker-compose.yml
  rtl_tcp.conf

contrib/compose/sentinel/
  docker-compose.yml
  rtl_tcp_sentinel.conf

contrib/compose/rtl_tcp-websdr/
  docker-compose.yml
  rtl_tcp.conf
  websdr/
    entrypoint.sh
    README.txt
    (copy websdr-dist11/ and pub/ from your WebSDR distribution here)
```

You only edit the `.conf` file for your station. The `docker-compose.yml` file
starts the container, passes the USB devices through, publishes the ports, and
has a healthcheck built in.

## 1. Install Docker (old radio PC friendly)

You need Docker Engine and the Compose v2 plugin (`docker compose`, with a
space, not only old `docker-compose`). On an old Ubuntu 16 machine, follow
Docker's installation instructions for that release, or install the current
Docker packages/static binaries if the distribution repositories are too old.

Quick check once installed:

```bash
docker --version
docker compose version
```

You should see something like `Docker Compose version v2.x`. If
`docker compose` is not recognized, install the Compose v2 plugin or the current
standalone Compose binary before continuing.

Add your normal user to the `docker` group (optional; log out and back in after
doing this), or put `sudo` in front of Docker commands:

```bash
sudo usermod -aG docker "$USER"
```

On old kernels you may need to raise the USBFS memory limit used by large USB
transfers:

```bash
echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb
```

To make that permanent, ask systemd or `/etc/rc.local` to run it at boot.

## 2. Find your dongle(s)

With one dongle, `device = 0` is normally fine. With several dongles, listing
their USB serials makes the configuration stable across unplug/replug:

```bash
rtl_test
# or, if rtl_test is not installed on the host:
lsusb -v 2>/dev/null | grep -E 'iSerial|idVendor|idProduct'
```

Cheap dongles often all show the same serial (for example `00000001`). If the
serials are identical, use `device = 0`, `device = 1`, ... instead. If serials
are unique, you can write `device = 12345678` in the config file.

Remember the physical rule for an upconverter:

```text
actual dongle frequency = wanted (relative) frequency + upconverter offset
```

Example: `upconverter = 125M` and `frequency = 7.1M` tunes the dongle to
`132.1 MHz`. The web page shows both the relative frequency and the actual RF
frequency.

## 3. Single dongle with rtl_tcp

Get the example folder onto the machine (clone the repository or copy the
folder from a USB stick), then edit the configuration:

```bash
cd rtl-sdr/contrib/compose/rtl_tcp
nano rtl_tcp.conf
```

The important settings in `rtl_tcp.conf`:

```ini
address = 0.0.0.0
port = 1234
readonly_port = 1235
http_port = 8090

frequency = 100000000
upconverter = 0
sample_rate = 2048000

gain = 0
device = 0
ppm = 999
direct_sampling = 2
```

Change what applies to your station:

- `device`: `0` for the first dongle, or a serial string.
- `frequency`: wanted frequency in Hz; `7.1M` means 7.1 MHz. This is relative
  to `upconverter`.
- `upconverter`: `0` with no converter, or `125M` for a 125 MHz converter.
- `sample_rate`: `2048000` (2.048 MSPS) is a safe starting point; `2.4M` is also
  common. Maximum is `3200000`, but above 2.4 MSPS may drop samples.
- `gain`: `0` = automatic gain; otherwise tuner gain in dB.
- `ppm`: crystal error correction; start at `0` and adjust if needed.
- `direct_sampling`: `0` = normal tuner input, `2` = Q-branch direct sampling
  (often used for HF with some dongles). Use `0` if you use an upconverter on
  the antenna input.

Now start it:

```bash
docker compose up -d
```

Check that it is running and healthy:

```bash
docker compose ps
curl http://127.0.0.1:8090/health
```

You should see `healthy` in `docker compose ps` and JSON like:

```json
{"ok":true,"status":"healthy","dongle_initialized":true}
```

Open the control page in a browser on another machine:

```text
http://<radio-pc-ip>:8090/
```

Point your SDR program at:

- `<radio-pc-ip>:1234` — normal control + I/Q port (your SDR software can
  change frequency)
- `<radio-pc-ip>:1235` — read-only I/Q port (good for a second display client
  that must not retune the dongle)

Stop it with:

```bash
docker compose down
```

## 4. Two dongles with rtl_tcp_sentinel

Go to the sentinel folder:

```bash
cd rtl-sdr/contrib/compose/sentinel
nano rtl_tcp_sentinel.conf
```

Edit both `[dongle0]` and `[dongle1]` sections. Important: every dongle needs
its own `port` and `readonly_port`:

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

[dongle1]
device = 1
port = 1244
readonly_port = 1245
frequency = 14.2M
upconverter = 125M
```

Start it:

```bash
docker compose up -d
docker compose ps
```

The sentinel container has a healthcheck against its aggregate `/health`. It
only reports healthy when **all enabled dongles** are healthy. If one dongle is
unplugged or not initialized, `docker compose ps` shows `unhealthy` and:

```bash
curl http://127.0.0.1:8090/health
# {"ok":false,"status":"unhealthy","instances":2,"healthy_instances":1}
```

Open the single aggregated web control page:

```text
http://<radio-pc-ip>:8090/
```

The device list under the header shows each dongle (for example
`dongle0:1234/1235` and `dongle1:1244/1245`) with index, serial, tuner,
actual/relative frequency and upconverter offset, sample rate, tuner AGC,
digital AGC and connected clients.

From the page you can:

- Select a dongle from the list or tabs.
- Tune frequency, change step, use `±step`, `±x2`, `±x10`.
- Change the upconverter offset live.
- Change sample rate, gain/AGC, direct sampling, PPM and bias-T.
- Click **Save to config** to write the current settings back into
  `rtl_tcp_sentinel.conf` (so the config file mount must stay writable).
- Click **Reload config** after editing `rtl_tcp_sentinel.conf` by hand. On the
  command line the equivalent is:

  ```bash
  docker compose kill -s HUP rtl-tcp-sentinel
  ```

The child IQ ports are also published:

- `1234`/`1235` — dongle 0 control+IQ / read-only IQ
- `1244`/`1245` — dongle 1 control+IQ / read-only IQ

### Optional: WebSDR with the sentinel

The sentinel folder's Compose file has a commented-out WebSDR service block.
It uses the **same** `ghcr.io/gbozo/rtl-sdr:latest` image as the sentinel; put
your WebSDR files in `./websdr/` (see the next section). Uncomment it and point
WebSDR's rtl_tcp sources at the children over the Compose network:

- dongle 0: `rtl-tcp-sentinel:1234` (or read-only `1235`)
- dongle 1: `rtl-tcp-sentinel:1244` (or read-only `1245`)

## 5. Single dongle + PA3FWM WebSDR in the same image

The PA3FWM WebSDR ships its own prebuilt `websdr64` binary, so on an old radio
PC you do not need to install WebSDR libraries or compile anything on the host.
Our `ghcr.io/gbozo/rtl-sdr:latest` runtime image already contains the runtime
libraries `websdr64` needs (and the bundled legacy crypto/PNG copies), so the
same image can run both `rtl_tcp` and WebSDR. This is a working pattern used on
an old machine:

1. Copy the ready folder to your machine (or use the repository copy):

   ```bash
   cd rtl-sdr/contrib/compose/rtl_tcp-websdr
   ```

2. Put your PA3FWM WebSDR distribution into `./websdr/`:

   ```text
   websdr/
     entrypoint.sh
     websdr.cfg.example
     websdr-dist11/
       websdr64
       websdr.cfg        (copy websdr.cfg.example here and edit)
       cty.dat
       pub2/
       ...
     pub/
   ```

   Copy `websdr.cfg.example` from the folder to
   `websdr/websdr-dist11/websdr.cfg` and adjust hostname, email, band and
   frequency for your station. The example is set up for port `8073`, the
   read-only rtl_tcp source `!rtlsdr rtl-tcp:1235 3`, `samplerate 1536000`,
   `centerfreq 1290` kHz, `progfreq 126290` kHz (126.290 MHz actual /
   ~1.29 MHz displayed with the 125 MHz upconverter offset).

   The included `websdr/entrypoint.sh` is:

   ```bash
   #!/bin/bash
   cd /opt/websdr/websdr-dist11/
   sleep 3
   exec ./websdr64
   ```

   Adjust it if your WebSDR folder/binary path differs. You can delete an old
   `core` dump file in `websdr-dist11/` if one is lying around.

3. Edit `rtl_tcp.conf` for your dongle. The example folder is based on a
   working setup with `device = 3`, `frequency = 126289000`,
   `sample_rate = 1536000`, digital AGC enabled, and so on — change these to
   your station. The Compose file publishes `rtl_tcp` on `127.0.0.1` only
   (`1234`, `5904→1235`, `8090`), while WebSDR's port `8073` is exposed:

   ```yaml
   services:
     websdr:
       image: ghcr.io/gbozo/rtl-sdr:latest
       container_name: websdr-paw3fm
       restart: always
       depends_on:
         - rtl-tcp
       ports:
         - "8073:8073/tcp"
       entrypoint: ["/opt/websdr/entrypoint.sh"]
       volumes:
         - ./websdr:/opt/websdr
       logging:
         driver: "json-file"
         options:
           max-file: "5"
           max-size: "10m"

     rtl-tcp:
       image: ghcr.io/gbozo/rtl-sdr:latest
       container_name: rtl-tcp
       restart: always
       devices:
         - /dev/bus/usb:/dev/bus/usb
       volumes:
         - ./rtl_tcp.conf:/etc/rtl_tcp.conf:ro
       ports:
         - "127.0.0.1:1234:1234/tcp"
         - "127.0.0.1:5904:1235/tcp"
         - "127.0.0.1:8090:8090/tcp"
       command: ["rtl_tcp", "-C", "/etc/rtl_tcp.conf"]
       healthcheck:
         test: ["CMD", "curl", "-fsS", "http://127.0.0.1:8090/health"]
         interval: 30s
         timeout: 5s
         retries: 3
         start_period: 15s
   ```

4. In WebSDR's own configuration, point its rtl_tcp source(s) at the Compose
   service name and port:

   ```text
   rtl-tcp:1234       control + IQ (rtl_tcp container)
   rtl-tcp:1235       read-only IQ inside the Compose network
   ```

   Do **not** use `127.0.0.1:1234` inside the WebSDR container unless you run
   the service with `network_mode: host`; in normal Compose networking
   `127.0.0.1` is the WebSDR container itself. The host mapping
   `127.0.0.1:5904:1235` is only for programs on the host (for example a local
   display client).

5. Start it:

   ```bash
   docker compose up -d
   docker compose ps
   docker compose logs -f
   ```

   Open `http://<radio-pc-ip>:8073/` for WebSDR and
   `http://127.0.0.1:8090/` (or via SSH tunnel) for `rtl_tcp` web control.

Notes:

- `privileged: true` is **not** required in the included Compose file. Prefer
  raising the host USBFS limit (`echo 0 | sudo tee
  /sys/module/usbcore/parameters/usbfs_memory_mb`); uncomment `privileged: true`
  only if your old host needs it for USB access.
- WebSDR and `rtl_tcp` share one dongle; WebSDR sends tune commands to
  `rtl-tcp:1234`, so the frequency in `rtl_tcp.conf` may be changed by WebSDR
  while running. Use the `rtl_tcp` web page/API for diagnostics and health.
- `rtl_tcp`'s health endpoint still reflects the dongle: if the dongle is
  unplugged, `/health` becomes `503` and the container becomes `unhealthy`.

## 6. Day-to-day commands

Run these inside the folder that contains your `docker-compose.yml`:

```bash
# start/update container in background
docker compose up -d

# show status and health
docker compose ps

# live logs
docker compose logs -f

# stop and remove container (config file stays on disk)
docker compose down

# pull a rebuilt image after a new release, then recreate
docker compose pull
docker compose up -d

# restart without changing config
docker compose restart

# open a shell in the container if needed
docker compose exec rtl-tcp sh          # or: rtl-tcp-sentinel
```

Health endpoint from the host:

```bash
curl http://127.0.0.1:8090/health
```

If you change the web port in the config or component, update the `ports:`
mapping in `docker-compose.yml` too and use the new host port in the curl/browser
URL.

## 7. Healthcheck notes

Both example Compose files use:

```yaml
healthcheck:
  test: ["CMD", "curl", "-fsS", "http://127.0.0.1:8090/health"]
  interval: 30s
  timeout: 5s
  retries: 3
  start_period: 15s
```

- `rtl_tcp` returns `503` until the dongle is initialized and capture is
  running; after that `/health` is `200` while capture is healthy. If the dongle
  is unplugged, health changes to `503`.
- `rtl_tcp_sentinel` returns `503` if any enabled child is unhealthy, `200`
  only when all enabled children are healthy.
- The runtime image includes `curl`, which is why the healthcheck can use curl
  directly.
- `start_period` gives the dongle time to initialize at startup; two dongles in
  the sentinel example get `20s`.
- If you disable the web port (`http_port = 0` / `-w 0`), remove the
  healthcheck; there is no HTTP port for it to query.
- If Docker/Compose complains `Unsupported config option for services...:
  'healthcheck'`, your Compose implementation is too old (Compose file format
  2.0). Install a current Docker Compose v2. As a temporary fallback, remove the
  `healthcheck:` block and check `/health` from the host with curl/cron or make
  dependent containers wait in a shell loop.

## 8. Troubleshooting

**`docker compose ps` says `unhealthy` / `/health` is 503**

- Look at `docker compose logs -f` for `Failed to open`, `usb_open error`, or
  `USB capture stopped`.
- Check the dongle is plugged in and passed through (`devices:` with
  `/dev/bus/usb:/dev/bus/usb`).
- If another program on the host (or another container) already owns the
  dongle, stop it first. Only one process can open a dongle at a time.
- Check `device =` index/serial and that two sentinel sections do not use the
  same dongle or the same IQ ports.
- After a replug, `rtl_tcp` reports unhealthy and does not reinitialize the
  dongle by itself; restart the container/service (`docker compose restart`).

**Container starts and immediately exits**

- Check `docker compose logs`; usually a typo in the `.conf` file is reported
  with the file and line number.
- Make sure the config file path in `volumes:` matches the file in the folder
  (the compose file uses `./rtl_tcp.conf` or `./rtl_tcp_sentinel.conf`).

**Port already in use**

- Change the host side of the `ports:` mapping, or stop the other rtl_tcp /
  web server using `1234`, `1235`, or `8090`.

**`usbfs_memory_mb` / `Failed to submit transfer` warnings**

- Run on the host:

  ```bash
  echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb
  ```

  or reduce `transfer_buffer_length` in the config.

**Old Ubuntu/Debian host**

- Keep the host kernel and USB permissions as they are; run Docker and these
  containers instead of installing new `rtl_tcp` binaries (or WebSDR
  libraries) on the host. The container has its own newer userland libraries
  and already includes the libraries needed by the PA3FWM WebSDR binary.
- This project has been run on an Ubuntu 16 host with Docker using the same
  container image for `rtl_tcp` and WebSDR.
- If the host is 32-bit or has a very old kernel without Docker support, use a
  small 64-bit machine (Raspberry Pi/old PC) with Docker instead.

**Security reminder**

- `rtl_tcp` and the sentinel web/API have no password or TLS. Do not expose
  ports `1234`, `1235`, `8090`, etc. directly to the Internet. Use them on your
  local network, or protect them with a firewall/VPN/reverse proxy.
