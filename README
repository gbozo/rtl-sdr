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

---

## ⭐ Multi-client `rtl_tcp` — share one dongle with up to 8 clients

The headline feature of this fork is a reworked `rtl_tcp` server built to be
shared. Instead of accepting one TCP connection and locking everyone else
out, one RTL-SDR dongle can stream live I/Q data to **up to 8 concurrent
clients** at the same time — for example WebSDR, SDR#, GQRX, SDR++, or your
own scripts all connected to the same receiver.

**One dongle. Up to 8 clients. All listening at once.**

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

| Option | Meaning | Default |
|--------|---------|---------|
| `-a <addr>` | Listen address | `127.0.0.1` |
| `-p <port>` | Listen port | `1234` |
| `-f <Hz>` | Center frequency to tune to | `100000000` |
| `-g <dB>` | Tuner gain; `0` = automatic gain | `0` |
| `-s <Hz>` | Sample rate | `2048000` |
| `-d <index\|serial>` | Device index or serial number | `0` |
| `-P <ppm>` | Frequency correction in ppm | `0` |
| `-T` | Enable bias-T on GPIO pin 0 (supported dongles) | off |
| `-D` | Enable direct sampling at startup (input 2 / Q branch) | off |
| `-b <n>` | Number of USB transfer buffers | `15` (library default) |
| `-L <bytes>` | USB transfer buffer length; multiple of 512, max 262144 | `65536` |
| `-n <slots>` | Ring buffer slots; rounded up to a power of two | `512` |
| `-c <clients>` | Maximum concurrent clients (1–8) | `8` |

Example command matching the recommended production configuration:

```bash
rtl_tcp -L 262144 -a 0.0.0.0 -p 1234 -b32 -n 1000 -g 0 -d 0 -P 999 -c 8 -D 2
```

Direct sampling is enabled with `-D` at startup. On the wire, the standard
rtl_tcp command byte `0x09` (`set direct sampling`) lets a client switch
between tuner mode, I-ADC, and Q-ADC at runtime; as with all tuner commands,
this affects the shared dongle for all connected clients.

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

The repo includes a ready-to-use [`docker-compose.yml`](docker-compose.yml).
Save this as `docker-compose.yml` and run `docker compose up -d`:

```yaml
services:
  rtl-tcp:
    image: ghcr.io/gbozo/rtl-sdr:latest
    container_name: rtl-tcp
    restart: always
    devices:
      - /dev/bus/usb:/dev/bus/usb
    ports:
      - "1234:1234/tcp"
    command:
      - rtl_tcp
      - -L
      - "262144"
      - -a
      - 0.0.0.0
      - -p
      - "1234"
      - -b32
      - -n
      - "1000"
      - -g
      - "0"
      - -d
      - "0"
      - -P
      - "999"
      - -c
      - "8"
      - -D
      - "2"
```

Start, inspect, and stop it with:

```bash
docker compose pull
docker compose up -d
docker compose logs -f rtl-tcp
docker compose down
```

The container needs access to the USB bus (`/dev/bus/usb`). If you use very
large USB transfers and the host has a tight usbfs limit, raise it on the
host (the systemd example does this):

```bash
echo 0 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb
```

> Note: `-D` is a boolean flag that enables direct sampling input 2/Q. The
> trailing `2` after `-D` matches the production service unit and is ignored by
> `rtl_tcp` as a positional argument.

Then point any rtl_tcp client at `<server-ip>:1234`. Up to 8 clients can
connect simultaneously; each client receives the standard RTL0 header and
I/Q stream.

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
Linux GCC/Clang and macOS Clang CPU builds, plus Linux ASan/UBSan and TSan
jobs for native tests. Go and Node client tests run separately from CTest.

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
