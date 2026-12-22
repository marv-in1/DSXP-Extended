#!/usr/bin/env python3
"""Optional local HTTPS->HTTP proxy for internet radio on the DSi.

The DSi has no TLS stack in homebrew, so DSXP can only open plain-HTTP
stream URLs. The radio-browser.info API itself answers plain HTTP
(de1.api.radio-browser.info etc.), but some individual stations only
offer https:// streams. For those, run this proxy on a PC in the same
WiFi network and point the DSi at it.

Usage:
    python3 tools/radio_proxy.py --port 8000

Then on the DSi, set the gateway/DNS of the DSi internet settings to the
PC's IP (or just use stream URLs rewritten to http://<PC-IP>:8000/...).
A station entry whose url starts with https://<host>/<path> is fetched by
the proxy as https://<host>/<path> and re-served to the DSi as plain HTTP.

This is ONLY needed for https-only streams. Most MP3 streams are http
already and play without any proxy.
"""
import argparse
import http.server
import socketserver
import urllib.request


class ProxyHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        # The DSi asks for http://<this-pc>:8000/<original-https-url>
        target = self.path.lstrip("/")
        if not target.startswith("https://"):
            self.send_error(400, "path must be a full https:// URL")
            return
        try:
            req = urllib.request.Request(
                target, headers={"User-Agent": "DSXP-proxy/1.0",
                                 "Icy-MetaData": "0"})
            with urllib.request.urlopen(req, timeout=15) as r:
                self.send_response(200)
                ct = r.headers.get("Content-Type", "audio/mpeg")
                self.send_header("Content-Type", ct)
                self.send_header("icy-metadata", "0")
                self.end_headers()
                while True:
                    chunk = r.read(8192)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
        except Exception as e:
            try:
                self.send_error(502, str(e))
            except Exception:
                pass

    def log_message(self, *a):
        pass


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8000)
    args = ap.parse_args()
    with socketserver.ThreadingTCPServer(("0.0.0.0", args.port), ProxyHandler) as srv:
        srv.allow_reuse_address = True
        print(f"radio proxy listening on 0.0.0.0:{args.port}")
        print("stream URL for the DSi: http://<this-pc>:%d/https://<original-url>" % args.port)
        srv.serve_forever()
