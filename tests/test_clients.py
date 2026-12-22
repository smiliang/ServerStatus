"""Unit tests for the Python clients.

Runs without /proc, vnstat, or a network: every external input is mocked.
The psutil client tests are skipped when psutil is not installed.
"""
import hashlib
import importlib.util
import io
import os
import json
import subprocess
import tempfile
import unittest
from contextlib import redirect_stderr
from datetime import date
from pathlib import Path
from unittest.mock import MagicMock, patch

REPO_ROOT = Path(__file__).resolve().parents[1]
PSUTIL_AVAILABLE = importlib.util.find_spec("psutil") is not None


def load_client(name):
    spec = importlib.util.spec_from_file_location(name, REPO_ROOT / "clients" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ClientPyCpuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = load_client("client")

    def test_cpu_uses_idle_not_iowait(self):
        # get_time() returns [user, nice, system, idle, iowait, ...]
        samples = iter([[0] * 10, [10, 0, 10, 80, 0, 0, 0, 0, 0, 0]])
        with patch.object(self.client, "get_time", side_effect=lambda: next(samples)):
            self.assertEqual(self.client.get_cpu(), 20.0)

    def test_cpu_counts_user_and_iowait_as_busy(self):
        samples = iter([[0] * 10, [50, 0, 0, 40, 10, 0, 0, 0, 0, 0]])
        with patch.object(self.client, "get_time", side_effect=lambda: next(samples)):
            self.assertEqual(self.client.get_cpu(), 60.0)

    def test_get_time_parses_aggregate_cpu_line(self):
        # The kernel writes two spaces after "cpu"; split(' ')[2:6]
        # shifted every field by one and dropped user time.
        from unittest.mock import mock_open
        with patch("builtins.open", mock_open(read_data="cpu  0 0 8 92 0 0 0 0 0 0\n")):
            self.assertEqual(self.client.get_time(), [0, 0, 8, 92, 0, 0, 0, 0, 0, 0])
        with patch("builtins.open", mock_open(read_data="cpu 100 0 8 920 0 0 0 0 0 0\n")):
            self.assertEqual(self.client.get_time(), [100, 0, 8, 920, 0, 0, 0, 0, 0, 0])

    def test_get_time_unreadable_proc_stat_is_zero(self):
        with patch("builtins.open", side_effect=OSError("no /proc")):
            self.assertEqual(self.client.get_time(), [0] * 10)

    def test_cpu_idle_system_via_proc_stat(self):
        # Reported bug: 8% system / 92% idle was reported as ~92% CPU.
        from unittest.mock import mock_open
        handles = [mock_open(read_data="cpu  0 0 8 920 0 0 0 0 0 0\n")(),
                   mock_open(read_data="cpu  0 0 8 1020 0 0 0 0 0 0\n")()]
        with patch("builtins.open", side_effect=handles), patch("time.sleep"):
            self.assertEqual(self.client.get_cpu(), 0.0)

    def test_cpu_zero_delta_is_100(self):
        with patch.object(self.client, "get_time", return_value=[0, 0, 0, 0]):
            self.assertEqual(self.client.get_cpu(), 100.0)


class ClientPyTrafficTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = load_client("client")
        cls.client.INTERVAL = 1

    @staticmethod
    def _dev_content(rx, tx):
        # two header lines, then one interface: fields[0]=rx, fields[8]=tx
        return "Inter-|   Receive   |  Transmit\n iface | bytes ... \n eth0: " + " ".join([str(rx)] + ["0"] * 7 + [str(tx)]) + " 0 0 0 0 0 0 0 0\n"

    def test_normal_deltas(self):
        traffic = self.client.Traffic()
        from unittest.mock import mock_open
        handles = [mock_open(read_data=self._dev_content(100, 200))(),
                   mock_open(read_data=self._dev_content(300, 600))()]
        with patch("builtins.open", side_effect=handles):
            traffic.get()
            # rate = total delta / sample count / interval = 200/2, 400/2
            self.assertEqual(traffic.get(), (100, 200))

    def test_counter_reset_clamps_to_zero(self):
        traffic = self.client.Traffic()
        from unittest.mock import mock_open
        handles = [mock_open(read_data=self._dev_content(1000, 2000))(),
                   mock_open(read_data=self._dev_content(10, 20))()]
        with patch("builtins.open", side_effect=handles):
            traffic.get()
            self.assertEqual(traffic.get(), (0, 0))

    def test_zero_interval_returns_zero(self):
        from unittest.mock import mock_open
        with patch.object(self.client, "INTERVAL", 0), \
             patch("builtins.open", mock_open(read_data=self._dev_content(1, 1))):
            self.assertEqual(self.client.Traffic().get(), (0, 0))


class ClientPyVnstatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = load_client("client")
        cls.client.g_default_NIC = "eth0"
        cls.client.TRAFFIC_RST_DAY = 1

    def _fake_run(self, payload):
        class Result:
            returncode = 0
            stdout = payload

        return lambda *args, **kwargs: Result()

    def test_vnstat_json_selects_default_nic(self):
        payload = json.dumps({
            "interfaces": [
                {"name": "other", "traffic": {"day": [{"date": {"month": date.today().month, "day": 1}, "rx": 999, "tx": 999}]}},
                {"name": "eth0", "traffic": {"day": [
                    {"date": {"month": date.today().month, "day": date.today().day}, "rx": 100, "tx": 200},
                ]}},
            ]
        })
        with patch.object(self.client.subprocess, "run", self._fake_run(payload)):
            self.assertEqual(self.client.vnstatJson(), (100, 200))

    def test_vnstat_json_bad_json_returns_zero(self):
        with patch.object(self.client.subprocess, "run", self._fake_run("not json")):
            self.assertEqual(self.client.vnstatJson(), (0, 0))

    def test_data_dispatches_on_dumpdb_flag(self):
        with patch.object(self.client, "vnstatDumpdb", return_value=(1, 2)), \
             patch.object(self.client, "vnstatJson", return_value=(3, 4)):
            self.client.g_vnstat_dumpdb = True
            self.assertEqual(self.client.data(), (1, 2))
            self.client.g_vnstat_dumpdb = False
            self.assertEqual(self.client.data(), (3, 4))

    def test_get_network_rejects_unknown_version(self):
        self.assertFalse(self.client.get_network(9))


@unittest.skipUnless(PSUTIL_AVAILABLE, "psutil not installed")
class ClientPsutilCpuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = load_client("client-psutil")

    @staticmethod
    def _times(user=0.0, nice=0.0, system=0.0, idle=0.0, iowait=0.0,
               irq=0.0, softirq=0.0, steal=0.0, guest=0.0, guest_nice=0.0):
        from collections import namedtuple
        scputimes = namedtuple(
            "scputimes",
            ["user", "nice", "system", "idle", "iowait", "irq", "softirq",
             "steal", "guest", "guest_nice"])
        return scputimes(user, nice, system, idle, iowait, irq, softirq,
                         steal, guest, guest_nice)

    def _cpu(self, before, after, interval=1):
        samples = iter([before, after])
        with patch.object(self.client, "INTERVAL", interval), \
             patch.object(self.client.psutil, "cpu_times",
                          side_effect=lambda: next(samples)), \
             patch("time.sleep"):
            return self.client.get_cpu()

    def test_cpu_idle_system(self):
        # Reported bug: 8% system / 92% idle reported as ~100%.
        self.assertEqual(
            self._cpu(self._times(), self._times(system=8.0, idle=92.0)), 8.0)

    def test_cpu_counts_user_and_iowait_as_busy(self):
        self.assertEqual(
            self._cpu(self._times(),
                      self._times(user=50.0, idle=40.0, iowait=10.0)), 60.0)

    def test_cpu_guest_not_double_counted(self):
        # guest is already included in user on Linux.
        self.assertEqual(
            self._cpu(self._times(),
                      self._times(user=10.0, idle=90.0, guest=10.0)), 10.0)

    def test_cpu_zero_delta_is_zero(self):
        # No elapsed ticks must not fall through to 100%.
        self.assertEqual(
            self._cpu(self._times(idle=5.0), self._times(idle=5.0)), 0.0)

    def test_cpu_zero_interval_still_blocks(self):
        # INTERVAL=0 previously made cpu_percent() non-blocking and
        # flicker to ~100% on idle hosts; the sample window is
        # clamped to at least one second.
        sleeps = []
        samples = iter([self._times(), self._times(system=8.0, idle=92.0)])
        with patch.object(self.client, "INTERVAL", 0), \
             patch.object(self.client.psutil, "cpu_times",
                          side_effect=lambda: next(samples)), \
             patch("time.sleep", side_effect=lambda seconds: sleeps.append(seconds)):
            self.assertEqual(self.client.get_cpu(), 8.0)
        self.assertEqual(sleeps, [1])


@unittest.skipUnless(PSUTIL_AVAILABLE, "psutil not installed")
class ClientPsutilTrafficTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.client = load_client("client-psutil")
        cls.client.INTERVAL = 1

    def _get_with_counters(self, samples):
        from types import SimpleNamespace
        counters = [{"eth0": SimpleNamespace(bytes_recv=rx, bytes_sent=tx)} for rx, tx in samples]
        with patch.object(self.client.psutil, "net_io_counters", side_effect=lambda pernic=True: counters.pop(0)):
            traffic = self.client.Traffic()
            traffic.get()
            return traffic.get()

    def test_normal_deltas(self):
        self.assertEqual(self._get_with_counters([(100, 200), (300, 600)]), (100, 200))

    def test_counter_reset_clamps_to_zero(self):
        self.assertEqual(self._get_with_counters([(1000, 2000), (10, 20)]), (0, 0))

    def test_zero_interval_returns_zero(self):
        from types import SimpleNamespace
        with patch.object(self.client, "INTERVAL", 0), \
             patch.object(self.client.psutil, "net_io_counters", return_value={"eth0": SimpleNamespace(bytes_recv=1, bytes_sent=1)}):
            self.assertEqual(self.client.Traffic().get(), (0, 0))


class ClientSslHostnameTest(unittest.TestCase):
    """connect_server() must verify against SSLHOSTNAME, not SERVER,
    when SSL is enabled and a custom hostname is configured."""

    _ADDR = ("203.0.113.10", 35601)

    def _connect(self, name, ssl_enabled, ssl_hostname, ssl_cert_path=""):
        if name == "client-psutil" and not PSUTIL_AVAILABLE:
            self.skipTest("psutil not installed")
        client = load_client(name)
        client.SERVER = self._ADDR[0]
        client.PORT = self._ADDR[1]
        client.SSLENABLED = ssl_enabled
        client.SSLHOSTNAME = ssl_hostname
        client.SSLCERTPATH = ssl_cert_path
        plain = MagicMock(name="plain")
        wrapped = MagicMock(name="tls")
        context = MagicMock(name="context")
        context.wrap_socket.return_value = wrapped
        with patch("socket.getaddrinfo",
                   return_value=[(4, 1, 6, "", self._ADDR)]), \
             patch("socket.socket", return_value=plain), \
             patch("ssl.SSLContext", return_value=context) as ssl_context:
            result = client.connect_server()
        return result, plain, wrapped, context, ssl_context

    def test_custom_ssl_hostname_used_for_verification(self):
        for name in ("client", "client-psutil"):
            with self.subTest(name=name):
                result, plain, wrapped, context, _ = self._connect(
                    name, 1, "status.example.test", "/tmp/ca.pem")
                self.assertIs(result, wrapped)
                context.wrap_socket.assert_called_once_with(
                    plain, server_hostname="status.example.test")
                wrapped.connect.assert_called_once_with(self._ADDR)
                context.load_verify_locations.assert_called_once_with(cafile="/tmp/ca.pem")
                self.assertIs(context.check_hostname, True)

    def test_empty_ssl_hostname_falls_back_to_server(self):
        for name in ("client", "client-psutil"):
            with self.subTest(name=name):
                result, plain, wrapped, context, _ = self._connect(name, 1, "")
                self.assertIs(result, wrapped)
                context.wrap_socket.assert_called_once_with(
                    plain, server_hostname=self._ADDR[0])

    def test_ssl_hostname_ignored_when_ssl_disabled(self):
        for name in ("client", "client-psutil"):
            with self.subTest(name=name):
                result, plain, _, _, ssl_context = self._connect(
                    name, 0, "status.example.test")
                self.assertIs(result, plain)
                ssl_context.assert_not_called()
                plain.connect.assert_called_once_with(self._ADDR)


class HashPasswordTest(unittest.TestCase):
    def test_hash_format_and_verification(self):
        result = subprocess.run(
            ["python3", str(REPO_ROOT / "other" / "hash-password.py"), "s3cret"],
            capture_output=True, text=True, check=True)
        parts = result.stdout.strip().split("$")
        self.assertEqual(parts[:2], ["", "sha256"])
        salt = bytes.fromhex(parts[2])
        self.assertEqual(len(salt), 16)
        self.assertEqual(hashlib.sha256(salt + b"s3cret").hexdigest(), parts[3])
        self.assertNotEqual(hashlib.sha256(salt + b"wrong").hexdigest(), parts[3])


if __name__ == "__main__":
    unittest.main()


class ClientEnvFileTest(unittest.TestCase):
    """Python clients read SERVER/PORT/USER/PASSWORD/... from an env file
    (or the real environment), never from hard-coded script values."""

    def _load_with_env(self, name, environ):
        with patch.dict(os.environ, environ, clear=True):
            return load_client(name)

    def test_env_file_parsing(self):
        for name in ("client", "client-psutil"):
            if name == "client-psutil" and not PSUTIL_AVAILABLE:
                self.skipTest("psutil not installed")
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                env_file = Path(tmp) / "client.env"
                env_file.write_text(
                    "# comment\n"
                    'export SERVER="example.test"\n'
                    "PORT=1234\n"
                    "USER=alice\n"
                    "PASSWORD='p@ss #word'\n"
                    "INTERVAL=notanint\n"
                    "SSLENABLED=1\n"
                    "SSLCERTPATH=/tmp/ca.pem\n"
                    "UNKNOWN_KEY=ignored\n")
                module = self._load_with_env(name, {"SERVERSTATUS_ENV": str(env_file)})
                self.assertEqual(module.SERVER, "example.test")
                self.assertEqual(module.PORT, 1234)
                self.assertEqual(module.USER, "alice")
                self.assertEqual(module.PASSWORD, "p@ss #word")
                self.assertEqual(module.INTERVAL, 1)  # invalid int falls back
                self.assertEqual(module.SSLENABLED, 1)
                self.assertEqual(module.SSLCERTPATH, "/tmp/ca.pem")
                self.assertEqual(module.SSLHOSTNAME, "")
                self.assertEqual(module.TRAFFIC_RST_DAY, 1)

    def test_real_environment_wins_over_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "client.env"
            env_file.write_text("SERVER=file.test\nPORT=1111\nUSER=file-user\nPASSWORD=file-pw\n")
            module = self._load_with_env("client", {
                "SERVERSTATUS_ENV": str(env_file), "SERVER": "env.test", "PORT": "2222"})
            self.assertEqual(module.SERVER, "env.test")
            self.assertEqual(module.PORT, 2222)
            self.assertEqual(module.USER, "file-user")  # unset in env: file wins

    def test_env_file_user_wins_over_ambient_login_user(self):
        # Shells/systemd always export USER as the login name; the
        # env file's USER must win or the client authenticates as the
        # OS user and sergate replies "Wrong username and/or password".
        for name in ("client", "client-psutil"):
            if name == "client-psutil" and not PSUTIL_AVAILABLE:
                self.skipTest("psutil not installed")
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                env_file = Path(tmp) / "client.env"
                env_file.write_text("SERVER=file.test\nUSER=file-user\nPASSWORD=file-pw\n")
                module = self._load_with_env(name, {
                    "SERVERSTATUS_ENV": str(env_file), "USER": "root"})
                self.assertEqual(module.USER, "file-user")

    def test_serverstatus_user_env_wins_over_file_user(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "client.env"
            env_file.write_text("SERVER=file.test\nUSER=file-user\nPASSWORD=file-pw\n")
            module = self._load_with_env("client", {
                "SERVERSTATUS_ENV": str(env_file), "USER": "root",
                "SERVERSTATUS_USER": "override-user"})
            self.assertEqual(module.USER, "override-user")

    def test_serverstatus_user_in_file_wins_over_ambient_user(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "client.env"
            env_file.write_text(
                "SERVER=file.test\nUSER=file-user\n"
                "SERVERSTATUS_USER=alias-user\nPASSWORD=file-pw\n")
            module = self._load_with_env("client", {
                "SERVERSTATUS_ENV": str(env_file), "USER": "root"})
            self.assertEqual(module.USER, "alias-user")

    def test_log_writes_to_stderr(self):
        # Regression: log() was syslog-only when syslog was importable,
        # so foreground runs looked hung. stderr must always get it.
        for name in ("client", "client-psutil"):
            if name == "client-psutil" and not PSUTIL_AVAILABLE:
                self.skipTest("psutil not installed")
            with self.subTest(name=name):
                module = self._load_with_env(name, {})
                captured = io.StringIO()
                with redirect_stderr(captured):
                    module.log("ServerStatus hello-test")
                self.assertIn("ServerStatus hello-test", captured.getvalue())

    def test_defaults_without_env_file(self):
        module = self._load_with_env("client", {})
        self.assertEqual(module.SERVER, "")
        self.assertEqual(module.PORT, 35601)
        self.assertEqual(module.INTERVAL, 1)
        self.assertEqual(module.SSLENABLED, 0)

    def test_explicit_missing_env_file_is_an_error(self):
        with self.assertRaises(SystemExit):
            self._load_with_env("client", {"SERVERSTATUS_ENV": "/definitely/missing/client.env"})

    def test_bash_client_requires_credentials(self):
        with tempfile.TemporaryDirectory() as tmp:
            empty_env = Path(tmp) / "client.env"
            empty_env.write_text("# no credentials\n")
            result = subprocess.run(["bash", str(REPO_ROOT / "clients" / "client.sh")],
                                    capture_output=True, text=True,
                                    env={"PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                                         "SERVERSTATUS_ENV": str(empty_env)})
        self.assertEqual(result.returncode, 1)
        self.assertIn("SERVER, USER and PASSWORD", result.stderr)

    def test_bash_client_env_file_user_wins_over_ambient(self):
        # Same ambient-USER regression as the Python clients: the
        # diagnostic must name the env file's user, not the login name.
        # The client either retries (netcat present) or exits for
        # missing netcat; both happen after the diagnostic.
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "client.env"
            env_file.write_text("SERVER=127.0.0.1\nPORT=9\nUSER=file-user\nPASSWORD=file-pw\n")
            env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                   "SERVERSTATUS_ENV": str(env_file), "USER": "root"}
            try:
                result = subprocess.run(["bash", str(REPO_ROOT / "clients" / "client.sh")],
                                        capture_output=True, text=True, env=env, timeout=4)
                output = result.stdout + result.stderr
            except subprocess.TimeoutExpired as exc:
                output = ((exc.stdout or b"").decode(errors="replace")
                          + (exc.stderr or b"").decode(errors="replace"))
        self.assertIn("connecting to 127.0.0.1:9 as file-user", output)
        self.assertNotIn("as root", output)

    def test_bash_client_explicit_missing_env_file_is_an_error(self):
        result = subprocess.run(["bash", str(REPO_ROOT / "clients" / "client.sh")],
                                capture_output=True, text=True,
                                env={"PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                                     "SERVERSTATUS_ENV": "/definitely/missing/client.env"})
        self.assertEqual(result.returncode, 1)
        self.assertIn("env file not found", result.stderr)
