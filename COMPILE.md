# Building fdcxpool

`fdcxpool` is the FDCX mining pool + stratum server — a fork of **ckpool** (GPL-3.0,
© Con Kolivas; see `NOTICE.md`). **Linux only** (uses epoll, prctl, etc.). Built with **CMake**,
like the node and miner.

Run it on a box with a **synced `fdcxd`** reachable on localhost RPC — the explorer box, or
the build box for testing. It does not need a GPU.

The pool talks to `fdcxd` via **`getblocktemplate`/`submitblock` RPC** (+ optional ZMQ
block-notify), serves miners over **Stratum V1**, and hashes shares with **FDCXHash** (built from
the `fdcx-hash` submodule). SHA-256 is portable C, used only for merkle roots / coinbase txids.

## Dependencies (Debian/Ubuntu)

```bash
sudo apt install build-essential cmake libssl-dev libzmq3-dev
```

- **cmake** — the build system; it also builds the `fdcx-hash` submodule (FDCXHash, the PoW) as a static
  lib and links it (single source of truth with the node — no vendored copy).
- **libssl-dev** — OpenSSL 1.1.1 or newer, for the TLS 1.3 stratum servers (`tlsurl`).
- **libzmq3-dev** — optional, for `zmqblock` fast block notifications from `fdcxd`.

## Build

FDCXHash is a git submodule, so clone with it (in an existing clone: `git submodule update --init`):

```bash
git clone --recursive https://github.com/fdcx-chain/fdcx-pool.git
```

**Out-of-tree** — binaries under `build/`, like the node and miner, source tree stays clean:

```bash
cd fdcx-pool
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

CMake creates `build/` itself — no `mkdir` needed. The build is self-contained: it configures +
builds `fdcx-hash` (→ `build/fdcxhash-build/`) before linking, no manual step. The configure output prints whether the optional ZMQ block-notify was
found (`ZMQ..............: yes/no`).

Binaries land in **`build/`**: `fdcxpool` (the pool/stratum server), `fdcxmsg` (admin socket
client), `notifier`.

After editing a `.c`/`.h`, just re-run `cmake --build build`. After editing `CMakeLists.txt`,
that same command reconfigures automatically. `setcap` for binding privileged ports is applied
at deploy time (see the systemd section), not by the build.

## Clean / reset to pristine

All build output lives under `build/` and is gitignored, so `git` tells you what is disposable:

```bash
cd fdcx-pool
git clean -dnx .      # DRY RUN: lists every disposable (build) file
git clean -dfx .      # remove all of it; keeps tracked source + build/.gitkeep
git restore .         # optional: revert local edits to tracked files (e.g. a conf) to the repo
```

⚠️ `git clean -dfx` also deletes untracked local files such as a `my.conf` holding real creds —
the `-dnx` dry run shows you first. Or just `rm -rf build/*` to wipe only the build output.

## Configure + run

```bash
cd fdcx-pool
cp fdcxpool.conf my.conf         # keep real creds OUT of git
# edit my.conf: set fdcxd rpc user/pass + your fdcxaddress (fdcx1… from `fdcx-cli getnewaddress`)
./build/fdcxpool -c my.conf
```

For testnet start from `fdcx-testnet.conf` instead (a `tfdcx1…` address from
`fdcx-cli -testnet getnewaddress`).

Config keys are FDCX-named: `fdcxd` (node RPC array), `fdcxaddress` (payout), `fdcxsig`.
Stratum listens on `3330` (mainnet) / `13330` (testnet); node RPC (`3328`/`13328`) stays
localhost. TLS 1.3 stratum is `tlsurl` (`3331` / `13331`) with `tlscert` and `tlskey`, PEM files the
pool user can read (a Let's Encrypt `fullchain.pem` and `privkey.pem` copy); a renewed pair is
loaded for new miners within a minute, no restart. **Solo mode is the `-B` CLI flag** (not a config key). See `fdcx-testnet.conf`'s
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
fdcxminer -P stratum+tls://<fdcx1 address>@<pool host>:3331
# without TLS (older miners)
fdcxminer -P stratum+tcp://<fdcx1 address>@<pool host>:3330
# testnet
fdcxminer -P stratum+tls://<tfdcx1 address>@<pool host>:13331
```

## Run as a service

Run it under its own user, with the config (it holds the node's RPC login), the logs and the
control sockets in a folder only that user can read:

```text
fdcxpool -c <config> -s <socket folder>
```

- `-c`: the config; a relative `"logdir"` in it is read from the working folder of the service.
- `-s`: control sockets and `main.pid`; keep them in the pool's own folder, not the default `/tmp`.
- `-B`: solo mode. Point `-c` at a testnet config to run testnet.
- The node's RPC must answer before the pool starts. Stratum ports below 1024 need
  `CAP_NET_BIND_SERVICE` on the binary.
- Each connected rig takes one open file and the pool takes at most 90% of its open file limit as
  rigs. A systemd service gets 1024 unless set (921 rigs): set `LimitNOFILE=65536` in the unit. The
  log shows the number at start ("Setting maxclients to ...").

## KAT (recommended before trusting shares)

Verify the pool's PoW shim matches the node byte-for-byte — wired into the test suite:

```bash
ctest --test-dir build --output-on-failure   # runs kat_fdcx_pow (PoW ↔ node) + sha256; expect PASS
```

Or run the KAT binary directly: `./build/kat_fdcx_pow` (expect "ALL KAT CHECKS PASS").
