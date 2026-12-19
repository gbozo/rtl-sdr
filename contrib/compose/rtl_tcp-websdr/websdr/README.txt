Put your PA3FWM WebSDR files here so the container can mount this directory
at /opt/websdr:

  entrypoint.sh          (included template; adjust if your layout differs)
  websdr.cfg.example     (example PA3FWM WebSDR config; copy into websdr-dist11/websdr.cfg and edit)
  websdr-dist11/         (contains websdr64, websdr.cfg, pub2/, cty.dat, ...)
  pub/                   (optional web files used by your WebSDR setup)

You do not need to install WebSDR libraries or compile anything on the host.
The ghcr.io/gbozo/rtl-sdr:latest image already contains the runtime libraries
needed by the WebSDR binary, and the Compose example runs WebSDR in that image.

Point WebSDR's rtl_tcp source at the rtl-tcp service on the Compose network:

  rtl-tcp:1234           control + IQ (single-dongle example)
  rtl-tcp-sentinel:1234  control + IQ (sentinel dongle0, two-dongle example)
  rtl-tcp-sentinel:1244  control + IQ (sentinel dongle1, two-dongle example)

Inside the WebSDR configuration, 127.0.0.1 refers to the WebSDR container
itself, not the rtl-tcp container, unless network_mode: host is used.

The included websdr.cfg.example matches the two-service Compose example:
tcpport 8073, device !rtlsdr rtl-tcp:1235 3 (read-only rtl_tcp port inside
the Compose network), samplerate 1536000, centerfreq 1290 kHz with
progfreq 126290 kHz, and the MW band. Edit hostname/email/antenna/frequency
and copy it to websdr-dist11/websdr.cfg before starting.
