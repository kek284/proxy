#!/usr/bin/env python3

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import subprocess
import threading
import time


class OriginHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    calls = {}

    def do_GET(self):
        self.reply()

    def do_POST(self):
        self.reply()

    def do_PUT(self):
        self.reply()

    def do_HEAD(self):
        self.reply()

    def reply(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        self.calls[self.command] = self.calls.get(self.command, 0) + 1
        response = self.command.encode() + b"|" + body
        self.send_response(200)
        self.send_header("Content-Length", str(len(response)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(response)

    def log_message(self, _format, *_args):
        pass


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def send_request(proxy_port, origin_port, method, body=b""):
    request = (
        f"{method} http://127.0.0.1:{origin_port}/echo HTTP/1.0\r\n"
        f"Host: 127.0.0.1:{origin_port}\r\n"
        f"Content-Length: {len(body)}\r\n"
        "Connection: close\r\n\r\n"
    ).encode() + body
    with socket.create_connection(("127.0.0.1", proxy_port), timeout=3) as client:
        client.settimeout(3)
        client.sendall(request)
        response = bytearray()
        while True:
            part = client.recv(4096)
            if not part:
                break
            response.extend(part)
    headers, payload = bytes(response).split(b"\r\n\r\n", 1)
    if b" 200 " not in headers.split(b"\r\n", 1)[0]:
        raise AssertionError(f"unexpected response: {headers!r}")
    return payload


def send_expect_request(proxy_port, origin_port, body):
    request = (
        f"POST http://127.0.0.1:{origin_port}/echo HTTP/1.1\r\n"
        f"Host: 127.0.0.1:{origin_port}\r\n"
        f"Content-Length: {len(body)}\r\n"
        "Expect: 100-continue\r\n\r\n"
    ).encode()
    with socket.create_connection(("127.0.0.1", proxy_port), timeout=3) as client:
        client.settimeout(3)
        client.sendall(request)
        interim = bytearray()
        while b"\r\n\r\n" not in interim:
            interim.extend(client.recv(1024))
        if not interim.startswith(b"HTTP/1.1 100 Continue"):
            raise AssertionError(f"expected 100 Continue, got {bytes(interim)!r}")
        client.sendall(body)
        response = bytearray(interim.split(b"\r\n\r\n", 1)[1])
        while True:
            part = client.recv(4096)
            if not part:
                break
            response.extend(part)
    headers, payload = bytes(response).split(b"\r\n\r\n", 1)
    if b" 200 " not in headers.split(b"\r\n", 1)[0]:
        raise AssertionError(f"unexpected response: {headers!r}")
    return payload


def main():
    proxy_binary = Path(__file__).resolve().parents[1] / "proxy"
    if not proxy_binary.exists():
        raise SystemExit("Build the proxy first with: make")

    origin = ThreadingHTTPServer(("127.0.0.1", 0), OriginHandler)
    origin_port = origin.server_address[1]
    origin_thread = threading.Thread(target=origin.serve_forever, daemon=True)
    origin_thread.start()

    proxy_port = free_port()
    proxy = subprocess.Popen(
        [str(proxy_binary), str(proxy_port)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        for _ in range(50):
            if proxy.poll() is not None:
                raise AssertionError("proxy exited before accepting connections")
            try:
                with socket.create_connection(("127.0.0.1", proxy_port), timeout=0.1):
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise AssertionError("proxy did not start")

        expected_get = b"GET|"
        assert send_request(proxy_port, origin_port, "GET") == expected_get
        assert send_request(proxy_port, origin_port, "GET") == expected_get
        assert OriginHandler.calls.get("GET") == 1, "GET response was not reused from cache"
        assert send_request(proxy_port, origin_port, "GET", b"filter") == b"GET|filter"
        assert OriginHandler.calls.get("GET") == 2, "GET with a body should bypass cache"

        assert send_request(proxy_port, origin_port, "POST", b"first") == b"POST|first"
        assert send_request(proxy_port, origin_port, "POST", b"second") == b"POST|second"
        assert OriginHandler.calls.get("POST") == 2, "POST request was unexpectedly cached"

        assert send_request(proxy_port, origin_port, "PUT", b"payload") == b"PUT|payload"
        assert OriginHandler.calls.get("PUT") == 1
        assert send_request(proxy_port, origin_port, "HEAD") == b""
        assert OriginHandler.calls.get("HEAD") == 1
        assert send_expect_request(proxy_port, origin_port, b"continue-body") == b"POST|continue-body"
        assert OriginHandler.calls.get("POST") == 3
        print("OK: GET caching, HTTP method/body forwarding, and Expect: 100-continue")
    finally:
        proxy.terminate()
        try:
            proxy.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proxy.kill()
            proxy.wait()
        origin.shutdown()
        origin.server_close()
        origin_thread.join(timeout=3)


if __name__ == "__main__":
    main()
