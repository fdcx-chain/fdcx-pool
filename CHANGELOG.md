# Changelog

Notable changes in **fdcxpool** relative to upstream **ckpool** (© Con Kolivas, GPL-3.0).
Upstream ckpool's own history is preserved verbatim in [ChangeLog](ChangeLog); this file
records only what the FDCX fork adds, changes, and removes.

## [1.1.1] - 2026-12-17

### Changed
- Workernames: at most 128 bytes without control characters, at most 1000 rig names per address
- Users and rig names without a connection and without shares are freed from memory
- Shares over the rate of a miner are answered before the share queue, stale shares count in a run of bad shares
- `dropidle` 3600 in the example configs
- Payout: wallet transactions are read page by page back to the last run
- Stratum on IPv6: a `[::]` entry in `serverurl` and `tlsurl` takes IPv6 miners only, next to `0.0.0.0` for IPv4

## [1.1.0] - 2026-12-15

### Added
- **TLS 1.3 stratum:** `tlsurl` listens for miners with `stratum+tls://` (3331 mainnet, 13331
  testnet) next to the plain `serverurl` ports, with the PEM files `tlscert` and `tlskey`. A
  renewed certificate is loaded for new miners within a minute, no restart. Needs OpenSSL
  (`libssl-dev`) to build.

## [1.0.0] - 2026-12-11

FDCX is a Bitcoin-fork PoW coin, so ckpool's block/coinbase/merkle/stratum/GBT
machinery already fits — the only consensus change is the PoW hash. Most of what follows is
rebrand, build wiring, and trimming ckpool down to a lean, single-purpose pool; the one net-new
piece is a lightweight **PPLNS payout layer** (ckpool's `ckdb` accounting daemon was never ported).

### Changed
- **PoW hash: double-SHA256 → FDCXHash.** The block-header/share hash now uses FDCXHash (the
  node's ASIC-resistant PoW) via a C shim `src/fdcx_pow.{c,h}` that links the
  `fdcx-hash` submodule, the same code as the node — a single source of truth, no vendored copy. `gen_hash` (merkle roots,
  coinbase txids) stays SHA-256d, as in any Bitcoin fork.
- **Rebrand ckpool → fdcxpool** throughout: package, binaries (`fdcxpool`/`fdcxmsg`/`notifier`),
  filenames (`ckpool.c/h`→`fdcxpool.c/h`, `libckpool`→`libfdcxpool`, `ckpmsg.c`→`fdcxmsg.c`,
  `bitcoin.c/h`→`fdcx_node.c/h`), the `ckpool_t`→`fdcxpool_t` type, process names, config keys
  (`btcd`→`fdcxd`, `btcaddress`→`fdcxaddress`, `btcsig`→`fdcxsig`), and runtime log strings
  (`bitcoind`→`fdcxd`, `Bitcoin address`→`FDCX address`). The internal `ck*` utility API
  (`ckalloc`/`ckmsgq`/`cksem`/`cklock`/…) is kept as-is — it is just libfdcxpool's plumbing.
- **On-chain coinbase tag:** the coinbase scriptSig marker `ckpool` → `fdcxpool`.
- **Coinbase height is BIP34-encoded on every network** (`OP_1`…`OP_16` for heights 1-16), not
  only on regtest: FDCX activates BIP34 from block 1, so the generic number encoding would make
  blocks 1-16 invalid (`bad-cb-height`).
- **Live status line only on a terminal:** the once-a-second `H/s … SPS … users` line (rewritten
  with `\r`, no newline) is skipped when stdout is not a tty, so under systemd the journal no
  longer fills with 48K "blob data" entries. `-q` still turns it off on a terminal too.
- **Build system: autotools → CMake**, out-of-tree under `build/`, matching the node and miner
  (`cmake -B build && cmake --build build`). `config.h` is generated from `config.h.in` and
  probes only the feature headers the sources actually test.
- **Smaller share log:** lines leave out the constant `createby`, `createcode`, `createinet` and the duplicate `errn`; the payout window adds each share once.

### Added
- **FDCXHash PoW shim** `src/fdcx_pow.{c,h}` and a byte-order **known-answer test**
  (`test/kat_fdcx_pow.cpp`, run via `ctest`) proving the pool hashes shares byte-for-byte
  identically to the node.
- **`NOTICE.md`** (based-on-ckpool provenance + FDCX modifications) and **`SECURITY.md`**.
- **Runs as a service** under its own user (see `COMPILE.md`), sockets + `main.pid` off the ckpool
  `/tmp` default via `-s`, replacing the removed Bitcoin-Core-specific installer scripts.
- **`logshares` now reads from the config file** (`"logshares" : true`), not just the `-L` CLI flag
  — it was CLI-only, so setting it in the conf did nothing; the template now ships it `true` (PPLNS
  requires the sharelogs it produces).
- **Live earnings estimate pushed to miners** (opt-in config `"sendestimate"`, default off). The
  `statsupdate` loop sends each authorised address-user a Stratum `client.show_message` — "you:
  <hashrate> (~N% of pool) | est ~X FDCX/block | paid after 101 confs" — computed as `(user dsps60 / pool dsps60)
  × coinbasevalue`. Also whitelisted the `fdcxminer` user-agent for `client->messages` (previously
  only `gminer`), so our miner receives this *and* the existing block-solve broadcasts. (Displayed by
  `fdcxminer`'s new `client.show_message` handler.)
- **PPLNS payout layer** — `payout/fdcx-payout.py` (stdlib Python 3, no ckdb/Postgres),
  `payout/fdcx-payout.conf.example`, `payout/README.md`. ckpool's `ckdb` accounting daemon was
  never ported, so pool mode paid every block reward to the single config `fdcxaddress` and
  miners got nothing; this script distributes matured rewards **Pay-Per-Last-N-Shares**. It reads
  found blocks (reward, confirmations, orphan detection) from the node **wallet**, splits each
  reward over the last-**N**-shares window read from the pool **sharelog** (`N = window_multiplier
  × network diff`; weight = accepted-share `diff`; payee = the sharelog `username`, i.e. the
  miner's address), and pays via `sendmany` once the coinbase reaches **101 confirmations**
  (`min_confirmations`, never below 101, when the wallet can spend a coinbase; orphans pay nothing). Integer-fearcent largest-remainder split (sums exact), min-payout
  carry-forward, configurable operator fee, one-file atomic JSON state, and per-payout audit
  records (`payouts[].amounts`). Node address + sharelog dir are read from the pool's own
  config; the payout logs in with its own node login (`rpc_user`, `rpc_pass`), so the pool's
  login needs only the mining calls (whitelist in `payout/README.md`). Driven by a 1-minute systemd timer (`fdcx-payout.service`/`.timer`). Also
  prunes old per-block sharelog dirs (`sharelog_keep_blocks`, status-gated so nothing still owed
  loses its input) — the pool never prunes them, so the payout is the only safe cleaner.
- **Public pool numbers, stratum method `fdcx.stats`:** the payout writes `public_file` each run
  (pool hash rate, recent blocks and payouts, and per address: hash rate, rigs, unpaid, and
  "pending" = its part of found blocks not yet spendable, final from 2 confirmations). The pool
  answers `fdcx.stats` from it (config `publicstats`): `[]` gives the pool part, `["<address>"]`
  that address. No subscribe needed, one ask a second per connection, no IPs in the file.
- **Reward points per address:** `fdcx.stats ["<address>"]` also gives `rewards`, the address's part of
  the newest 12 pool blocks with its hash rate of the last hour at that time, for a graph.
- **Nothing grows forever:** an address without a share for 7 days and no connection loses its
  `logs/users` file (no more writes every minute, not loaded at the next start, back with its next
  share); the payout keeps the newest 5000 found blocks (pending ones always) and no entry for an
  address owed nothing. A balance under the lowest payout with no new credit for 7 days is paid
  anyway and its entry removed. Reward points of an address go 7 days after its newest block.
- **`fulldataset` config** (default off): the hash dataset (4.83 GB RAM) is built at start at the lowest CPU priority, then shares are checked with it for a small part of the CPU.

### Removed
- **Stratum V2** — all `sv2_*` sources, the vendored `src/secp256k1` and libsodium deps, and
  the runtime SV2 scaffolding. FDCX launches Stratum V1 only.
- **Cap'n Proto mining-IPC** (`ipc/mining/`) and the `libcapnp` dependency. The pool drives
  templates from `fdcxd` over `getblocktemplate` RPC (+ optional ZMQ block-notify).
- **Optimized SHA-256 assembly** (Intel yasm + x86/ARM SHA-NI). Kept the portable C `sha2.c`;
  here SHA-256 only builds merkle/coinbase, so the asm speedup was moot.
- **All non-pool operating modes** — proxy, passthrough, node, redirector, and trusted-remote
  clustering: the `proxy_t`/subproxy subsystem, subclient handling, the node/remote instance
  lists, the mode flags and their admin commands, and the associated config keys. What remains
  is the **pool + solo (`-B`)** talking to a local `fdcxd`. (Independent operators wanting proxy
  or multi-node setups can run upstream ckpool or their own pool.)
- **Installer scripts** (`install-ckpool-solo.sh` / `install-ckproxy.sh`) — Bitcoin-Core
  specific; superseded by CMake build + the systemd unit.
- **Dead ckdb message-type enum** (`ID_AUTH`…`ID_HEARTBEAT` in `stratifier.c`) — leftover defines
  from ckpool's ckdb socket protocol, which was never ported. The pool writes accounting events to
  the on-disk `.sharelog` instead (consumed by the PPLNS payout script); nothing referenced the
  enum.
- **Bitcoin donation addresses** (ckpool developers' mainnet, testnet and regtest) and the network guess
  that came with them. The pool's built-in defaults are FDCX mainnet: node RPC `localhost:3328`, stratum
  `0.0.0.0:3330`; `fdcxaddress` is required in solo mode too, and log lines name addresses with FDCX
  prefixes (`fdcx`/`tfdcx`/`rfdcx`).
- **Stale upstream docs** describing removed features (`README-CKPOOL*.md`, `README-CKPROXY.md`,
  `README-SOLOMINING.md`); consolidated into `README.md` + `COMPILE.md`. `COPYING`, `AUTHORS`,
  and the upstream `ChangeLog` are kept as provenance.

### Fixed
- **Payout never pays twice:** each payout is written to the state file before `sendmany` and found again by its comment after a timeout or crash.
- **Payout orphans:** a block counts as orphaned only when the node reports it off the main chain, a node that does not answer leaves it pending.
- **Payout addresses:** upper and lower case of one bech32 address are one balance.
- **Found block id:** the block hash in pool logs and the payout state is the real block id.
- **Share floods:** each share costs a FDCXHash, so repeats and wrong ntime are refused before hashing, more than 10 shares a second from one client are dropped unhashed ("Too many shares"), and 20 bad shares in a row disconnect at once instead of after 2-3 minutes.
- **Share log:** every share is appended to its job's `.sharelog`, so the PPLNS window holds all shares; each write replaced the file before, leaving one share per job.
- **Fractional difficulty:** share and network difficulty go below 1 like the chain (floor 1/256), so no block solving hash is lost; `mindiff`, `startdiff`, `highdiff` and `maxdiff` take fractions. The pool-wide accepted, rejected and best share counters are fractions too, so the pool hash rate and the miners' earnings estimate work below difficulty 1.

### Preserved
- Every `Copyright … Con Kolivas` line and GPL header stays verbatim; the rebrand is
  product/binary only. Attribution and license are unchanged (GPL-3.0).
