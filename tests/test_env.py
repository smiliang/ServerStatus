"""sergate env-file support: -e/--env, SERGATE_* defaults, password_env.

Each test starts its own sergate on a free port with a temp config and
web directory (the shared live_server fixture uses plaintext passwords
in config.json and stays as-is). Skip when the binary is missing.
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
BINARY = Path(os.environ.get("SERVER_BIN") or os.environ.get("SERGATE_BIN")
              or REPO_ROOT / "build" / "sergate")


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


CONFIG_ENV = """{"servers": [
    {"username": "envuser", "name": "Env", "type": "VPS", "host": "h", "location": "X",
     "password_env": "SERVERSTATUS_ENVUSER_PASSWORD"},
    {"username": "plain", "name": "Plain", "type": "VPS", "host": "h", "location": "X",
     "password": "pw-plain"}
]}
"""


class EnvServerTest(unittest.TestCase):
    def setUp(self):
        if not BINARY.is_file():
            raise unittest.SkipTest(f"sergate binary not found at {BINARY}; build it first")
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.web_dir = self.root / "status"
        (self.web_dir / "json").mkdir(parents=True)
        self.config_path = self.root / "config.json"
        self.config_path.write_text(CONFIG_ENV)
        self.port = free_port()
        self.log = open(self.root / "server.log", "w")
        self.server = None

    def tearDown(self):
        if self.server is not None:
            self.server.terminate()
            try:
                self.server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.server.kill()
                self.server.wait(timeout=5)
        self.log.close()
        self._tmp.cleanup()

    def start(self, args=(), env=None):
        self.server = subprocess.Popen(
            [str(BINARY), "-c", str(self.config_path), "-d", str(self.web_dir),
             "-p", str(self.port), "-v", *args],
            stdout=self.log, stderr=subprocess.STDOUT, text=True, env=env)
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.server.poll() is not None:
                self.log.flush()
                self.fail(f"sergate exited early (rc={self.server.returncode}):\n"
                          f"{self.root.joinpath('server.log').read_text(errors='replace')[-2000:]}")
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=2):
                    return
            except OSError:
                time.sleep(0.1)
        self.fail("sergate did not start")

    def _recv_until(self, sock, needle, timeout=5):
        data = b""
        deadline = time.time() + timeout
        while needle not in data and time.time() < deadline:
            chunk = sock.recv(1024)
            if not chunk:
                break
            data += chunk
        return data

    def auth_ok(self, user, password):
        for _ in range(10):  # tolerate a previous connection still being reaped
            with socket.create_connection(("127.0.0.1", self.port), timeout=5) as sock:
                sock.settimeout(5)
                self.assertIn(b"Authentication required", self._recv_until(sock, b"Authentication required"))
                sock.sendall(f"{user}:{password}\n".encode())
                reply = self._recv_until(sock, b"Authentication successful")
                if b"Authentication successful" in reply:
                    return True
                if b"Only one connection per user allowed." not in reply:
                    return False
                time.sleep(0.1)
        return False

    def test_password_env_from_env_file(self):
        env_file = self.root / "server.env"
        env_file.write_text("SERVERSTATUS_ENVUSER_PASSWORD=pw-from-file\n")
        self.start(["-e", str(env_file)])
        self.assertTrue(self.auth_ok("envuser", "pw-from-file"))
        self.assertFalse(self.auth_ok("envuser", "wrong"))
        self.assertTrue(self.auth_ok("plain", "pw-plain"))  # literal passwords still work

    def test_password_env_from_real_environment(self):
        env = {**os.environ, "SERVERSTATUS_ENVUSER_PASSWORD": "pw-from-env"}
        self.start(env=env)
        self.assertTrue(self.auth_ok("envuser", "pw-from-env"))

    def test_missing_password_env_skips_entry_but_server_starts(self):
        self.start()
        self.assertFalse(self.auth_ok("envuser", "anything"))
        self.assertTrue(self.auth_ok("plain", "pw-plain"))
        self.assertIsNone(self.server.poll())

    def test_env_file_discovered_next_to_config(self):
        (self.root / "server.env").write_text("SERVERSTATUS_ENVUSER_PASSWORD=pw-auto\n")
        self.start()
        self.assertTrue(self.auth_ok("envuser", "pw-auto"))

    def test_explicit_missing_env_file_fails_fast(self):
        result = subprocess.run(
            [str(BINARY), "-c", str(self.config_path), "-d", str(self.web_dir),
             "-p", str(self.port), "-e", str(self.root / "missing.env")],
            capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Can't open env file", result.stderr + result.stdout)

    def test_sighup_rotates_file_supplied_password(self):
        env_file = self.root / "server.env"
        env_file.write_text("SERVERSTATUS_ENVUSER_PASSWORD=pw-one\n")
        self.start(["-e", str(env_file)])
        self.assertTrue(self.auth_ok("envuser", "pw-one"))
        env_file.write_text("SERVERSTATUS_ENVUSER_PASSWORD=pw-two\n")
        self.server.send_signal(signal.SIGHUP)
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.auth_ok("envuser", "pw-two") and not self.auth_ok("envuser", "pw-one"):
                return
            time.sleep(0.3)
        self.fail("password rotation via env file + SIGHUP did not take effect")

    def _wait_for_log(self, needle, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.log.flush()
            if needle in self.root.joinpath("server.log").read_text(errors="replace"):
                return True
            time.sleep(0.1)
        return False

    def test_bot_disabled_without_credentials(self):
        # Negative control: with neither env file nor exported variables
        # the bot logs "Telegram disabled" synchronously at startup.
        clean_env = {k: v for k, v in os.environ.items()
                    if k not in ("SERVERSTATUS_BOT_TOKEN", "SERVERSTATUS_CHAT_PASSWD")}
        self.start(env=clean_env)
        self.assertTrue(self._wait_for_log("Telegram disabled"))

    def test_bot_credentials_from_env_file(self):
        # LoadEnvFile setenv()s every KEY in the file before Run() starts
        # the bot thread, so a token in -e file reaches MessageBot.
        # The "disabled" path is taken synchronously when credentials are
        # missing, so its absence after a grace period proves they were
        # read (the subsequent Telegram API call itself may block on
        # network and is deliberately not awaited).
        env_file = self.root / "server.env"
        env_file.write_text(
            "SERVERSTATUS_BOT_TOKEN=123456:ABC-dummy-token\n"
            "SERVERSTATUS_CHAT_PASSWD=dummy-chat-password\n")
        clean_env = {k: v for k, v in os.environ.items()
                    if k not in ("SERVERSTATUS_BOT_TOKEN", "SERVERSTATUS_CHAT_PASSWD")}
        self.start(["-e", str(env_file)], env=clean_env)
        time.sleep(3)
        self.log.flush()
        self.assertNotIn("Telegram disabled",
                         self.root.joinpath("server.log").read_text(errors="replace"))
        self.assertTrue(self.auth_ok("plain", "pw-plain"))

    def test_bot_transport_failure_does_not_kill_server(self):
        # A dead proxy makes every Telegram request fail fast with a curl
        # error (a plain std::runtime_error, not TgException). The bot
        # must log and retry; sergate itself must keep serving clients.
        env_file = self.root / "server.env"
        env_file.write_text(
            "SERVERSTATUS_BOT_TOKEN=123456:ABC-dummy-token\n"
            "SERVERSTATUS_CHAT_PASSWD=dummy-chat-password\n")
        env = {k: v for k, v in os.environ.items()
               if k not in ("SERVERSTATUS_BOT_TOKEN", "SERVERSTATUS_CHAT_PASSWD",
                            "no_proxy", "NO_PROXY")}
        for var in ("http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY"):
            env[var] = "http://127.0.0.1:1"
        self.start(["-e", str(env_file)], env=env)
        deadline = time.time() + 20
        while time.time() < deadline:
            self.log.flush()
            if "retrying in" in self.root.joinpath("server.log").read_text(errors="replace"):
                break
            if self.server.poll() is not None:
                break
            time.sleep(0.1)
        self.assertIsNone(self.server.poll())
        self.log.flush()
        self.assertIn("retrying in",
                      self.root.joinpath("server.log").read_text(errors="replace"))
        self.assertNotIn("Worker thread failed",
                         self.root.joinpath("server.log").read_text(errors="replace"))
        self.assertTrue(self.auth_ok("plain", "pw-plain"))

if __name__ == "__main__":
    unittest.main()
