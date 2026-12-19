#!/usr/bin/env python3
"""Minimal Python client for the rtl_tcp HTTP/JSON control API.

Example from another machine on the network:

    from rtl_tcp_api import RtlTcpApi

    api = RtlTcpApi("192.168.1.50", port=8090)
    print(api.get_settings())
    print(api.set_bias_tee(True))       # enable bias-T
    print(api.set_frequency(7_100_000)) # tune to 7.1 MHz (relative to upconverter)

Command line example:

    python3 rtl_tcp_api.py 192.168.1.50 bias-tee on
    python3 rtl_tcp_api.py 192.168.1.50 bias-tee off
    python3 rtl_tcp_api.py 192.168.1.50 bias-tee status

Only the Python standard library is required.
"""

import argparse
import json
import sys
import urllib.error
import urllib.request


class RtlTcpApiError(RuntimeError):
    """Raised when the rtl_tcp API returns an error."""


class RtlTcpApi:
    def __init__(self, host, port=8090, timeout=5.0):
        self.host = host
        self.port = int(port)
        self.timeout = timeout
        self.base_url = f"http://{self.host}:{self.port}"

    def _request(self, method, path, payload=None):
        data = None
        headers = {}
        if payload is not None:
            data = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        request = urllib.request.Request(
            self.base_url + path,
            data=data,
            headers=headers,
            method=method,
        )
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                body = response.read().decode("utf-8")
        except urllib.error.HTTPError as exc:
            body = exc.read().decode("utf-8", "replace")
            try:
                message = json.loads(body).get("error", body)
            except json.JSONDecodeError:
                message = body
            raise RtlTcpApiError(f"HTTP {exc.code}: {message}") from None
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            raise RtlTcpApiError(f"request failed: {exc}") from None

        try:
            result = json.loads(body)
        except json.JSONDecodeError as exc:
            raise RtlTcpApiError(f"invalid JSON response: {exc}") from None
        if not result.get("ok"):
            raise RtlTcpApiError(result.get("error", "unknown API error"))
        return result

    def get_settings(self):
        return self._request("GET", "/api/settings")

    def set_settings(self, **settings):
        return self._request("POST", "/api/settings", settings)

    def get(self, field):
        return self._request("GET", f"/api/{field}")

    def set(self, field, value):
        return self._request("POST", f"/api/{field}", {"value": value})

    def set_frequency(self, frequency_hz):
        return self.set_settings(frequency=int(frequency_hz))

    def set_sample_rate(self, sample_rate_hz):
        return self.set_settings(sample_rate=int(sample_rate_hz))

    def set_gain(self, gain_tenths_db, manual=True):
        return self.set_settings(
            gain=int(gain_tenths_db),
            gain_mode="manual" if manual else "auto",
        )

    def set_gain_mode(self, manual):
        if isinstance(manual, bool):
            mode = "manual" if manual else "auto"
        else:
            value = str(manual).strip().lower()
            if value in ("1", "true", "manual"):
                mode = "manual"
            elif value in ("0", "false", "auto"):
                mode = "auto"
            else:
                raise ValueError("gain mode must be auto/manual or True/False")
        return self.set_settings(gain_mode=mode)

    def set_digital_agc(self, enabled):
        return self.set_settings(digital_agc=bool(enabled))

    def set_upconverter(self, offset_hz):
        return self.set_settings(upconverter=int(offset_hz))

    def set_direct_sampling(self, mode):
        return self.set_settings(direct_sampling=int(mode))

    def set_ppm(self, ppm):
        return self.set_settings(ppm=int(ppm))

    def set_bias_tee(self, enabled):
        return self.set_settings(bias_tee=bool(enabled))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="rtl_tcp host or IP address")
    parser.add_argument("--port", type=int, default=8090, help="HTTP API port")
    sub = parser.add_subparsers(dest="command", required=True)

    bias = sub.add_parser("bias-tee", help="control or query the bias-T")
    bias.add_argument("state", choices=["on", "off", "status"])

    agc = sub.add_parser("digital-agc", help="control or query RTL2832 digital AGC")
    agc.add_argument("state", choices=["on", "off", "status"])

    status = sub.add_parser("status", help="show all settings as JSON")
    del status

    args = parser.parse_args()
    api = RtlTcpApi(args.host, args.port)

    try:
        if args.command == "bias-tee":
            if args.state == "status":
                result = api.get("bias_tee")
            else:
                result = api.set_bias_tee(args.state == "on")
        elif args.command == "digital-agc":
            if args.state == "status":
                result = api.get("digital_agc")
            else:
                result = api.set_digital_agc(args.state == "on")
        elif args.command == "status":
            result = api.get_settings()
        else:
            parser.error("unknown command")
            return 2
        print(json.dumps(result, indent=2))
    except RtlTcpApiError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
