# fdcxpool

Mining pool + stratum server for **FDCX** (FearDC). A fork of
[ckpool](https://bitbucket.org/ckolivas/ckpool) with the share/block PoW hash changed from
double-SHA256 to **FDCXHash** (via `src/fdcx_pow.*`, linking `src/fdcx-hash`). Linux only.

> Status: testnet — mines FDCX blocks end-to-end (Stratum V1). Under active development.

## Build

See **[COMPILE.md](COMPILE.md)** for dependencies and steps. In short:

```bash
./autogen.sh && ./configure && make      # binary: src/fdcxpool
```

`make` builds FDCXHash (via CMake) and the vendored libsecp256k1 automatically.

## Run

Needs a synced `fdcxd` on localhost RPC. Copy the config, fill in creds/payout, run:

```bash
cp fdcx-testnet.conf my.conf        # keep real creds OUT of git
./src/fdcxpool -c my.conf           # stratum on :13330 (testnet)
```

FDCX-renamed config keys: **`fdcxd`** (node RPC array), **`fdcxaddress`** (payout),
**`fdcxsig`**. Solo mode is the **`-B`** CLI flag. See `fdcx-testnet.conf`'s inline notes for
the full option list, and **[README-CKPOOL.md](README-CKPOOL.md)** for the upstream ckpool
reference (modes, proxy/passthrough, Stratum V2 — note it uses the original `ckpool`/`btcd`
names).

Miners connect with:

```bash
fdcxminer -P stratum+tcp://<tfdcx address>@<pool host>:13330
```

## License & provenance

GPL-3.0, inherited from ckpool — see [COPYING](COPYING) and **[NOTICE.md](NOTICE.md)** for the
fork's copyright and change notice (Con Kolivas's copyright is preserved). Upstream docs are
kept as `README-CKPOOL*.md`, `README-CKPROXY.md`, `README-SECURITY.md`, `README-SOLOMINING.md`,
and the upstream changelog as `ChangeLog`; the fork's own history is in
[CHANGELOG.md](CHANGELOG.md).
