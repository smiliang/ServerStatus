"""Restart/shutdown must leave a log line saying why sergate exited.

Regression gate for "sergate restarted under systemctl with no error log":
signal handlers used to call dbg_msg() (printf/vsnprintf, not
async-signal-safe) and fatal crashes produced no application log at all.
"""
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]


def _resolve_binary():
    for var in ("SERVER_BIN", "SERGATE_BIN"):
        if os.environ.get(var):
            return Path(os.environ[var])
    for candidate in (REPO_ROOT / "build-linux" / "sergate", REPO_ROOT / "build" / "sergate"):
        if candidate.is_file():
            return candidate
    return REPO_ROOT / "build-linux" / "sergate"


BINARY = _resolve_binary()
CONFIG = json.dumps({"servers": [
    {"username": "s01", "name": "Test", "type": "VPS", "host": "h1",
     "location": "X", "password": "pw-one"}]})


def _free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@pytest.fixture()
def running_server():
    if not BINARY.is_file():
        pytest.skip(f"sergate binary not found at {BINARY}; build it first")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        web_dir = root / "status"
        (web_dir / "json").mkdir(parents=True)
        config_path = root / "config.json"
        config_path.write_text(CONFIG)
        port = _free_port()
        log = open(root / "server.log", "w")
        proc = subprocess.Popen(
            [str(BINARY), "-c", str(config_path), "-d", str(web_dir),
             "-p", str(port), "-v"],
            stdout=log, stderr=subprocess.STDOUT, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=2):
                    break
            except OSError:
                time.sleep(0.1)
        else:
            proc.kill()
            pytest.fail(f"sergate did not start; see {root / 'server.log'}")
        if proc.poll() is not None:
            proc.kill()
            pytest.fail("sergate exited before test ran")
        yield proc, log, root
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        log.close()


def _read_log(log, root):
    log.flush()
    return (root / "server.log").read_text(errors="replace")


@pytest.mark.parametrize("sig", [signal.SIGTERM, signal.SIGINT])
def test_shutdown_signal_is_logged(running_server, sig):
    proc, log, root = running_server
    proc.send_signal(sig)
    assert proc.wait(timeout=10) == 0, "clean signal shutdown must exit 0"
    text = _read_log(log, root)
    assert f"[EXIT] Caught signal {sig}" in text
    assert "shutting down" in text
    assert "Shutdown complete." in text
    assert "sergate exiting with code 0" in text


def test_fatal_signal_is_logged(running_server):
    proc, log, root = running_server
    proc.send_signal(signal.SIGSEGV)
    assert proc.wait(timeout=10) == -signal.SIGSEGV
    text = _read_log(log, root)
    assert "Fatal signal 11 (SIGSEGV)" in text


def test_startup_failure_is_logged():
    if not BINARY.is_file():
        pytest.skip(f"sergate binary not found at {BINARY}; build it first")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        log = open(root / "server.log", "w")
        proc = subprocess.run(
            [str(BINARY), "-c", str(root / "config.json"),
             "-d", str(root / "missing-web-dir"), "-p", str(_free_port())],
            stdout=log, stderr=subprocess.STDOUT, text=True, timeout=10)
        log.close()
        text = (root / "server.log").read_text(errors="replace")
        assert proc.returncode != 0
        assert "Can't find web directory" in text
        assert f"sergate exiting with code {proc.returncode}" in text


def test_systemd_unit_logs_to_journal_and_restarts_only_on_failure():
    unit = (REPO_ROOT / "other" / "sergate.service").read_text()
    directives = {
        line.split("=", 1)[0]: line.split("=", 1)[1]
        for line in unit.splitlines()
        if "=" in line and not line.lstrip().startswith("#")
    }
    assert directives["StandardOutput"] == "journal"
    assert directives["StandardError"] == "journal"
    assert directives["Restart"] == "on-failure"
    assert directives["KillSignal"] == "SIGTERM"
    assert directives["TimeoutStopSec"].endswith("s")
