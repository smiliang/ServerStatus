#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import calendar
import collections
import json
import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import time
from datetime import date

# Configuration comes from the environment or an env file -- never from
# editing this script. Precedence: real environment > env file > defaults.
# Exception: a USER= line in the env file always wins over the ambient
# environment. Shells and systemd always export USER as the *login*
# name, so trusting the ambient value would authenticate as the OS
# user instead of the sergate user (the reported "Wrong username and/or
# password" loop). Set SERVERSTATUS_USER to override the file from the
# environment.
# The env file is the first existing of $SERVERSTATUS_ENV, client.env next
# to this script, or ./client.env. See clients/client.env.example.
# Only the keys below are read; values may be quoted, an "export" prefix
# and "#" comments are allowed. No shell expansion is performed.

def _env_file_candidates():
	candidates = []
	if os.environ.get("SERVERSTATUS_ENV"):
		candidates.append(os.environ["SERVERSTATUS_ENV"])
	candidates.append(os.path.join(os.path.dirname(os.path.abspath(__file__)), "client.env"))
	candidates.append("client.env")
	return candidates


def _parse_env_value(raw):
	value = raw.strip()
	if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
		return value[1:-1]
	return value


def load_env():
	for path in _env_file_candidates():
		if not os.path.isfile(path):
			if os.environ.get("SERVERSTATUS_ENV"):
				raise SystemExit(f"ServerStatus: env file not found: {path}")
			continue
		try:
			with open(path, "r", encoding="utf-8") as handle:
				lines = handle.readlines()
		except OSError as exc:
			raise SystemExit(f"ServerStatus: cannot read env file {path}: {exc}") from exc
		for line in lines:
			line = line.strip()
			if not line or line.startswith("#"):
				continue
			if line.startswith("export "):
				line = line[len("export "):].lstrip()
			key, sep, value = line.partition("=")
			if not sep or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", key.strip()):
				continue
			key = key.strip()
			# USER from the file always wins (see header); for every
			# other key a real environment variable wins over the file.
			if key == "USER" or key not in os.environ:
				os.environ[key] = _parse_env_value(value)
		return  # first existing env file wins


def _env_int(name, default):
	try:
		return int(os.environ.get(name, "") or default)
	except ValueError:
		return default


load_env()

SERVER = os.environ.get("SERVER", "")
PORT = _env_int("PORT", 35601)
# SERVERSTATUS_USER (env or file) beats both the file's USER= and any
# ambient USER; otherwise the file's USER= (which load_env() applied
# over the ambient value) or, with no env file, the environment's USER.
USER = os.environ.get("SERVERSTATUS_USER") or os.environ.get("USER", "")
PASSWORD = os.environ.get("PASSWORD", "")
INTERVAL = _env_int("INTERVAL", 1)  # Update interval
SSLENABLED = _env_int("SSLENABLED", 0)
SSLCERTPATH = os.environ.get("SSLCERTPATH", "")
SSLHOSTNAME = os.environ.get("SSLHOSTNAME", "")
TRAFFIC_RST_DAY = _env_int("TRAFFIC_RST_DAY", 1)


try:
	import syslog as _syslog
except ImportError:
	_syslog = None
_LOG_ERR = _syslog.LOG_ERR if _syslog is not None else 3
_LOG_WARNING = _syslog.LOG_WARNING if _syslog is not None else 4

def log(msg, level=_LOG_ERR):
	# Always write to stderr so a foreground run is visible; also send
	# to syslog when available so systemd/journal captures it.
	# (Previously syslog-only, so terminal runs appeared to hang.)
	print(msg, file=sys.stderr, flush=True)
	if _syslog is not None:
		try:
			_syslog.syslog(level, msg)
		except Exception:
			pass


g_vnstat_dumpdb = True
g_default_NIC = "eth0"

def get_uptime():
	try:
		with open('/proc/uptime', 'r') as f:
			return int(f.readline().split('.')[0])
	except (OSError, ValueError, IndexError):
		return 0

def get_memory():
	re_parser = re.compile(r'^(?P<key>\S*):\s*(?P<value>\d*)\s*kB')
	result = dict()
	try:
		with open('/proc/meminfo') as f:
			for line in f:
				match = re_parser.match(line)
				if match:
					key, value = match.groups(['key', 'value'])
					result[key] = int(value)
	except OSError:
		return 0, 0, 0, 0
	try:
		MemTotal = float(result['MemTotal'])
		MemUsed = MemTotal - (float(result.get('Cached', 0)) + float(result.get('MemFree', 0)))
		return int(MemTotal), int(MemUsed), int(result.get('SwapTotal', 0)), int(result.get('SwapFree', 0))
	except KeyError:
		return 0, 0, 0, 0

def get_hdd():
	try:
		result = subprocess.run(['df', '-Tlm', '--total', '-t', 'ext4', '-t', 'ext3', '-t', 'ext2', '-t', 'reiserfs', '-t', 'jfs', '-t', 'ntfs', '-t', 'fat32', '-t', 'exfat', '-t', 'btrfs', '-t', 'fuseblk', '-t', 'zfs', '-t', 'simfs', '-t', 'xfs'], capture_output=True, text=True, timeout=10)
	except (OSError, subprocess.SubprocessError):
		return 0, 0
	if result.returncode != 0 or not result.stdout.strip():
		return 0, 0
	try:
		fields = result.stdout.splitlines()[-1].split()
		return int(fields[2]), int(fields[3])
	except (IndexError, ValueError):
		return 0, 0

def get_load():
	try:
		return os.getloadavg()[0]
	except OSError:
		return -1.0

def get_time():
	try:
		with open("/proc/stat", "r") as stat_file:
			fields = stat_file.readline().split()
		if fields and fields[0] == "cpu":
			fields = fields[1:]
		if not fields:
			return [0] * 10
		return [int(v) for v in fields]
	except (OSError, ValueError, IndexError):
		return [0] * 10

def delta_time():
	x = get_time()
	time.sleep(INTERVAL)
	y = get_time()
	count = min(len(x), len(y))
	for i in range(count):
		y[i] -= x[i]
	return y[:count]

def get_cpu():
	t = delta_time()
	if len(t) < 4:
		return 0.0
	st = sum(t)
	if st == 0:
		st = 1
	# get_time() returns [user, nice, system, idle, iowait, irq,
	# softirq, steal, guest, guest_nice]; idle is index 3. Every
	# other field (including iowait) counts as busy, as in client.sh.
	result = 100 - (t[3] * 100.00 / st)
	return round(max(0.0, min(100.0, result)), 0)

class Traffic:
	def __init__(self):
		self.rx = collections.deque(maxlen=10)
		self.tx = collections.deque(maxlen=10)

	def get(self):
		try:
			with open('/proc/net/dev', 'r') as f:
				net_dev = f.readlines()
		except OSError:
			return 0, 0
		avgrx = 0
		avgtx = 0
		for dev in net_dev[2:]:
			try:
				name, rest = dev.split(':', 1)
				if name.strip() == "lo" or name.find("tun") > -1 or name.find("veth") > -1 or name.find("docker") > -1 or name.find("br-") > -1:
					continue
				fields = rest.split()
				avgrx += int(fields[0])
				avgtx += int(fields[8])
			except (ValueError, IndexError):
				continue
		self.rx.append(avgrx)
		self.tx.append(avgtx)
		avgrx = 0
		avgtx = 0
		l = len(self.rx)
		for x in range(l - 1):
			# counters can reset (restart/reboot); never report negative rates
			avgrx += max(0, self.rx[x + 1] - self.rx[x])
			avgtx += max(0, self.tx[x + 1] - self.tx[x])
		if l == 0 or INTERVAL == 0:
			return 0, 0
		return int(avgrx / l / INTERVAL), int(avgtx / l / INTERVAL)

def testVnstatDumpDb():
	global g_vnstat_dumpdb
	global g_default_NIC
	if shutil.which("vnstat") is None:
		g_vnstat_dumpdb = False
		g_default_NIC = ""
		return
	try:
		result = subprocess.run(["vnstat", "--dumpdb"], capture_output=True, text=True, timeout=10)
	except (OSError, subprocess.SubprocessError):
		g_vnstat_dumpdb = False
		g_default_NIC = ""
		return
	if "Unknown parameter" in result.stdout:
		g_vnstat_dumpdb = False
		try:
			result = subprocess.run(["ip", "-o", "-4", "route", "show", "to", "default"], capture_output=True, text=True, timeout=10)
			match = re.search(r"\bdev\s+(\S+)", result.stdout)
			if match:
				g_default_NIC = match.group(1)
		except (OSError, subprocess.SubprocessError):
			pass

def vnstatDumpdb():
	NET_IN = 0
	NET_OUT = 0
	try:
		result = subprocess.run(["vnstat", "--dumpdb"], capture_output=True, text=True, timeout=10)
	except (OSError, subprocess.SubprocessError):
		return NET_IN, NET_OUT
	for line in result.stdout.splitlines():
		if line[0:4] == "m;0;":
			try:
				mdata = line.split(";")
				NET_IN = int(mdata[3]) * 1024 * 1024
				NET_OUT = int(mdata[4]) * 1024 * 1024
			except (IndexError, ValueError):
				pass
			break
	return NET_IN, NET_OUT

def vnstatJson():
	NET_IN = 0
	NET_OUT = 0
	if not g_default_NIC:
		return NET_IN, NET_OUT
	try:
		result = subprocess.run(["vnstat", "--json"], capture_output=True, text=True, timeout=10)
	except (OSError, subprocess.SubprocessError):
		return NET_IN, NET_OUT
	if result.returncode != 0:
		return NET_IN, NET_OUT
	try:
		data = json.loads(result.stdout)
		for iface in data.get("interfaces", []):
			if iface.get("name") != g_default_NIC:
				continue
			vss = iface.get("traffic", {}).get("day", [])
			break
		else:
			return NET_IN, NET_OUT
	except (ValueError, AttributeError):
		return NET_IN, NET_OUT
	today = date.today().day
	tomonth = date.today().month
	tomonth_last_day = calendar.monthrange(date.today().year, tomonth)[1]
	tomonth_rst_day = TRAFFIC_RST_DAY if TRAFFIC_RST_DAY <= tomonth_last_day else tomonth_last_day
	lamonth = tomonth - 1 if tomonth - 1 > 0 else 12
	lamyear = date.today().year if tomonth - 1 > 0 else date.today().year - 1
	lamonth_last_day = calendar.monthrange(lamyear, lamonth)[1]
	lamonth_rst_day = TRAFFIC_RST_DAY if TRAFFIC_RST_DAY <= lamonth_last_day else lamonth_last_day
	for vs in vss:
		try:
			if "date" not in vs or "month" not in vs["date"] or "day" not in vs["date"]:
				continue
			month = int(vs["date"]["month"])
			day = int(vs["date"]["day"])
			if today < tomonth_rst_day and (month == tomonth or (lamonth == month and day >= lamonth_rst_day)):
				NET_IN += int(vs["rx"])
				NET_OUT += int(vs["tx"])
			elif today >= tomonth_rst_day and month == tomonth and day >= tomonth_rst_day:
				NET_IN += int(vs["rx"])
				NET_OUT += int(vs["tx"])
		except (ValueError, TypeError):
			continue
	return NET_IN, NET_OUT

def data():
	if g_vnstat_dumpdb:
		return vnstatDumpdb()
	else:
		return vnstatJson()

def get_network(ip_version):
	if ip_version == 4:
		HOST = "ipv4.google.com"
	elif ip_version == 6:
		HOST = "ipv6.google.com"
	else:
		return False
	try:
		socket.create_connection((HOST, 80), 2).close()
		return True
	except Exception as e:
		try:
			log(f"ServerStatus Network test 80 exception {e}", _LOG_WARNING)
			socket.create_connection((HOST, 443), 2).close()
			return True
		except Exception as e1:
			log(f"ServerStatus Network test 443 exception {e1}", _LOG_WARNING)
	return False

def connect_server():
	for family, socktype, proto, canonname, sockaddr in socket.getaddrinfo(SERVER, PORT, socket.AF_UNSPEC, socket.SOCK_STREAM):
		sock = socket.socket(family, socktype, proto)
		try:
			if SSLENABLED:
				context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
				context.verify_mode = ssl.CERT_REQUIRED
				context.check_hostname = True
				if SSLCERTPATH:
					context.load_verify_locations(cafile=SSLCERTPATH)
				sock = context.wrap_socket(sock, server_hostname=SSLHOSTNAME or SERVER)
			sock.connect(sockaddr)
			return sock
		except OSError:
			sock.close()
	raise OSError(f"Could not connect to {SERVER}:{PORT}")

def recv_data(s):
	return s.recv(1024).decode("utf-8", "replace").replace(chr(0), "")

if __name__ == '__main__':
	if not SERVER or not USER or not PASSWORD:
		log("ServerStatus: SERVER, USER and PASSWORD must be set. Copy clients/client.env.example to client.env next to this script (or set SERVERSTATUS_ENV), or export them in the environment.", _LOG_ERR)
		raise SystemExit(1)
	socket.setdefaulttimeout(30)
	testVnstatDumpDb()
	log(f"ServerStatus: connecting to {SERVER}:{PORT} as {USER} (password not shown)")
	while True:
		s = None
		try:
			log(f"ServerStatus Connecting to {SERVER}:{PORT} as {USER}...")
			s = connect_server()
			response = recv_data(s)
			if response.find("Authentication required") > -1:
				auth = USER + ':' + PASSWORD + '\n'
				s.send(auth.encode())
				response = recv_data(s)
				if response.find("Authentication successful") < 0:
					if response.find("Only one connection per user allowed") > -1:
						# Another instance is still live; retry, do not
						# treat this as a credentials error.
						log(f"ServerStatus: {response.strip()}", _LOG_ERR)
						raise OSError(response.strip())
					# Bad credentials will not fix themselves by
					# retrying every few seconds -- and the server
					# bans the source after a few failed attempts.
					# Exit so the failure is visible and fixable;
					# a unit with Restart=always will retry it.
					log(f"ServerStatus Auth Error for user {USER!r} at {SERVER}:{PORT}: {response.strip()} -- check USER/PASSWORD in client.env match sergate's config.json", _LOG_ERR)
					if s is not None:
						s.close()
					raise SystemExit(1)
			else:
				log(f"ServerStatus Server Response Error: {response}", _LOG_ERR)
				raise OSError(f"unexpected server response: {response!r}")
			log(f"ServerStatus connected. {response}")
			if response.find("IPv4") == -1 and response.find("IPv6") == -1:
				response = recv_data(s)
				log(f"ServerStatus Server Response: {response}")
			timer = 0
			check_ip = 0
			if response.find("IPv4") > -1:
				check_ip = 6
			elif response.find("IPv6") > -1:
				check_ip = 4
			else:
				log(f"ServerStatus check ip info error: {response}", _LOG_ERR)
				raise OSError(f"check ip info error: {response!r}")
			traffic = Traffic()
			traffic.get()
			while True:
				CPU = get_cpu()
				NetRx, NetTx = traffic.get()
				NET_IN, NET_OUT = data()
				Uptime = get_uptime()
				Load = get_load()
				MemoryTotal, MemoryUsed, SwapTotal, SwapFree = get_memory()
				HDDTotal, HDDUsed = get_hdd()
				array = {}
				if not timer:
					array['online' + str(check_ip)] = get_network(check_ip)
					timer = 120
				else:
					timer -= 1 * INTERVAL
				array['uptime'] = Uptime
				array['load'] = Load
				array['memory_total'] = MemoryTotal
				array['memory_used'] = MemoryUsed
				array['swap_total'] = SwapTotal
				array['swap_used'] = SwapTotal - SwapFree
				array['hdd_total'] = HDDTotal
				array['hdd_used'] = HDDUsed
				array['cpu'] = CPU
				array['network_rx'] = NetRx
				array['network_tx'] = NetTx
				array['network_in'] = NET_IN
				array['network_out'] = NET_OUT
				array['traffic_rst_day'] = TRAFFIC_RST_DAY
				array['sent'] = int(time.time() * 1000)  # epoch ms, stamped just before sending (server measures one-way delay)
				updateContent = "update " + json.dumps(array) + "\n"
				s.send(updateContent.encode())
		except KeyboardInterrupt:
			# Ctrl-C: exit quietly instead of re-raising a traceback
			# chained to whatever was being retried.
			if s is not None:
				s.close()
			break
		except socket.error as exc:
			log(f"ServerStatus Disconnected: {exc}", _LOG_ERR)
			if s is not None:
				s.close()
			try:
				time.sleep(3)
			except KeyboardInterrupt:
				break
		except Exception as exc:
			log(f"ServerStatus Caught Exception: {exc}", _LOG_ERR)
			if s is not None:
				s.close()
			try:
				time.sleep(3)
			except KeyboardInterrupt:
				break
