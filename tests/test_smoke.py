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
            # stats.json only points at the samples file; the sample
            # itself lives in history-<username>.json.
            stats_path = self.web_dir / "json" / "stats.json"
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    data = json.loads(stats_path.read_text())
                    for server in data["servers"]:
                        self.assertNotIn("history", server)
                        if server.get("samples"):
                            samples = json.loads((self.web_dir / server["samples"]).read_text())["history"]
                            if samples:
                                self.assertEqual(len(samples), 1)
                                sample = samples[0]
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
            self.fail("sample file did not contain history for the update")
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


class StatsHistoryDownsampleTest(unittest.TestCase):
    """stats.json carries no samples at all; each server's samples live in
    a separate history-<username>.json file, downsampled (1-minute for the
    last hour, 5-minute averages before that) instead of all 1440 samples."""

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
        # Seed a full 24h of 1-minute samples: flat zeros in the old part,
        # one known 5-minute group 2h ago, 42% CPU in the recent hour.
        now = int(time.time())
        base = now - now % 60  # minute-aligned, as the server writes them
        bucket_start = (now // 300) * 300 - 7200
        samples = []
        for offset in range(1440):
            ts = base - (1439 - offset) * 60
            cpu, rx, tx, delay = 42.0, 1000, 2000, 12
            if bucket_start <= ts < bucket_start + 300:
                k = (ts - bucket_start) // 60 + 1  # 1..5 within the group
                cpu, rx, tx, delay = float(k * 10), k * 100, k * 10, k
            elif ts < now - 3600:
                cpu, rx, tx, delay = 0.0, 0, 0, -1
            samples.append({"t": ts, "cpu": cpu, "network_rx": rx,
                            "network_tx": tx, "delay": delay})
        (cls.web_dir / "json" / "history.json").write_text(json.dumps(
            {"servers": [{"username": "s01", "history": samples}]}))
        cls.port = free_port()
        cls.log = open(cls.root / "server.log", "w")
        cls.server = subprocess.Popen(
            [str(BINARY), "-c", str(cls.config_path), "-d", str(cls.web_dir),
             "-p", str(cls.port), "-v"],
            stdout=cls.log, stderr=cls.log, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            if cls.server.poll() is not None:
                break
            try:
                with socket.create_connection(("127.0.0.1", cls.port), timeout=2):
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

    def test_sample_file_is_downsampled(self):
        stats_path = self.web_dir / "json" / "stats.json"
        deadline = time.time() + 5
        history = None
        while time.time() < deadline:
            try:
                raw_stats = stats_path.read_text()
                data = json.loads(raw_stats)
                # Table data only: no embedded history, just the sample file URL.
                self.assertNotIn('"history"', raw_stats)
                for server in data["servers"]:
                    if server.get("name") == "Test" and server.get("samples"):
                        history = json.loads((self.web_dir / server["samples"]).read_text())["history"]
            except (OSError, ValueError, KeyError):
                pass
            if history:
                break
            time.sleep(0.1)
        self.assertTrue(history, "sample file did not contain seeded history")
        # 1440 seeded samples -> at most 60 recent + 276 coarse + open bucket.
        self.assertLessEqual(len(history), 337)
        self.assertGreater(len(history), 300)
        times = [s["t"] for s in history]
        self.assertEqual(times, sorted(set(times)))
        # Coarse buckets are epoch-aligned 5-minute averages; the recent
        # hour stays at 1-minute spacing. Gaps are 60-300s only.
        for prev, cur in zip(times, times[1:]):
            self.assertIn(cur - prev, (60, 120, 180, 240, 300))
        by_time = {s["t"]: s for s in history}
        group = by_time.get((int(time.time()) // 300) * 300 - 7200)
        self.assertIsNotNone(group)
        self.assertEqual(group["cpu"], 30.0)  # mean of 10, 20, 30, 40, 50
        self.assertEqual(group["network_rx"], 300)  # mean of 100..500
        self.assertEqual(group["network_tx"], 30)  # mean of 10..50
        self.assertEqual(group["delay"], 3)  # mean of 1..5
        recent = by_time.get((int(time.time()) // 60) * 60 - 300)
        self.assertIsNotNone(recent)
        self.assertEqual(recent["cpu"], 42.0)
        self.assertEqual(recent["network_rx"], 1000)


if __name__ == "__main__":
    unittest.main()
