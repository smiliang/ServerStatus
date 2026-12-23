# ServerStatus

ServerStatus is a rewrite of mojeda's ServerStatus script (itself derived from BlueVM's script). Clients report host metrics to a master server (`sergate`), which writes `status/json/stats.json`; the static web page fetches that file every two seconds and updates the table.

```
clients --(TCP, username:password, "update {json}")--> sergate --> status/json/stats.json --> status/index.html
```

## Requirements

- Master server: CMake 3.15+, a C++20 compiler, Boost, OpenSSL, nlohmann_json, Threads (CURL optional), and the `server/tgbot-cpp` submodule.
- Clients: Python 3, Bash, or Python 3 + `psutil`. `vnstat` is optional and only used for cumulative traffic totals.

## Master Server

```sh
git clone https://github.com/BotoX/ServerStatus.git
cd ServerStatus
git submodule update --init
cmake -S server -B build
cmake --build build
./build/sergate -h
```

Options: `-v` verbose, `-c` config file, `-d` web directory, `-b` bind address, `-p` port (default `35601`), `-e` env file (default: `server.env` next to the config file).

### Configuration

Credentials and listen settings live in an env file, not in `config.json` or the executable. Copy `server/server.env.example` to `server.env` next to `config.json` (or pass `-e /path/to/server.env`, or set `SERVERSTATUS_ENV`) and fill it in:

```sh
cp server/server.env.example server/server.env
chmod 600 server/server.env
```

`config.json` holds the non-secret display fields (`username`, `name`, `type`, `host`, `location`) plus either a `"password"` value or a `"password_env"` naming a variable in the env file (preferred):

```json
{"username": "s01", "name": "Mainserver 1", "type": "Dedicated Server",
 "host": "GenericServerHost123", "location": "Austria",
 "password_env": "SERVERSTATUS_S01_PASSWORD"}
```

A `password_env` variable that is missing or empty makes `sergate` skip that entry (logged) instead of starting with a broken login. `SIGHUP` reloads `config.json` and re-reads values that came from the env file, so rotating a password in `server.env` plus `kill -HUP` takes effect without a restart. The env file can also set `SERGATE_CONFIG`, `SERGATE_WEB_DIR`, `SERGATE_BIND`, `SERGATE_PORT` and `SERGATE_VERBOSE` as defaults; command-line flags (`-c`, `-d`, `-b`, `-p`, `-v`, `-e`) always win, and a real environment variable wins over the file. Add `"disabled": true` to hide a server and reject its authentication. Optional per-client Telegram alert controls: `"IPv6MsgDisabled": true` and `"AllMsgDisabled": true`.

Prefer storing passwords hashed instead of in plaintext. Generate a hash with `python3 other/hash-password.py '<password>'` and use the `$sha256$<salt>$<digest>` output as the `"password"` value (or as the `password_env` variable's value); clients keep sending the plaintext password and `sergate` verifies it. Plaintext values are still accepted for existing deployments. Failed logins are throttled per IP (60s ban after 3 failures in 5 minutes, escalating to 5 and 30 minutes), so a single typo never locks out a legitimate client.

Send `SIGHUP` to reload the config; a malformed config is logged and the previous configuration is kept. The server caps at 32 clients, allows one connection per user (multiple users may share an IP, e.g. behind NAT), and drops authed clients idle for more than 60 seconds — keep client `INTERVAL` below that.

### Telegram alerts (optional)

The bot is disabled unless both variables are set. Put them in the server env file (see `server/server.env.example`) or export them:

```sh
# in server.env
SERVERSTATUS_BOT_TOKEN=...
SERVERSTATUS_CHAT_PASSWD=...
# or, equivalently:
SERVERSTATUS_BOT_TOKEN=... SERVERSTATUS_CHAT_PASSWD=... ./build/sergate
```

The bot reads these once at startup, so restart `sergate` to change them; `SIGHUP` does not restart the bot thread (it does refresh `password_env` values).

Bind a chat by sending the bot `passwd <chat-password>` exactly. Alert state is persisted in a `chatId` file next to the working directory.

### Deployment behind nginx

`sergate` speaks a plain, unauthenticated-encryption line protocol — it has no TLS. Do not publish port 35601 directly. Bind it to a private interface (`-b 127.0.0.1`) and reach it only through your reverse proxy / trusted network, e.g. an nginx `stream` block proxying to localhost, or an SSH/VPN tunnel. Terminate any TLS at the proxy; `sergate` still receives plaintext locally. The `SSLENABLED` client option only works if such a proxy negotiates TLS and unwraps it before forwarding to `sergate`. When `SSLENABLED` is set, the client verifies the proxy certificate against `SERVER` by default; if you connect by IP (or another name) but the certificate is issued for a different name, set `SSLHOSTNAME` to the certificate's SAN, and set `SSLCERTPATH` to a trusted CA or self-signed certificate bundle.

Deployment units live in `other/`: `sergate.service` (systemd) and `sergate.initd` (SysV). The web user running `sergate` must be able to write to `<web-dir>/json/`. Under systemd the unit logs to the journal (`journalctl -u sergate -b`), runs verbose, and restarts only on failure; `sergate` logs the signal that ended it and any fatal signal (segfault, abort, …) before dying, so a restart always leaves a reason in the journal.

## Clients

All three clients are supported and fully interchangeable. Configure them with an env file, never by editing the script: copy `clients/client.env.example` to `client.env` next to the client script and fill in `SERVER`, `PORT`, `USER`, `PASSWORD`, `INTERVAL` (and optionally `SSLENABLED`, `SSLCERTPATH`, `SSLHOSTNAME`, `TRAFFIC_RST_DAY`). The file is found via `$SERVERSTATUS_ENV`, next to the script, or `./client.env`; a real environment variable always wins over the file, except `USER`, which the file always wins over (shells and systemd export `USER` as the login name, not the sergate user -- use `SERVERSTATUS_USER` to override from the environment). `chmod 600 client.env`. Then run the client directly (or via `other/client-setup.sh`, which downloads a pristine client, writes `client.env` for you, and optionally installs an autostart unit).

- `clients/client.py` — Python 3, Linux (`/proc`-based).
- `clients/client-psutil.py` — Python 3 + `psutil`, cross-platform.
- `clients/client.sh` — Bash, Linux (needs `netcat` or `ncat`).

Clients reconnect automatically if the master server goes down.

## Frontend

Serve the `status/` directory with any static web server. `status/json/stats.json` is generated by `sergate` (written atomically via a temporary file) and must be writable by it; do not commit it.

## Testing

There is no unit-test suite. CI (`.github/workflows/ci.yml`) builds `sergate`, syntax-checks the Python and shell scripts, and runs the end-to-end smoke test:

```sh
cmake -S server -B build && cmake --build build
SERGATE_BIN=$PWD/build/sergate python3 -m unittest discover -s tests -v
```

`tests/test_smoke.py` starts `sergate` on a free local port and verifies authentication (including rejection of disabled users), `stats.json` generation, and that a bad `SIGHUP` reload does not kill the server.

## License

WTFPL (see `COPYING`).
