# fdcxpool

Mining pool + stratum server for **FDCX** (FearDC). A fork of
[ckpool](https://bitbucket.org/ckolivas/ckpool) (© Con Kolivas, GPL-3.0) with the share/block
PoW hash changed from double-SHA256 to **FDCXHash** (via `src/fdcx_pow.*`, linking the
`fdcx-hash` submodule, the same code as the node). **Linux only** (epoll/prctl).

> Status: mainnet since 2026-12-06 — mines FDCX blocks end-to-end over **Stratum V1**, plain and **TLS 1.3**. Under active development.

Trimmed to a lean V1-only pool, with TLS 1.3 stratum next to the plain ports: the upstream Stratum V2, Cap'n Proto mining-IPC, and the
proxy / passthrough / node / trusted-remote cluster modes have been removed. What remains is
the pool + solo (`-B`) talking to a local `fdcxd` over `getblocktemplate` RPC.

## Build & run

See **[COMPILE.md](COMPILE.md)** — dependencies, the out-of-tree build, the systemd unit, and
the KAT. In short: build under `build/`, point it at a synced `fdcxd` on localhost RPC, and run
`./src/fdcxpool -c my.conf` (stratum on `:3330` mainnet / `:13330` testnet, TLS 1.3 stratum
on `:3331` / `:13331` with `tlsurl`; IPv6 with a `[::]` entry next to `0.0.0.0` in both).

Config keys are FDCX-named: **`fdcxd`** (node RPC array), **`fdcxaddress`** (payout),
**`fdcxsig`**. Solo mode is the **`-B`** CLI flag. `fdcxpool.conf` is the mainnet example,
`fdcx-testnet.conf` the testnet one; its inline notes hold the full option list.

Miners connect with:

```bash
fdcxminer -P stratum+tls://<fdcx1 address>@<pool host>:3331
# without TLS (older miners)
fdcxminer -P stratum+tcp://<fdcx1 address>@<pool host>:3330
# testnet
fdcxminer -P stratum+tls://<tfdcx1 address>@<pool host>:13331
```

## License & provenance

GPL-3.0, inherited from ckpool. Con Kolivas's copyright and the GPL headers are **preserved
verbatim** in every source file. See:

- **[COPYING](COPYING)** — the GPL-3.0 license text.
- **[NOTICE.md](NOTICE.md)** — "based on ckpool" provenance + the FDCX modifications.
- **[AUTHORS](AUTHORS)** / **[ChangeLog](ChangeLog)** — upstream ckpool authors and history.
- **[CHANGELOG.md](CHANGELOG.md)** — this fork's own history.
- **[SECURITY.md](SECURITY.md)** — reporting security issues.
