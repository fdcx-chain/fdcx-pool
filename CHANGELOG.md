# Changelog

Notable changes in **fdcxpool** relative to upstream **ckpool** (© Con Kolivas, GPL-3.0).
Upstream ckpool's own history is preserved verbatim in [ChangeLog](ChangeLog); this file
records only what the FDCX fork adds, changes, and removes.

## [Unreleased]

Pre-release. FDCX is a Bitcoin-fork PoW coin, so ckpool's block/coinbase/merkle/stratum/GBT
machinery already fits — the only consensus change is the PoW hash. Everything else here is
rebrand, build wiring, and trimming ckpool down to a lean, single-purpose pool.

### Changed
- **PoW hash: double-SHA256 → FDCXHash.** The block-header/share hash now uses FDCXHash (the
  node's ASIC-resistant PoW) via a C shim `src/fdcx_pow.{c,h}` that links the node's
  `src/fdcx-hash` — a single source of truth, no vendored copy. `gen_hash` (merkle roots,
  coinbase txids) stays SHA-256d, as in any Bitcoin fork.
- **Rebrand ckpool → fdcxpool** throughout: package, binaries (`fdcxpool`/`fdcxmsg`/`notifier`),
  filenames (`ckpool.c/h`→`fdcxpool.c/h`, `libckpool`→`libfdcxpool`, `ckpmsg.c`→`fdcxmsg.c`,
  `bitcoin.c/h`→`fdcx_node.c/h`), the `ckpool_t`→`fdcxpool_t` type, process names, config keys
  (`btcd`→`fdcxd`, `btcaddress`→`fdcxaddress`, `btcsig`→`fdcxsig`), and runtime log strings
  (`bitcoind`→`fdcxd`, `Bitcoin address`→`FDCX address`). The internal `ck*` utility API
  (`ckalloc`/`ckmsgq`/`cksem`/`cklock`/…) is kept as-is — it is just libfdcxpool's plumbing.
- **On-chain coinbase tag:** the coinbase scriptSig marker `ckpool` → `fdcxpool`.
- **Build system: autotools → CMake**, out-of-tree under `build/`, matching the node and miner
  (`cmake -B build && cmake --build build`). `config.h` is generated from `config.h.in` and
  probes only the feature headers the sources actually test.

### Added
- **FDCXHash PoW shim** `src/fdcx_pow.{c,h}` and a byte-order **known-answer test**
  (`test/kat_fdcx_pow.cpp`, run via `ctest`) proving the pool hashes shares byte-for-byte
  identically to the node.
- **`NOTICE.md`** (based-on-ckpool provenance + FDCX modifications) and **`SECURITY.md`**.
- **`fdcxpool.service`** sample systemd unit (dedicated `fdcxpool` user + home dir; nothing in
  `/etc`), replacing the removed Bitcoin-Core-specific installer scripts.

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
- **Stale upstream docs** describing removed features (`README-CKPOOL*.md`, `README-CKPROXY.md`,
  `README-SOLOMINING.md`); consolidated into `README.md` + `COMPILE.md`. `COPYING`, `AUTHORS`,
  and the upstream `ChangeLog` are kept as provenance.

### Preserved
- Every `Copyright … Con Kolivas` line and GPL header stays verbatim; the rebrand is
  product/binary only. Attribution and license are unchanged (GPL-3.0).
