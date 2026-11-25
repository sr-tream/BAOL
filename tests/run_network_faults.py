"""Loopback HTTP/TLS fault scenarios for a BAOL shared build (or legacy BASS)."""

import argparse
from contextlib import contextmanager
import ctypes
import http.server
import io
import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import wave


def make_audio():
    output = io.BytesIO()
    with wave.open(output, "wb") as track:
        track.setparams((1, 2, 44100, 0, "NONE", "not compressed"))
        size = 44100 * 2 * 5
        track.writeframes((bytes(range(256)) * ((size + 255) // 256))[:size])
    return output.getvalue()


AUDIO = make_audio()
CONNECT_MS = 2000
READ_MS = 1000
LAST_MODIFIED = "Tue, 24 Nov 2026 12:00:00 GMT"


class FaultServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, action, prefix=0, tls=None):
        super().__init__(("127.0.0.1", 0), Handler)
        self.action = action
        self.prefix = prefix
        self.release = threading.Event()
        self.finish = threading.Event()
        self.requests = []
        self.tls = tls
        self.scheme = "https" if tls else "http"

    def finish_request(self, request, address):
        if self.tls is None:
            return super().finish_request(request, address)
        # Wrap accepted sockets in handler threads, never the accept loop.
        try:
            with self.tls.wrap_socket(request, server_side=True) as connection:
                super().finish_request(connection, address)
        except (ssl.SSLError, BrokenPipeError, ConnectionResetError):
            pass  # Client is expected to reject the self-signed cert.

    def shutdown_request(self, request):
        if self.action in ("reset", "mid-reset"):
            self.close_request(request)  # Don't send a FIN before SO_LINGER generates a reset.
        else:
            super().shutdown_request(request)

    def url(self, path="/audio.wav"):
        return f"{self.scheme}://127.0.0.1:{self.server_port}{path}"


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        action = self.server.action
        range_request = self.headers.get("Range")
        self.server.requests.append((self.path, range_request, self.headers.get("If-Range")))
        if isinstance(action, str) and action.startswith("range-"):
            self.serve_range(action, range_request)
            return
        if action == "silent":
            self.server.release.wait(8)
            return
        if action == "reset":
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            return  # RST before any HTTP response.
        if action == "redirect" and self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/audio.wav")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        self.send_response(404 if action == "silent-404" else action if isinstance(action, int) else 200)
        self.send_header("Content-Length", str(len(AUDIO)))
        self.send_header("Content-Type", "audio/wav")
        self.end_headers()
        if action == "silent-404":
            self.server.release.wait(8)
            return
        try:
            if action in ("pause", "truncate", "mid-reset", "callback-cycle"):
                self.wfile.write(AUDIO[:self.server.prefix])
                if action == "mid-reset":
                    # Wait for the client to actually read the prefix before
                    # resetting, so the kernel cannot discard unread audio.
                    self.server.release.wait(8)
                    self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    return
                if action == "truncate" or not self.server.release.wait(8):
                    return
                if action == "callback-cycle":
                    end = self.server.prefix + 4096
                    self.wfile.write(AUDIO[self.server.prefix:end])
                    if self.server.finish.wait(8):
                        self.wfile.write(AUDIO[end:])
                else:
                    self.wfile.write(AUDIO[self.server.prefix:])
            else:
                # An HTTP error must still be rejected even with valid audio
                # in its body, and the download callback must not cache it.
                self.wfile.write(AUDIO)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def serve_range(self, action, range_request):
        offset = self.server.prefix
        total = len(AUDIO)
        if action == "range-redirect":
            location = {"/start": "/original", "/original": "/replacement"}.get(self.path)
            if self.path == "/original" and not range_request:
                location = None
            if location:
                self.send_response(302)
                self.send_header("Location", location)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
        if range_request is None:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            if action == "range-last-modified":
                self.send_header("Last-Modified", LAST_MODIFIED)
            else:
                self.send_header("ETag", '"original"')
            self.send_header("Content-Length", str(total))
            self.end_headers()
            self.wfile.write(AUDIO[:offset])
            if action == "range-timeout":
                self.server.release.wait(8)
            return
        if action == "range-ignore":
            self.send_response(200)
            self.send_header("Content-Length", str(total))
            self.end_headers()
            try:
                self.wfile.write(AUDIO[::-1])
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        self.send_response(206)
        first = offset - 1 if action == "range-wrong-offset" else offset
        self.send_header("Content-Range", f"bytes {first}-{total - 1}/{total}")
        self.send_header("Content-Length", str(total - first))
        if action == "range-last-modified":
            self.send_header("Last-Modified", LAST_MODIFIED)
        else:
            self.send_header("ETag", '"changed"' if action == "range-changed" else '"original"')
        self.end_headers()
        try:
            body = AUDIO[::-1] if self.path == "/replacement" else AUDIO
            self.wfile.write(body[first:offset + 4096] if action == "range-cut-twice" else body[first:])
        except (BrokenPipeError, ConnectionResetError):
            pass


@contextmanager
def serve(action, prefix=0, tls=None):
    with FaultServer(action, prefix, tls) as server:
        worker = threading.Thread(target=lambda: server.serve_forever(poll_interval=0.05))
        worker.start()
        try:
            yield server
        finally:
            server.release.set()
            server.finish.set()
            server.shutdown()
            worker.join()


class Api:
    DOWNLOAD = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p)

    def __init__(self, path):
        lib = ctypes.CDLL(str(path))
        u, i, p, q = ctypes.c_uint32, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64

        def bind(name, result, *args):
            fn = getattr(lib, "BASS_" + name)
            fn.restype, fn.argtypes = result, args
            return fn

        self.init = bind("Init", i, i, u, u, p, p)
        self.config = bind("SetConfig", i, u, u)
        self.get_config = bind("GetConfig", u, u)
        self.create = bind("StreamCreateURL", u, ctypes.c_char_p, u, u, self.DOWNLOAD, p)
        self.error = bind("ErrorGetCode", i)
        self.free_stream = bind("StreamFree", i, u)
        self.free = bind("Free", i)
        self.version = bind("GetVersion", u)
        self.file_position = bind("StreamGetFilePosition", q, u, u)
        self.play = bind("ChannelPlay", i, u, i)
        self.active = bind("ChannelIsActive", u, u)
        self.get_data = bind("ChannelGetData", u, u, p, u)

    @contextmanager
    def open(self, url, decode=False, on_terminal=None, on_body=None):
        downloads = []

        @self.DOWNLOAD
        def proc(ptr, length, _user):
            downloads.append(length if ptr else None)
            if ptr is None and on_terminal is not None:
                on_terminal()
            elif ptr and length and on_body is not None:
                on_body(ctypes.string_at(ptr, length))

        start = time.monotonic()
        flags = 0x800000 | (0x200000 if decode else 0)  # BASS_STREAM_STATUS | BASS_STREAM_DECODE
        handle = self.create(url.encode(), 0, flags, proc, None)
        error = self.error()
        try:
            yield handle, error, time.monotonic() - start, downloads
        finally:
            if handle:
                self.free_stream(handle)

    def positions(self, handle):
        return tuple(self.file_position(handle, mode) for mode in (4, 1, 2))  # connected, download, end


def wait_for(predicate, seconds):
    end = time.monotonic() + seconds
    while not predicate() and time.monotonic() < end:
        time.sleep(0.01)
    return predicate()


def check_open_failure(api, label, url, expected, reference):
    with api.open(url, decode=True) as (handle, error, elapsed, downloads):
        print(f"{label}: handle={bool(handle)} error={error} open={elapsed:.2f}s", flush=True)
        if not reference:
            assert not handle and error == expected, label
            assert not any(downloads), f"{label}: invalid HTTP body reached DOWNLOADPROC"
            if label.startswith("HTTP "):
                assert 0 in downloads, f"{label}: HTTP status callback missing"
            if label == "no response":
                assert elapsed >= CONNECT_MS / 1000 * 0.8, label
            if label == "HTTP 404 without body":
                assert elapsed < CONNECT_MS / 1000, label
            assert elapsed < CONNECT_MS / 1000 + 3, label


def check_body(api, action, prefix, reference):
    with serve("pause" if action in ("resume", "idle") else action, prefix) as server:
        with api.open(server.url(), decode=action != "pause") as (handle, error, elapsed, downloads):
            label = f"{action} after {prefix // 1024} KiB"
            print(f"{label}: handle={bool(handle)} error={error} open={elapsed:.2f}s", flush=True)
            if reference and not handle:
                return
            assert handle, label
            if action != "truncate":
                assert wait_for(lambda: api.positions(handle)[1] >= prefix - 44, 2), label
                assert api.positions(handle)[0] == 1, label
            if action in ("resume", "mid-reset"):
                server.release.set()
            elif action == "pause":
                assert api.play(handle, 0), label

            assert wait_for(lambda: api.positions(handle)[0] == 0 and downloads.count(None) == 1, 6), label
            connected, downloaded, end = api.positions(handle)
            print(f"  connected={connected} downloaded={downloaded} end={end} "
                  f"terminal={downloads.count(None)}", flush=True)
            if action == "pause":
                assert wait_for(lambda: api.active(handle) == 0, 5), label
            if not reference:
                assert downloads[-1] is None, label
                if action == "resume":
                    assert end == downloaded == sum(n for n in downloads if n is not None) == len(AUDIO), label
                else:
                    assert downloaded == sum(n for n in downloads if n is not None) == prefix, label
                    assert end == ctypes.c_uint64(-1).value or downloaded < end, label


def check_failed_open_callback_lifetime(api):
    terminal = threading.Event()
    release = threading.Event()
    returned = threading.Event()
    results = []

    def on_terminal():
        terminal.set()
        release.wait(5)

    with serve(404) as server:
        def open_track():
            try:
                with api.open(server.url(), decode=True, on_terminal=on_terminal) as (handle, error, *_):
                    results.append((handle, error))
                    returned.set()
                    # Keep the callback alive even if a regression returns too soon.
                    release.wait(5)
            finally:
                returned.set()

        worker = threading.Thread(target=open_track)
        worker.start()
        try:
            assert terminal.wait(3)
            assert not returned.wait(0.1), "failed open returned with a DOWNLOADPROC still running"
        finally:
            release.set()
            worker.join()
        assert results == [(0, 2)]


def check_slow_download_callback(api):
    received = 0

    def on_body(data):
        nonlocal received
        received += len(data)
        if received == len(AUDIO):
            # Stall the application's last callback, never the HTTP server.
            time.sleep(READ_MS / 1000 + 0.2)

    with serve("ok") as server:
        with api.open(server.url(), decode=True, on_body=on_body) as (handle, error, _, downloads):
            assert handle, error
            assert wait_for(lambda: downloads.count(None) == 1, 4)
            assert api.positions(handle) == (0, len(AUDIO), len(AUDIO))


def check_range_retry(api, action, prefix, expected_size):
    with serve(action, prefix) as server:
        body = bytearray()
        path = "/start" if action == "range-redirect" else "/audio.wav"
        with api.open(server.url(path), decode=True, on_body=body.extend) as (handle, error, _, downloads):
            assert handle, (action, error)
            assert wait_for(lambda: downloads.count(None) == 1, 6), action
            attempts = [(path, None, None)]
            if action == "range-redirect":
                path = "/original"
                attempts.append((path, None, None))
            validator = LAST_MODIFIED if action == "range-last-modified" else '"original"'
            attempts.append((path, f"bytes={prefix}-", validator))
            assert server.requests == attempts, (action, server.requests)
            assert downloads[-1] is None
            assert body == AUDIO[:expected_size], action
            connected, downloaded, end = api.positions(handle)
            assert connected == 0 and downloaded == expected_size, action
            assert end == (len(AUDIO) if expected_size == len(AUDIO) else ctypes.c_uint64(-1).value), action


def check_callback_read(api, foreign_reader):
    """An active body callback must not stall the only download worker forever."""
    prefix = 64 * 1024
    with serve("callback-cycle", prefix) as server:
        callback_ready = threading.Event()
        try_read = threading.Event()
        callback_done = threading.Event()
        stream = 0
        received = 0

        def read_audio():
            data = ctypes.create_string_buffer(len(AUDIO))
            api.get_data(stream, data, len(AUDIO))

        def on_body(data):
            nonlocal received
            received += len(data)
            if not prefix < received <= prefix + 4096 or callback_ready.is_set():
                return
            callback_ready.set()
            if try_read.wait(5):
                read_audio()
            callback_done.set()

        with api.open(server.url(), decode=True, on_body=on_body) as (handle, error, _, downloads):
            assert handle, error
            stream = handle
            assert wait_for(lambda: api.positions(stream)[1] == prefix, 2)
            server.release.set()
            assert callback_ready.wait(2)
            reader = None
            try:
                if foreign_reader:
                    reader = threading.Thread(target=read_audio)
                    reader.start()
                    # The long read should enter the decoder while the worker
                    # is still in DOWNLOADPROC, before it re-enters GetData.
                    reader.join(0.1)
                    assert reader.is_alive()
                try_read.set()
                assert callback_done.wait(3), "reader and DOWNLOADPROC blocked one another"
            finally:
                try_read.set()
                server.finish.set()
                if reader:
                    reader.join()
            assert wait_for(lambda: downloads.count(None) == 1, 3)


def run(api, openssl, reference):
    with socket.socket() as closed:
        # Reserve an unused port without listening, avoiding a hardcoded port.
        closed.bind(("127.0.0.1", 0))
        check_open_failure(api, "refused", f"http://127.0.0.1:{closed.getsockname()[1]}/", 2, reference)
    # .invalid is reserved for names that cannot resolve. This exercises the
    # system resolver, not the HTTP fixture or a public DNS service we control.
    check_open_failure(api, "DNS lookup", "http://baol-network-test.invalid/audio.wav", 2, reference)
    for action, label, error in (("reset", "TCP reset", 2), (403, "HTTP 403", 2), (404, "HTTP 404", 2),
                                 ("silent-404", "HTTP 404 without body", 2),
                                 ("silent", "no response", 40)):
        with serve(action) as server:
            check_open_failure(api, label, server.url(), error, reference)
    if not reference:
        check_failed_open_callback_lifetime(api)
        check_slow_download_callback(api)
        check_callback_read(api, foreign_reader=False)
        check_callback_read(api, foreign_reader=True)

    with tempfile.TemporaryDirectory() as tmp:
        key, cert = Path(tmp) / "key.pem", Path(tmp) / "cert.pem"
        subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        with serve("ok", tls=tls) as server:
            if reference:
                # Some BASS builds lack HTTPS; others may accept the cert.
                with api.open(server.url(), decode=True) as (handle, error, elapsed, _):
                    print(f"self-signed TLS: handle={bool(handle)} error={error} open={elapsed:.2f}s", flush=True)
            else:
                check_open_failure(api, "self-signed TLS", server.url(), 10, False)
                allow_untrusted = 0x1006  # BASS_CONFIG_BAOL_TLS_ALLOW_UNTRUSTED
                assert api.get_config(allow_untrusted) == 0
                assert api.config(allow_untrusted, 1)
                assert api.get_config(allow_untrusted) == 1
                try:
                    with api.open(server.url(), decode=True) as (handle, error, _, downloads):
                        assert handle, error
                        assert wait_for(lambda: downloads.count(None) == 1, 3)
                        assert api.positions(handle) == (0, len(AUDIO), len(AUDIO))
                    check_open_failure(api, "TLS wrong hostname", server.url().replace("127.0.0.1", "localhost"),
                                       10, False)
                finally:
                    assert api.config(allow_untrusted, 0)
                check_open_failure(api, "self-signed TLS after reset", server.url(), 10, False)

    with serve("redirect") as server:
        with api.open(server.url("/redirect"), decode=True) as (handle, error, _, downloads):
            assert handle, f"valid redirect failed: {error}"
            assert wait_for(lambda: downloads.count(None) == 1, 3)

    for prefix in (16 * 1024, 64 * 1024, 128 * 1024):
        check_body(api, "pause", prefix, reference)
        check_body(api, "truncate", prefix, reference)
    check_body(api, "mid-reset", 64 * 1024, reference)
    check_body(api, "resume", 16 * 1024, reference)
    check_body(api, "idle", 64 * 1024, reference)
    if not reference:
        for prefix in (16 * 1024, 64 * 1024, 128 * 1024):
            check_range_retry(api, "range-ok", prefix, len(AUDIO))
        prefix = 64 * 1024
        check_range_retry(api, "range-timeout", prefix, len(AUDIO))
        check_range_retry(api, "range-last-modified", prefix, len(AUDIO))
        check_range_retry(api, "range-cut-twice", prefix, prefix + 4096)
        for action in ("range-ignore", "range-wrong-offset", "range-changed", "range-redirect"):
            check_range_retry(api, action, prefix, prefix)


def main():
    if not __debug__:
        raise RuntimeError("Run this test without Python optimization; its assertions must execute")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--reference", action="store_true", help="print legacy BASS results without error-code assertions")
    args = parser.parse_args()
    # Do not let environment proxy settings route fixture traffic off-host or
    # turn the DNS test into an HTTP status from an external proxy.
    for key in tuple(os.environ):
        if key.lower().endswith("_proxy"):
            del os.environ[key]
    if not args.reference:
        os.environ["ALSOFT_DRIVERS"] = "null"
    api = Api(args.library.resolve())
    print(f"library version: {api.version():#x}", flush=True)
    assert api.init(0, 44100, 0, None, None), api.error()
    try:
        assert api.config(11, CONNECT_MS)  # BASS_CONFIG_NET_TIMEOUT
        assert api.config(37, READ_MS)  # BASS_CONFIG_NET_READTIMEOUT
        assert api.config(15, 0)  # BASS_CONFIG_NET_PREBUF
        run(api, args.openssl, args.reference)
    finally:
        api.free()


if __name__ == "__main__":
    main()
