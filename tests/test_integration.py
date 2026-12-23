"""Real (non-mocked) integration tests against a live sergate.

The fast, mocked tests in ``test_clients.py`` and the raw-socket tests in
``test_smoke.py`` stay as they are. This module runs the actual clients
against the ``live_server`` fixture from ``conftest.py``:

* the psutil client and the /proc client, using real host metrics, and
* the Bash client, via ``subprocess.run(["bash", ...])``,
* plus the frontend (index.html, jQuery, Bootstrap, serverstatus.js) and
  the generated ``stats.json`` fetched over HTTP.

Python clients run forever, so subprocess tests poll ``stats.json`` and
then terminate the child. The Bash client is likewise killed by the
``subprocess.run`` timeout once it has reported.
"""

import importlib.util
import json
import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

try:
    import pytest
except ImportError:  # unittest discovery (no pytest installed) imports this
    # module only; pytest-style tests below are then simply not collected.
    pytest = None

    class _SkipIf:
        def __call__(self, condition, reason=None):
            return lambda func: func

    skipif = _SkipIf()
else:
    skipif = pytest.mark.skipif

REPO_ROOT = Path(__file__).resolve().parents[1]
PSUTIL_AVAILABLE = importlib.util.find_spec("psutil") is not None
IS_LINUX = sys.platform.startswith("linux")
HAS_PROC = Path("/proc/meminfo").is_file() and Path("/proc/stat").is_file()
HAS_NETCAT = any(shutil.which(name) for name in ("nc", "netcat", "ncat", "nc.openbsd"))
HAS_NCAT = shutil.which("ncat") is not None
HAS_OPENSSL = shutil.which("openssl") is not None
TLS_HOSTNAME = "status.example.test"


def load_client(name):
    spec = importlib.util.spec_from_file_location(name, REPO_ROOT / "clients" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_client_env(path, values):
    """Write a client.env in KEY="value" form (test values need no escaping)."""
    path.write_text("".join(f'{key}="{value}"\n' for key, value in values.items()))


def _client_env_values(live_server, user_key, **overrides):
    cred = live_server["users"][user_key]
    values = {
        "SERVER": live_server["host"],
        "PORT": str(live_server["port"]),
        "USER": cred["username"],
        "PASSWORD": cred["password"],
        "INTERVAL": "1",
    }
    values.update(overrides)
    return values


def patch_python_client(source, dest, live_server, user_key):
    # The client script is copied verbatim; credentials live in a
    # client.env next to it (discovered via $SERVERSTATUS_ENV).
    shutil.copyfile(source, dest)
    write_client_env(dest.parent / "client.env", _client_env_values(live_server, user_key))
    return dest


def patch_bash_client(source, dest, live_server, user_key):
    shutil.copyfile(source, dest)
    write_client_env(dest.parent / "client.env", _client_env_values(live_server, user_key))
    return dest


# Client config keys: hosts routinely export some of these (e.g. USER on
# GitHub-hosted runners), and real-environment values win over the env
# file by design -- so a leaked USER would make the client authenticate
# as the wrong user. Scrub them so the client.env file is authoritative.
_CLIENT_ENV_KEYS = ("SERVER", "PORT", "USER", "PASSWORD", "INTERVAL",
                    "SSLENABLED", "SSLCERTPATH", "SSLHOSTNAME", "TRAFFIC_RST_DAY")


def _client_env_for(script):
    env = {k: v for k, v in os.environ.items() if k not in _CLIENT_ENV_KEYS}
    env["SERVERSTATUS_ENV"] = str(script.parent / "client.env")
    return env


def wait_for_entry(live_server, user_key, predicate, timeout=30.0):
    name = live_server["users"][user_key]["name"]
    deadline = time.time() + timeout
    last_error = None
    while time.time() < deadline:
        if live_server["process"].poll() is not None:
            raise AssertionError(f"sergate exited (rc={live_server['process'].returncode})")
        try:
            servers = json.loads(live_server["stats_path"].read_text())["servers"]
            for entry in servers:
                if entry.get("name") == name and predicate(entry):
                    return entry
        except (OSError, ValueError, KeyError, TypeError) as exc:
            last_error = exc
        time.sleep(0.2)
    raise AssertionError(f"stats.json never contained a matching entry for {name!r} ({last_error})")


def assert_sane_entry(entry):
    assert entry["memory_total"] > 0
    assert 0 <= entry["memory_used"] <= entry["memory_total"]
    assert isinstance(entry["uptime"], str) and entry["uptime"] != "00:00:00"
    assert isinstance(entry["cpu"], (int, float)) and 0 <= entry["cpu"] <= 100
    assert isinstance(entry["load"], (int, float)) and entry["load"] >= 0
    assert entry["network_rx"] >= 0 and entry["network_tx"] >= 0


def _run_python_client(live_server, source_name, user_key, tmp_path):
    script = patch_python_client(
        REPO_ROOT / "clients" / f"{source_name}.py",
        tmp_path / f"{source_name}-live.py", live_server, user_key)
    log_path = tmp_path / f"{source_name}-live.log"
    with open(log_path, "w") as log:
        proc = subprocess.Popen([sys.executable, str(script)],
                                stdout=log, stderr=subprocess.STDOUT, env=_client_env_for(script))
        try:
            return wait_for_entry(
                live_server, user_key,
                lambda entry: entry.get("memory_total", 0) > 0
                and isinstance(entry.get("cpu"), (int, float))
                and 0 <= entry["cpu"] <= 100)
        except Exception:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
            raise AssertionError(
                f"{source_name} client did not report; log:\n"
                f"{log_path.read_text(errors='replace')[-2000:]}") from None
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)


@skipif(not PSUTIL_AVAILABLE, reason="psutil not installed")
def test_psutil_client_reports_real_metrics():
    client = load_client("client-psutil")
    client.INTERVAL = 1
    assert client.get_uptime() > 0
    total, used = client.get_memory()
    assert total > 0 and 0 <= used <= total
    assert client.get_swap()[0] >= 0
    assert client.get_hdd()[0] >= 0  # fstype allow-list may match nothing in a container
    assert client.get_load() >= 0
    assert 0 <= client.get_cpu() <= 100
    traffic = client.Traffic()
    assert traffic.get() == (0, 0)  # first sample only primes the delta window
    rx, tx = traffic.get()
    assert rx >= 0 and tx >= 0


@skipif(not PSUTIL_AVAILABLE, reason="psutil not installed")
def test_psutil_client_against_live_server(live_server, tmp_path):
    entry = _run_python_client(live_server, "client-psutil", "psutil", tmp_path)
    assert_sane_entry(entry)


@skipif(not IS_LINUX or not HAS_PROC, reason="client.py reads /proc")
def test_proc_client_reports_real_metrics():
    client = load_client("client")
    client.INTERVAL = 1
    assert client.get_uptime() > 0
    total, used, swap_total, _swap_free = client.get_memory()
    assert total > 0 and 0 <= used <= total
    assert swap_total >= 0
    assert client.get_load() >= 0
    assert 0 <= client.get_cpu() <= 100  # delta_time() sleeps INTERVAL
    traffic = client.Traffic()
    assert traffic.get() == (0, 0)
    rx, tx = traffic.get()
    assert rx >= 0 and tx >= 0


@skipif(not IS_LINUX or not HAS_PROC, reason="client.py reads /proc")
def test_proc_client_against_live_server(live_server, tmp_path):
    entry = _run_python_client(live_server, "client", "proc", tmp_path)
    assert_sane_entry(entry)


@skipif(not IS_LINUX or not HAS_PROC, reason="client.py reads /proc")
def test_proc_client_wrong_password_exits_instead_of_retrying(live_server, tmp_path):
    # Regression: an ambient USER (login name) used to override the
    # env file's USER, so the client looped on "Wrong username and/or
    # password" every 3s -- fast enough for sergate to ban 127.0.0.1.
    # With the file's user used, a genuinely wrong password must exit
    # promptly with a diagnostic naming that user (never the password).
    script = patch_python_client(
        REPO_ROOT / "clients" / "client.py",
        tmp_path / "client-live.py", live_server, "proc")
    # Override only the password; keep the file's correct username.
    values = _client_env_values(live_server, "proc", PASSWORD="not-the-password")
    write_client_env(tmp_path / "client.env", values)
    env = _client_env_for(script)
    env["USER"] = "root"  # ambient login name must not win over the file
    result = subprocess.run([sys.executable, str(script)], capture_output=True,
                            text=True, env=env, timeout=15)
    assert result.returncode == 1, result.stdout + result.stderr
    assert "Auth Error" in result.stderr
    assert f"user {live_server['users']['proc']['username']!r}" in result.stderr
    assert "not-the-password" not in result.stderr
    assert "as root" not in result.stderr


@skipif(not IS_LINUX, reason="client.sh reads /proc")
@skipif(not HAS_NETCAT, reason="no nc/netcat/ncat/nc.openbsd in PATH")
def test_bash_client_against_live_server(live_server, tmp_path):
    script = patch_bash_client(
        REPO_ROOT / "clients" / "client.sh",
        tmp_path / "client-live.sh", live_server, "bash")
    # The client loops forever; subprocess.run() kills it on timeout.
    # If it exits before the timeout it never connected (e.g. netcat
    # missing), which must fail loudly rather than pass vacuously.
    try:
        result = subprocess.run(["bash", str(script)], timeout=15,
                                capture_output=True, text=True, env=_client_env_for(script))
    except subprocess.TimeoutExpired:
        pass
    else:
        raise AssertionError(f"bash client exited early (rc={result.returncode}):\n"
                             f"{result.stdout[-2000:]}{result.stderr[-2000:]}")
    entry = wait_for_entry(
        live_server, "bash",
        lambda entry: entry.get("memory_total", 0) > 0
        and isinstance(entry.get("cpu"), (int, float)), timeout=10)
    assert_sane_entry(entry)


def _make_tls_cert(tmp_path, hostname=TLS_HOSTNAME):
    """Self-signed cert whose SAN is ``hostname`` (not the IP we dial)."""
    cert = tmp_path / "tls-cert.pem"
    key = tmp_path / "tls-key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-keyout", str(key),
         "-out", str(cert), "-days", "1", "-nodes", "-subj", f"/CN={hostname}",
         "-addext", f"subjectAltName=DNS:{hostname}"],
        check=True, capture_output=True, text=True)
    return cert, key


def _pump(source, destination):
    try:
        while True:
            data = source.recv(4096)
            if not data:
                break
            destination.sendall(data)
    except OSError:
        pass
    finally:
        try:
            destination.shutdown(socket.SHUT_WR)
        except OSError:
            pass


class _TlsProxy:
    """TLS terminator in front of live sergate, like the nginx ``stream``
    proxy in production: accepts TLS, forwards plaintext to sergate."""

    def __init__(self, live_server, cert, key):
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(cert), str(key))
        self._context = context
        self._upstream = (live_server["host"], live_server["port"])
        self._listener = socket.socket()
        self._listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listener.bind(("127.0.0.1", 0))
        self._listener.listen(16)
        self.port = self._listener.getsockname()[1]
        self._stopping = threading.Event()
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def _accept_loop(self):
        self._listener.settimeout(0.5)
        while not self._stopping.is_set():
            try:
                connection, _ = self._listener.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle, args=(connection,), daemon=True).start()

    def _handle(self, connection):
        try:
            tls_connection = self._context.wrap_socket(connection, server_side=True)
        except (ssl.SSLError, OSError):
            connection.close()
            return
        try:
            upstream = socket.create_connection(self._upstream, timeout=5)
            upstream.settimeout(None)  # pump must block, not time out between updates
        except OSError:
            tls_connection.close()
            return
        threading.Thread(target=_pump, args=(tls_connection, upstream), daemon=True).start()
        _pump(upstream, tls_connection)
        tls_connection.close()
        upstream.close()

    def stop(self):
        self._stopping.set()
        self._listener.close()
        self._thread.join(timeout=2)


@skipif(not HAS_OPENSSL, reason="openssl not installed")
def test_python_client_tls_custom_hostname(live_server, tmp_path):
    # Dial 127.0.0.1 but present a cert for TLS_HOSTNAME: only a custom
    # SSLHOSTNAME makes hostname verification pass.
    cert, key = _make_tls_cert(tmp_path)
    proxy = _TlsProxy(live_server, cert, key)
    try:
        client = load_client("client")
        cred = live_server["users"]["tls-py"]
        client.SERVER = "127.0.0.1"
        client.PORT = proxy.port
        client.USER = cred["username"]
        client.PASSWORD = cred["password"]
        client.SSLENABLED = 1
        client.SSLCERTPATH = str(cert)

        client.SSLHOSTNAME = ""
        try:
            client.connect_server()
        except OSError:
            pass
        else:
            raise AssertionError("connect without SSLHOSTNAME unexpectedly succeeded")

        client.SSLHOSTNAME = TLS_HOSTNAME
        sock = client.connect_server()
        try:
            sock.settimeout(5)
            assert "Authentication required" in client.recv_data(sock)
            sock.send(f"{cred['username']}:{cred['password']}\n".encode())
            assert "Authentication successful" in client.recv_data(sock)
        finally:
            sock.close()
    finally:
        proxy.stop()


@skipif(not IS_LINUX or not HAS_PROC, reason="client.sh reads /proc")
@skipif(not HAS_NCAT, reason="SSL path requires ncat")
@skipif(not HAS_OPENSSL, reason="openssl not installed")
def test_bash_client_tls_custom_hostname(live_server, tmp_path):
    cert, key = _make_tls_cert(tmp_path)
    proxy = _TlsProxy(live_server, cert, key)
    try:
        script = patch_bash_client(
            REPO_ROOT / "clients" / "client.sh",
            tmp_path / "client-tls.sh", live_server, "tls-bash")
        write_client_env(script.parent / "client.env",
                         _client_env_values(live_server, "tls-bash",
                                            PORT=str(proxy.port), SSLENABLED="1",
                                            SSLHOSTNAME=TLS_HOSTNAME, SSLCERTPATH=str(cert)))
        try:
            result = subprocess.run(["bash", str(script)], timeout=15,
                                    capture_output=True, text=True, env=_client_env_for(script))
        except subprocess.TimeoutExpired:
            pass
        else:
            raise AssertionError(f"bash TLS client exited early (rc={result.returncode}):\n"
                                 f"{result.stdout[-2000:]}{result.stderr[-2000:]}")
        entry = wait_for_entry(
            live_server, "tls-bash",
            lambda entry: entry.get("memory_total", 0) > 0
            and isinstance(entry.get("cpu"), (int, float)), timeout=10)
        assert_sane_entry(entry)
    finally:
        proxy.stop()


def _recv_until(sock, buffer, needle, timeout=5.0):
    deadline = time.time() + timeout
    while needle not in buffer and time.time() < deadline:
        chunk = sock.recv(1024)
        if not chunk:
            break
        buffer += chunk
    return buffer


def _send_raw_update(live_server, user_key, cpu=37):
    cred = live_server["users"][user_key]
    sock = socket.create_connection((live_server["host"], live_server["port"]), timeout=5)
    try:
        sock.settimeout(5)
        buffer = _recv_until(sock, b"", b"Authentication required")
        assert b"Authentication required" in buffer
        sock.sendall(f"{cred['username']}:{cred['password']}\n".encode())
        # One recv() can return both the auth reply and the IPv4/IPv6
        # line, so accumulate into a single buffer instead of discarding
        # surplus bytes between reads.
        buffer = _recv_until(sock, buffer, b"Authentication successful")
        assert b"Authentication successful" in buffer
        buffer = _recv_until(sock, buffer, b"IPv", timeout=2)
        assert b"IPv4" in buffer or b"IPv6" in buffer
        payload = {
            "uptime": 3661, "load": 0.5, "memory_total": 1000, "memory_used": 500,
            "swap_total": 0, "swap_used": 0, "hdd_total": 10, "hdd_used": 5,
            "cpu": cpu, "network_rx": 1000, "network_tx": 2000,
            "network_in": 3000, "network_out": 4000, "traffic_rst_day": 1,
            "sent": int(time.time() * 1000),
        }
        sock.sendall(f"update {json.dumps(payload)}\n".encode())
        # Keep the socket open while polling: closing it before sergate
        # reads the update can drop the update.
        return wait_for_entry(live_server, user_key, lambda entry: entry.get("cpu") == cpu)
    finally:
        sock.close()


def _http_get(url):
    with urllib.request.urlopen(url, timeout=5) as response:
        return response.status, response.headers, response.read()


def test_frontend_assets_served_over_http(live_server):
    status, headers, body = _http_get(live_server["url"] + "/")
    assert status == 200
    assert headers.get_content_type() == "text/html"
    html = body.decode()
    assert "<title>ServerStatus</title>" in html
    assert 'id="servers"' in html
    assert 'vendor/css/bootstrap-5.3.9.min.css' in html
    assert 'vendor/js/jquery-4.1.0.min.js' in html
    assert 'vendor/js/bootstrap-5.3.9.bundle.min.js' in html
    assert 'js/serverstatus.js' in html

    status, _, jquery = _http_get(live_server["url"] + "/vendor/js/jquery-4.1.0.min.js")
    assert status == 200 and jquery.startswith(b"/*! jQuery v4.1.0")

    status, _, bootstrap_js = _http_get(live_server["url"] + "/vendor/js/bootstrap-5.3.9.bundle.min.js")
    assert status == 200 and b"Bootstrap v5.3.9" in bootstrap_js

    status, _, bootstrap_css = _http_get(live_server["url"] + "/vendor/css/bootstrap-5.3.9.min.css")
    assert status == 200 and b"--bs-blue" in bootstrap_css

    status, _, app_js = _http_get(live_server["url"] + "/js/serverstatus.js")
    assert status == 200
    assert '$.getJSON("json/stats.json"' in app_js.decode()

    for css in ("css/dark.css", "css/light.css"):
        status, _, body = _http_get(live_server["url"] + f"/{css}")
        assert status == 200 and body

    status, _, png = _http_get(live_server["url"] + "/img/dark.png")
    assert status == 200 and png.startswith(b"\x89PNG")


def test_stats_json_served_over_http_after_update(live_server):
    _send_raw_update(live_server, "web", cpu=37)
    status, _, body = _http_get(live_server["url"] + "/json/stats.json")
    assert status == 200
    data = json.loads(body)
    web = next(server for server in data["servers"] if server["name"] == "WebTest")
    assert web["cpu"] == 37
    assert web["uptime"] == "01:01:01"
    assert web["memory_total"] == 1000
    # Samples are split out of stats.json into the server's own file,
    # fetched on demand via the "samples" URL.
    assert "history" not in web
    status, _, body = _http_get(live_server["url"] + "/" + web["samples"])
    assert status == 200
    samples = json.loads(body)["history"]
    assert samples and samples[-1]["cpu"] == 37.0
