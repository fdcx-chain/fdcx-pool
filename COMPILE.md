# Building fdcxpool

`fdcxpool` is the FDCX mining pool + stratum server — a fork of **ckpool** (GPL-3.0,
© Con Kolivas; see `NOTICE.md`). **Linux only** (uses epoll, prctl, etc.). Built with **CMake**,
like the node and miner.

Run it on a box with a **synced `fdcxd`** reachable on localhost RPC — the explorer box, or
the build box for testing. It does not need a GPU.

The pool talks to `fdcxd` via **`getblocktemplate`/`submitblock` RPC** (+ optional ZMQ
block-notify), serves miners over **Stratum V1**, and hashes shares with **FDCXHash** (built from
`src/fdcx-hash`). SHA-256 is portable C, used only for merkle roots / coinbase txids.

## Dependencies (Debian/Ubuntu)

```bash
sudo apt install build-essential cmake pkg-config libzmq3-dev
```

- **cmake** — the build system; it also builds `src/fdcx-hash` (FDCXHash, the PoW) as a static
  lib and links it (single source of truth with the node — no vendored copy).
- **libzmq3-dev** — optional, for `zmqblock` fast block notifications from `fdcxd`.

## Build

**Out-of-tree** — binaries under `build/`, like the node and miner, source tree stays clean:

```bash
cd src/fdcx-pool
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

`build/` is a tracked empty dir (`build/.gitkeep`), so no `mkdir` is needed. The build is
self-contained: it configures + builds `src/fdcx-hash` (→ `build/fdcxhash-build/`) before
linking, no manual step. The configure output prints whether the optional ZMQ block-notify was
found (`ZMQ..............: yes/no`).

Binaries land in **`build/`**: `fdcxpool` (the pool/stratum server), `fdcxmsg` (admin socket
client), `notifier`.

After editing a `.c`/`.h`, just re-run `cmake --build build`. After editing `CMakeLists.txt`,
that same command reconfigures automatically. `setcap` for binding privileged ports is applied
at deploy time (see the systemd section), not by the build.

## Clean / reset to pristine

All build output lives under `build/` and is gitignored, so `git` tells you what is disposable:

```bash
cd src/fdcx-pool
git clean -dnx .      # DRY RUN: lists every disposable (build) file
git clean -dfx .      # remove all of it; keeps tracked source + build/.gitkeep
git restore .         # optional: revert local edits to tracked files (e.g. a conf) to the repo
```

⚠️ `git clean -dfx` also deletes untracked local files such as a `my.conf` holding real creds —
the `-dnx` dry run shows you first. Or just `rm -rf build/*` to wipe only the build output.

## Configure + run (testnet)

```bash
cd src/fdcx-pool
cp fdcx-testnet.conf my.conf     # keep real creds OUT of git
# edit my.conf: set fdcxd rpc user/pass + your fdcxaddress (tfdcx… from `fdcx-cli -testnet getnewaddress`)
./build/fdcxpool -c my.conf
```

Config keys are FDCX-named: `fdcxd` (node RPC array), `fdcxaddress` (payout), `fdcxsig`.
Stratum listens on `13330` (testnet) / `3330` (mainnet); node RPC (`13328`/`3328`) stays
localhost. **Solo mode is the `-B` CLI flag** (not a config key). See `fdcx-testnet.conf`'s
inline notes for the full option list.

**ZMQ fast block-notify (optional, needs `libzmq3-dev` at build time).** For it to work,
`fdcxd` must publish on the endpoint the pool's `zmqblock` config points at (default
`tcp://127.0.0.1:28332`) — add to `fdcx.conf` and restart the node:

```
zmqpubhashblock=tcp://127.0.0.1:28332
```

With both sides matching, the pool builds a fresh template the instant a block lands (fewer
stale shares). If the node doesn't publish, the pool falls back to polling (`blockpoll`) — no
harm, just slower to notice new blocks.

Miners connect with:
```bash
fdcxminer -P stratum+tcp://<tfdcx address>@<pool host>:13330
```

## Run as a systemd service

A sample unit is shipped: **[`fdcxpool.service`](fdcxpool.service)** (no install script — build
per above, then use the unit). It mirrors the fdcxd deployment: a **dedicated `fdcxpool` user**
with its own **home dir**, and everything the pool owns lives under it — nothing in `/etc`:

```
/home/fdcxpool/fdcxpool.conf     config
/home/fdcxpool/logs/             data: fdcxpool.log, users/, workers/, pool/, share logs  ("logdir")
/home/fdcxpool/run/              control sockets  (-s; keep under the home, not the default /tmp)
```

```bash
sudo install -m 0755 build/fdcxpool build/fdcxmsg build/notifier /usr/local/bin/
sudo setcap CAP_NET_BIND_SERVICE=+eip /usr/local/bin/fdcxpool   # bind stratum ports < 1024 if needed
sudo useradd -r -m -d /home/fdcxpool -s /usr/sbin/nologin fdcxpool
sudo -u fdcxpool cp my.conf /home/fdcxpool/fdcxpool.conf        # config with real creds
sudo -u fdcxpool mkdir -p /home/fdcxpool/logs /home/fdcxpool/run
sudo cp fdcxpool.service /etc/systemd/system/
sudo systemctl enable --now fdcxpool                           # journalctl -u fdcxpool -f
```

The unit sets `WorkingDirectory=/home/fdcxpool`, so the config's `"logdir" : "logs"` resolves
to `/home/fdcxpool/logs`, and `-s /home/fdcxpool/run/` keeps the control sockets off `/tmp`.
It starts after `fdcxd.service` when the node is on the same box; add `-B` to `ExecStart` for
solo mode; point `-c` at a testnet config to run testnet.

## KAT (recommended before trusting shares)

Verify the pool's PoW shim matches the node byte-for-byte — wired into the test suite:

```bash
ctest --test-dir build --output-on-failure   # runs kat_fdcx_pow (PoW ↔ node) + sha256; expect PASS
```

Or run the KAT binary directly: `./build/kat_fdcx_pow` (expect "ALL KAT CHECKS PASS").
