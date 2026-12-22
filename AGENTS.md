# Repository Guidelines

ServerStatus reports host metrics to a C++ master server (`sergate`), which writes `status/json/stats.json` for the static web frontend to poll.

## Project Structure & Module Organization

- `server/` — master server: `src/*.cpp|*.c` with paired headers, shared headers in `include/`, build in `CMakeLists.txt`, example settings in `config.json`.
- `clients/` — reporters: `client.py` (Python 3, Linux), `client-psutil.py` (Python 3 + psutil, cross-platform), `client.sh` (Bash). There is no Windows client.
- `status/` — static frontend: `index.html`, `js/serverstatus.js`, `css/`, `img/`; `json/stats.json` is generated at runtime.
- `other/` — deployment helpers: `client-setup.sh`, `sergate.initd`, `sergate.service`.
- `tests/` — end-to-end smoke test; `.github/workflows/ci.yml` builds and runs it.
- `server/tgbot-cpp/` — third-party Git submodule; do not patch it directly.

## Build, Test, and Development Commands

```sh
git submodule update --init
cmake -S server -B build -DCMAKE_POLICY_DEFAULT_CMP0167=NEW && cmake --build build
# requires CMake 3.15+, C++20 compiler, Boost, OpenSSL, nlohmann_json, Threads; CURL optional.
# The CMP0167 flag silences a policy warning emitted by the tgbot-cpp submodule's own
# cmake_minimum_required(3.16); it cannot be set from the parent CMakeLists.txt.
./build/sergate -h                                  # show options: -c config, -d web-dir, -b bind, -p port, -v verbose
python3 clients/client.py                            # configure via clients/client.env (see clients/client.env.example), not by editing the script
python3 -m py_compile clients/client.py clients/client-psutil.py
bash -n clients/client.sh other/client-setup.sh
SERGATE_BIN=$PWD/build/sergate python3 -m unittest discover -s tests -v
```

## Coding Style & Naming Conventions

No formatter or linter is configured; preserve surrounding style. Use tabs for indentation. C++ uses `C`-prefixed classes, `m_` members, `m_a` arrays, and `PascalCase` methods. Python uses `snake_case` functions and uppercase top-level client settings. Bash uses `snake_case` functions with `local` variables. Keep client implementations behaviourally in sync when changing the protocol.

## Testing Guidelines

No coverage requirement, but `tests/test_smoke.py` is the regression gate: it starts `sergate` on a free port and checks auth, `stats.json` output, and bad-reload survival. Run it plus the `py_compile`/`bash -n` checks before submitting.

## Commit & Pull Request Guidelines

History uses short, imperative, single-line messages without a conventional prefix, e.g. `Fix CMake 4 build and oversized-line wedge` or `Support traffic reset day`. Match that style. Pull requests should describe the change, state which component it touches (`server/`, `clients/`, `status/`), list manual verification steps, link related issues, and include screenshots for frontend changes.

## Security & Configuration Tips

Never commit real client passwords from `config.json`/client scripts or certificates. Telegram credentials come only from the `SERVERSTATUS_BOT_TOKEN` and `SERVERSTATUS_CHAT_PASSWD` environment variables. `sergate` has no TLS — bind it privately and front it with nginx/VPN; do not publish port 35601. Keep `status/json/` generated files out of commits, and test with throwaway credentials and a non-default port when possible.

## Linux Build & Test Verification (C++ Server + Python/Bash Client)
- Always verify changes inside the `linux-verify` Docker Sandbox (`sbx`) before completing any task.
- When running `sbx`, never append outer pipes, redirections (`2>&1`), or `&&` chains outside the `sbx` command. Put any piping, redirection, or output truncation (`| head`) inside the quoted command passed to `sbx exec ... bash -c '...'`.
- **1. Build the C++ Server on Linux (`OpenSSL`, `Threads`, `Curl`):**
  Always build into `build-linux/` (never overwrite the macOS `build/` folder):
  `sbx exec linux-verify bash -c "cmake -S server -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_POLICY_DEFAULT_CMP0167=NEW && cmake --build build-linux"` (run inside the sandbox copy of the repo; the host path is not mounted there, so `sbx cp` the tree in first)
- **2. Run Full `pytest` Suite (Mock Tests + Real Integration Tests):**
  Pass `SERVER_BIN` pointing to the compiled Linux executable in `build-linux/`:
  `sbx exec linux-verify bash -c "cd /home/agent/workspace/ServerStatus && SERVER_BIN=$PWD/build-linux/sergate /opt/venv/bin/pytest -v"`
- **3. Writing Integration Tests:**
  - Keep existing fast mock tests intact.
  - Add real integration tests (using the `live_server` fixture) that test:
    1. Your Python client (`psutil` metrics/process interactions + HTTP/HTTPS requests) against the live C++ server.
    2. Your Bash client scripts invoked via `subprocess.run(["bash", ...])` pointed at `live_server["url"]`.
    3. Serving static HTML, jQuery, and Bootstrap assets over HTTP from a static file server hosting the web directory `sergate` writes `json/stats.json` into (sergate itself is TCP-only; verifying HTTP 200 and expected DOM/asset payloads).
- **Guardrails:**
  - Keep `build-linux/` in `.gitignore`.
  - Never create or modify `.venv` inside the repo root; install any additional Linux Python packages into `/opt/venv`.

