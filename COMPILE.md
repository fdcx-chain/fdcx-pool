# Building fdcxpool

`fdcxpool` is the FDCX mining pool + stratum server — a fork of **ckpool** (GPL-3.0,
© Con Kolivas; see `NOTICE.md`). **Linux only** (uses epoll, prctl, etc.). Uses autotools.

Run it on a box with a **synced `fdcxd`** reachable on localhost RPC — the explorer box, or
the build box for testing. It does not need a GPU.

## Dependencies (Debian/Ubuntu)

```bash
sudo apt install build-essential autoconf automake libtool pkg-config \
                 yasm libzmq3-dev cmake libsodium-dev
```

- **cmake** — required: `src/fdcx-hash` (FDCXHash, the PoW) is built as a static lib via its
  own CMake and linked in (single source of truth with the node).
- **yasm** — optional, enables the SHA-256 x86/ARM assembly paths (faster merkle/coinbase).
- **libzmq3-dev** — optional, for `zmqblock` fast block notifications from `fdcxd`.
- **libsodium-dev** — optional, only for Stratum V2 (also needs the vendored `src/secp256k1`,
  which is built in-tree automatically). SV2 is off unless both are present; V1 is the launch path.
- **libcapnp-dev** — optional, for the Bitcoin Core mining-IPC interface (falls back to ZMQ/poll).

## Build

**Out-of-tree build** — keeps binaries under `build/` like the node and miner, and the source
tree clean:

```bash
cd src/fdcx-pool
./autogen.sh                     # autoreconf — run once in the source root
mkdir -p build && cd build
../configure
make
```

`make` is self-contained: it builds `src/fdcx-hash` (CMake → `build/fdcxhash-build/`) and the
vendored `libsecp256k1` (into `build/src/secp256k1/`) before linking, no manual step. The
configure summary prints which optional features (YASM / ZMQ / IPC / SV2) were enabled.

Binaries land in **`build/src/`**: `fdcxpool` (the pool/stratum server), `fdcxmsg` (admin socket
client), `notifier`. `make install` also drops an `fdcxproxy` symlink for proxy mode. (A plain
in-tree `./configure && make` from the source root still works but drops binaries in `src/`.)

To force-disable Stratum V2 even when its deps are present: `../configure --disable-sv2`.

## Configure + run (testnet)

From the `build/` directory:

```bash
cp ../fdcx-testnet.conf my.conf  # keep real creds OUT of git
# edit my.conf: set fdcxd rpc user/pass + your fdcxaddress (tfdcx… from `fdcx-cli -testnet getnewaddress`)
./src/fdcxpool -c my.conf
```

Config keys are FDCX-named: `fdcxd` (node RPC array), `fdcxaddress` (payout), `fdcxsig`.
Stratum listens on `13330` (testnet) / `3330` (mainnet); node RPC (`13328`/`3328`) stays
localhost. **Solo mode is the `-B` CLI flag** (not a config key). See `fdcx-testnet.conf`'s
inline notes for the full option list.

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
/home/fdcxpool/logs/             data: ckpool.log, users/, workers/, pool/, share logs  ("logdir")
/home/fdcxpool/run/              control sockets + SV2 keys  (-s; must be permanent, never /tmp)
```

```bash
sudo useradd -r -m -d /home/fdcxpool -s /usr/sbin/nologin fdcxpool
sudo -u fdcxpool cp my.conf /home/fdcxpool/fdcxpool.conf       # config with real creds
sudo -u fdcxpool mkdir -p /home/fdcxpool/logs /home/fdcxpool/run
sudo cp fdcxpool.service /etc/systemd/system/
sudo systemctl enable --now fdcxpool                          # journalctl -u fdcxpool -f
```

The unit sets `WorkingDirectory=/home/fdcxpool`, so the config's `"logdir" : "logs"` resolves
to `/home/fdcxpool/logs`, and `-s /home/fdcxpool/run/` keeps the sockets + SV2 keys permanent.
It starts after `fdcxd.service` when the node is on the same box; add `-B` to `ExecStart` for
solo mode; point `-c` at a testnet config to run testnet.

## KAT (recommended before trusting shares)

Verify the pool's PoW shim matches the node byte-for-byte (from the source root, after `make`
has produced the FDCXHash lib under `build/`):

```bash
g++ -std=c++17 -I src -I ../fdcx-hash test/kat_fdcx_pow.cpp src/fdcx_pow.cpp \
    build/fdcxhash-build/libFDCXHash.a -o kat_fdcx_pow && ./kat_fdcx_pow   # expect "ALL KAT CHECKS PASS"
```

## Rebuilding after config/build changes

Editing `configure.ac` or any `Makefile.am` needs a re-run of `./autogen.sh` then
`../configure` (from `build/`) before `make` — plain `make` won't pick up autotools changes.
