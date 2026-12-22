"""Shared fixtures for the pytest integration tests.

``live_server`` starts a real ``sergate`` (TCP: ``username:password`` auth
followed by ``update {json}`` lines) on a free localhost port, with its
config and web directory in a temp dir, and copies ``status/`` into that
web directory so sergate writes ``json/stats.json`` next to the frontend.

sergate itself does not speak HTTP -- in production the web directory is
served by a static file host. The fixture therefore also serves the same
web directory with Python's stdlib HTTP server on a second free port, so
tests can fetch the frontend and the generated ``stats.json`` over HTTP
exactly as a browser would.

Binary resolution: ``$SERVER_BIN`` (per AGENTS.md), falling back to
``$SERGATE_BIN`` (used by ``tests/test_smoke.py``), then
``build-linux/sergate``, then ``build/sergate``. A missing binary skips
the integration tests instead of failing them.
"""

import functools
import json
import os
import shutil
import socket
import subprocess
import threading
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]

# One distinct user per integration test: sergate allows only one
# connection per user, and a just-closed connection can still be reaped
# for a moment, so tests must not share a username.
USERS = {
    "psutil": {"username": "psutil", "password": "pw-psutil", "name": "PsutilTest"},
    "proc": {"username": "proc", "password": "pw-proc", "name": "ProcTest"},
    "bash": {"username": "bash", "password": "pw-bash", "name": "BashTest"},
    "web": {"username": "web", "password": "pw-web", "name": "WebTest"},
    "tls-py": {"username": "tls-py", "password": "pw-tls-py", "name": "TlsPyTest"},
    "tls-bash": {"username": "tls-bash", "password": "pw-tls-bash", "name": "TlsBashTest"},
}


def _free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def _resolve_binary():
    for var in ("SERVER_BIN", "SERGATE_BIN"):
        candidate = os.environ.get(var)
        if candidate:
            return Path(candidate)
    for candidate in (REPO_ROOT / "build-linux" / "sergate", REPO_ROOT / "build" / "sergate"):
        if candidate.is_file():
            return candidate
    return REPO_ROOT / "build-linux" / "sergate"


class _QuietHandler(SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


@pytest.fixture(scope="session")
def live_server(tmp_path_factory):
    binary = _resolve_binary()
    if not binary.is_file():
        pytest.skip(f"sergate binary not found at {binary}; build it first")

    root = tmp_path_factory.mktemp("live_server")
    web_dir = root / "status"
    shutil.copytree(REPO_ROOT / "status", web_dir)
    (web_dir / "json").mkdir(exist_ok=True)

    config_path = root / "config.json"
    config_path.write_text(json.dumps({
        "servers": [
            {
                "username": cred["username"],
                "password": cred["password"],
                "name": cred["name"],
                "type": "Test",
                "host": "localhost",
                "location": "Test",
            }
            for cred in USERS.values()
        ]
    }))

    port = _free_port()
    log = open(root / "sergate.log", "w")
    server = subprocess.Popen(
        [str(binary), "-c", str(config_path), "-d", str(web_dir),
         "-p", str(port), "-v"],
        stdout=log, stderr=subprocess.STDOUT, text=True)
    try:
        deadline = 10.0
        start = time.time()
        while time.time() - start < deadline:
            if server.poll() is not None:
                break
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=2):
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise AssertionError("sergate did not start")
        if server.poll() is not None:
            raise AssertionError(f"sergate exited early; see {root / 'sergate.log'}")

        httpd = ThreadingHTTPServer(
            ("127.0.0.1", 0),
            functools.partial(_QuietHandler, directory=str(web_dir)))
        http_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
        http_thread.start()
    except Exception:
        server.terminate()
        log.close()
        raise

    yield {
        "host": "127.0.0.1",
        "port": port,
        "http_port": httpd.server_address[1],
        # HTTP base URL for the frontend / stats.json (stdlib static server).
        "url": f"http://127.0.0.1:{httpd.server_address[1]}",
        # TCP endpoint for the clients: host:port, not the HTTP URL.
        "tcp": f"127.0.0.1:{port}",
        "web_dir": web_dir,
        "stats_path": web_dir / "json" / "stats.json",
        "config_path": config_path,
        "users": USERS,
        "process": server,
    }

    httpd.shutdown()
    httpd.server_close()
    server.terminate()
    try:
        server.wait(timeout=10)
    except subprocess.TimeoutExpired:
        server.kill()
        server.wait(timeout=5)
    log.close()
