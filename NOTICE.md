# NOTICE — fdcxpool

**fdcxpool** is a fork of **ckpool**, adapted as the mining pool + stratum server for
the FDCX (FearDC) blockchain.

## Original work
- **ckpool** — Copyright 2014–2026 Con Kolivas and contributors.
  Licensed under the GNU General Public License, version 3 (see `COPYING`).
  Upstream: https://bitbucket.org/ckolivas/ckpool

All original ckpool copyright notices and GPL headers are preserved verbatim in the
source files.

## Modifications by FearDC (FDCX), 2026 (all under GPL-3.0)
- PoW share-hash changed from double-SHA256 to **FDCXHash** (via the `fdcx_pow` shim;
  links the `fdcx-hash` submodule).
- Build/link wiring for FDCXHash.
- Product/binary rebrand **ckpool → fdcxpool** (package, binaries, filenames,
  process names); Bitcoin-named config keys and runtime log strings rebranded to FDCX.
- Trimmed to a V1-only pool: removed Stratum V2 (+ vendored libsecp256k1/libsodium),
  the Cap'n Proto mining-IPC bridge, the SHA-256 asm, and the proxy / passthrough /
  node / trusted-remote cluster modes.

## Third-party components
- **FDCXHash** (`fdcx-hash` submodule) is MPL-2.0.
