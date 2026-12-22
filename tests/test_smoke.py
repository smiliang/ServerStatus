"""End-to-end smoke test for sergate.

Build first, then run:
    SERGATE_BIN=$PWD/build/sergate python3 -m unittest discover -s tests -v
"""
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
# $SERVER_BIN is the name AGENTS.md prescribes for the Linux pytest run;
# $SERGATE_BIN is kept for existing local/unittest invocations.
BINARY = Path(os.environ.get("SERVER_BIN") or os.environ.get("SERGATE_BIN")
              or REPO_ROOT / "build" / "sergate")
CONFIG = """{"servers": [
    {"username": "s01", "name": "Test", "type": "VPS", "host": "h1", "location": "X", "password": "pw-one"},
    {"disabled": true, "username": "hidden", "name": "Hidden", "type": "T", "host": "h", "location": "L", "password": "pw-hidden"},
    {"username": "hashed", "name": "Hashed", "type": "T", "host": "h", "location": "L", "password": "$sha256$00000000000000000000000000000000$9b4f51361b770c79f3ab2dc8b3029961a589e2497fa9a1fc0d5a94bf3264c05f"}
]}
"""
UPDATE = json.dumps({
    "uptime": 3661, "load": 0.5, "memory_total": 1000, "memory_used": 500,
    "swap_total": 0, "swap_used": 0, "hdd_total": 10, "hdd_used": 5,
    "cpu": 42, "network_rx": 1000, "network_tx": 2000,
    "network_in": 3000, "network_out": 4000, "traffic_rst_day": 1,
})


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class SmokeTest(unittest.TestCase):
    # Per-socket read-ahead: one recv() can return lines past the needle
    # (e.g. the IPv4 line after the auth reply), so keep the surplus for
    # the next _recv_until() call instead of discarding it.
    _buffers = {}

    @classmethod
    def setUpClass(cls):
        if not BINARY.is_file():
            raise unittest.SkipTest(f"sergate binary not found at {BINARY}; build it first")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls._tmp.name)
        cls.web_dir = cls.root / "status"
        (cls.web_dir / "json").mkdir(parents=True)
        cls.config_path = cls.root / "config.json"
        cls.config_path.write_text(CONFIG)
        cls.port = free_port()
        cls.log = open(cls.root / "server.log", "w")
        cls.server = subprocess.Popen(
            [str(BINARY), "-c", str(cls.config_path), "-d", str(cls.web_dir),
             "-p", str(cls.port), "-v"],
            stdout=cls.log, stderr=subprocess.STDOUT, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            if cls.server.poll() is not None:
                break
            try:
                cls.close_socket(cls.connect())
                return
            except OSError:
                time.sleep(0.1)
        raise AssertionError(f"sergate did not start; see {cls.root / 'server.log'}")

    @classmethod
    def tearDownClass(cls):
        cls.server.terminate()
        try:
            cls.server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            cls.server.kill()
            cls.server.wait(timeout=5)
        cls.log.close()
        cls._tmp.cleanup()

    @classmethod
    def connect(cls):
        sock = socket.create_connection(("127.0.0.1", cls.port), timeout=5)
        sock.settimeout(5)
        banner = cls._recv_until(sock, b"Authentication required")
        assert b"Authentication required" in banner, banner
        return sock

    @classmethod
    def _recv_until(cls, sock, needle, timeout=5):
        data = cls._buffers.get(id(sock), b"")
        deadline = time.time() + timeout
        while needle not in data and time.time() < deadline:
            chunk = sock.recv(1024)
            if not chunk:
                cls._buffers.pop(id(sock), None)
                break
            data += chunk
        cls._buffers[id(sock)] = data
        return data

    @classmethod
    def close_socket(cls, sock):
        cls._buffers.pop(id(sock), None)
        sock.close()

    def auth(self, sock, user, password):
        sock.sendall(f"{user}:{password}\n".encode())
        return self._recv_until(sock, b"Authentication successful")

    def connect_and_auth(self, user, password, attempts=10):
        # A previous test's close() is only reaped when sergate next polls
        # that socket, so a fresh auth can briefly be rejected as a duplicate
        # of the still-registered old connection. Real clients retry after a
        # disconnect; do the same instead of failing on the transient state.
        for attempt in range(attempts):
            sock = self.connect()
            reply = self.auth(sock, user, password)
            if b"Authentication successful" in reply:
                return sock
            self.close_socket(sock)
            if b"Only one connection per user allowed." not in reply or attempt == attempts - 1:
                self.fail(f"authentication as {user} failed: {reply!r}")
            time.sleep(0.05 * (attempt + 1))

    def test_update_writes_stats(self):
        sock = self.connect_and_auth("s01", "pw-one")
        try:
            self._recv_until(sock, b"IPv4")
            sock.sendall(f"update {UPDATE}\n".encode())
            stats_path = self.web_dir / "json" / "stats.json"
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    data = json.loads(stats_path.read_text())
                    if data["servers"] and data["servers"][0].get("cpu") == 42:
                        self.assertEqual(data["servers"][0]["uptime"], "01:01:01")
                        self.assertEqual(data["servers"][0]["memory_total"], 1000)
                        return
                except (OSError, ValueError, KeyError, IndexError):
                    pass
                time.sleep(0.1)
            self.fail("stats.json did not contain the update")
        finally:
            self.close_socket(sock)

    def test_hashed_password_authenticates(self):
        self.close_socket(self.connect_and_auth("hashed", "pw-hash"))
        sock = self.connect()
        try:
            self.assertNotIn(b"Authentication successful", self.auth(sock, "hashed", "wrong"))
        finally:
            self.close_socket(sock)

    def test_update_records_24h_history(self):
        sock = self.connect_and_auth("s01", "pw-one")
        try:
            self._recv_until(sock, b"IPv4")
            sock.sendall(f"update {UPDATE}\n".encode())
            stats_path = self.web_dir / "json" / "stats.json"
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    data = json.loads(stats_path.read_text())
                    for server in data["servers"]:
                        history = server.get("history")
                        if history:
                            self.assertEqual(len(history), 1)
                            sample = history[0]
                            self.assertEqual(sample["cpu"], 42.0)
                            self.assertEqual(sample["network_rx"], 1000)
                            self.assertEqual(sample["network_tx"], 2000)
                            # Minute-aligned and recent: the open bucket is reported immediately.
                            self.assertEqual(sample["t"] % 60, 0)
                            self.assertLessEqual(abs(time.time() - sample["t"]), 120)
                            return
                except (OSError, ValueError, KeyError):
                    pass
                time.sleep(0.1)
            self.fail("stats.json did not contain history for the update")
        finally:
            self.close_socket(sock)

    def _wait_for_delay(self, expected):
        stats_path = self.web_dir / "json" / "stats.json"
        deadline = time.time() + 5
        while time.time() < deadline:
            try:
                data = json.loads(stats_path.read_text())
                for server in data["servers"]:
                    if server.get("cpu") == 42 and "delay" in server:
                        delay = server["delay"]
                        if expected == "known":
                            self.assertGreaterEqual(delay, 0)
                            self.assertLessEqual(delay, 5000)  # same machine: a few ms
                            self.assertTrue(server.get("history") and server["history"][-1]["delay"] >= 0)
                            return
                        if expected == "unknown" and delay == -1:
                            return
            except (OSError, ValueError, KeyError, IndexError):
                pass
            time.sleep(0.1)
        self.fail(f"stats.json did not show delay={expected}")

    def test_delay_from_sent_timestamp(self):
        payload = json.loads(UPDATE)
        payload["sent"] = int(time.time() * 1000)
        sock = self.connect_and_auth("s01", "pw-one")
        try:
            self._recv_until(sock, b"IPv4")
            sock.sendall(f"update {json.dumps(payload)}\n".encode())
            self._wait_for_delay("known")
        finally:
            self.close_socket(sock)

    def test_future_sent_timestamp_is_unknown(self):
        payload = json.loads(UPDATE)
        payload["sent"] = int(time.time() * 1000) + 60_000  # clock-skewed: not a plausible delay
        sock = self.connect_and_auth("s01", "pw-one")
        try:
            self._recv_until(sock, b"IPv4")
            sock.sendall(f"update {json.dumps(payload)}\n".encode())
            self._wait_for_delay("unknown")
        finally:
            self.close_socket(sock)

    def test_disabled_user_is_rejected(self):
        sock = self.connect()
        try:
            reply = self.auth(sock, "hidden", "pw-hidden")
            self.assertNotIn(b"Authentication successful", reply)
            self.assertIn(b"Wrong username and/or password", reply)
        finally:
            self.close_socket(sock)

    def test_wrong_password_then_good_password(self):
        sock = self.connect()
        try:
            self.assertNotIn(b"Authentication successful", self.auth(sock, "s01", "wrong"))
        finally:
            self.close_socket(sock)
        self.close_socket(self.connect_and_auth("s01", "pw-one"))

    def test_bad_reload_keeps_server_running(self):
        self.config_path.write_text("{ not valid json")
        os.kill(self.server.pid, signal.SIGHUP)
        time.sleep(1.5)
        self.assertIsNone(self.server.poll(), "sergate exited after a bad reload")
        self.close_socket(self.connect_and_auth("s01", "pw-one"))
        self.config_path.write_text(CONFIG)
        os.kill(self.server.pid, signal.SIGHUP)
        time.sleep(1.5)
        self.assertIsNone(self.server.poll(), "sergate exited after a good reload")


if __name__ == "__main__":
    unittest.main()
