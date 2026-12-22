"""Unit tests for the Python clients.

Runs without /proc, vnstat, or a network: every external input is mocked.
The psutil client tests are skipped when psutil is not installed.
"""
import hashlib
import importlib.util
import json
import subprocess
import unittest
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
        # get_time() returns [nice, system, idle, iowait]
        samples = iter([[0, 0, 0, 0], [10, 10, 80, 0]])
        with patch.object(self.client, "get_time", side_effect=lambda: next(samples)):
            self.assertEqual(self.client.get_cpu(), 20.0)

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
