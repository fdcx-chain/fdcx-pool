# fdcx-payout — PPLNS payout for fdcxpool

`fdcxpool` finds blocks but pays the whole reward to the single config
`fdcxaddress`. `fdcx-payout.py` distributes each matured reward to the miners
who contributed, **Pay-Per-Last-N-Shares**. No database, no ckdb — one JSON
state file, stdlib Python 3, talks to `fdcxd` over localhost JSON-RPC.

## How it works

| Stage | Source |
| --- | --- |
| Find pool-mined blocks | node **wallet** coinbase txs (`listtransactions`) |
| Maturity / orphan drop | wallet confirmations (needs 101, when the wallet can spend the coinbase; negative = orphaned → pays nothing) |
| Split the reward | last-**N**-shares window from the pool **sharelog** |
| Pay | `sendmany` from the pool wallet; the transaction fee is split equally between the paid addresses |

**Window:** `N = window_multiplier × network difficulty`, summed over accepted
share `diff`. Walks sharelog height dirs newest-first until the window fills;
each address's cut = its share-diff sum ÷ window total × spendable reward.

**Payees need no registration** — the sharelog is the registry. Each miner's
stratum username (the `fdcx1…` address, `tfdcx1…` on testnet; the pool already strips `.worker`) is
the payee. Invalid usernames are validated out and the rest renormalised.

**Balances carry forward** below `min_payout`; nothing is lost to rounding
(largest-remainder split, integer fearcents).

## Requirements

The pool box's `fdcxd` must run a **loaded wallet that owns `fdcxaddress`**, so
coinbase rewards land in it and `sendmany` can spend them. Keep it a hot wallet
with a small balance; sweep the bulk to cold storage.

```bash
fdcx-cli createwallet <pool-wallet>
fdcx-cli -rpcwallet=<pool-wallet> getnewaddress   # -> put in the pool config's fdcxaddress
```

On testnet add `-testnet` to both.

The node address and the sharelog dir are read from the pool's own config
(`pool_config`). Enable share logging in that file: `"logdir"` set (default
`logs`) makes the pool write per-block `*.sharelog` files the payout reads.

The payout logs in to the node with its own login, the only one with wallet
calls; the pool's login gets the mining calls only, so nothing that reaches the
pool from miners can reach the wallet. Make the payout's login with
`share/rpcauth/rpcauth.py fdcxpayout` from fdcx-core (it prints the `rpcauth=`
line and the password once) and put into `fdcx.conf`:

```
rpcauth=fdcxpayout:<from rpcauth.py>
rpcwhitelist=fdcxpayout:listtransactions,sendmany,validateaddress,getblock,getblockheader,getblockcount,getblockchaininfo
rpcwhitelist=<pool rpcuser>:getblocktemplate,submitblock,validateaddress,getblockcount,getblockhash,getbestblockhash,preciousblock,getrawtransaction,sendrawtransaction,decoderawtransaction
rpcwhitelistdefault=0
```

`rpcwhitelistdefault=0` keeps every login without a whitelist line (the cookie
`fdcx-cli` uses) unrestricted. The password goes into `rpc_pass` below.

## Config

Copy `fdcx-payout.conf.example` → `fdcx-payout.conf` beside the pool config,
fill the `REPLACE_WITH_*` values. Keys:

| key | meaning |
| --- | --- |
| `pool_config` | path to the pool config, `fdcxpool.conf` or `fdcx-testnet.conf` (node address + sharelog dir) |
| `rpc_user` | the payout's own node login (default in the example `fdcxpayout`) |
| `rpc_pass` | its password from `rpcauth.py`; keep the file readable only by the pool user (0640) |
| `wallet` | node wallet name holding `fdcxaddress` |
| `state_file` | balances + block/payout state (JSON) |
| `window_multiplier` | N = this × network difficulty (default 2.0) |
| `min_payout` | FDCX; smaller balances carry forward (default 1.0) and are paid anyway after 7 days without a new credit |
| `operator_fee_percent` | pool fee, 0–100 (default 0) |
| `operator_fee_address` | where the fee goes (required if fee > 0) |
| `min_confirmations` | maturity gate (default and lowest 101) |
| `sharelog_keep_blocks` | prune per-block sharelog dirs older than this many blocks below the oldest block still in play (default 500; 0 = keep all). The pool never prunes them — this is the only safe pruner (it knows which blocks are done). |
| `fallback_fee_rate` | fearcents/vB, used only when the wallet has no fee estimate (a quiet chain has none); default 1.0, the wallet's lowest fee rate |
| `dry_run` | compute + log, never `sendmany` |
| `public_file` | public pool numbers for the stratum method `fdcx.stats`, the same path as the pool's `publicstats` (empty = not written) |

## Public numbers (`fdcx.stats`)

With `public_file` set, each run also writes one JSON file the pool answers over stratum, so a web
page or a miner sees what an address earns before its first payout:

- `pool`: hash rate (1 min, 1 h, 1 day), miners, rigs; `blocks` and `payouts`: the last 20.
- `miners.<address>`: hash rate and rigs (from the pool's `logs/users`), `unpaid` (owed, under
  `min_payout`), `pending` (its part of found blocks not yet spendable, worked out once a block has
  2 confirmations; the split at maturity drops invalid addresses, so it can still change), its
  last 10 payouts, and `rewards`: its part of the newest 12 pool blocks, oldest first, each
  `{height, hash, time, amount, hashrate, status}` with `hashrate` its rate of the last hour when the
  part was worked out and `status` like the block's (`pending`, `distributed`, `orphaned`; an
  orphaned one keeps the part it would have paid). Amounts in fearcents, hash rates in H/s.

Ask the pool with one line on the stratum port, no subscribe needed:

```
{"id":1,"method":"fdcx.stats","params":[]}
{"id":2,"method":"fdcx.stats","params":["<address>"]}
```

The file holds no IPs and no wallet data. An address without shares for 7 days and nothing owed is
left out; the state file drops its reward points 7 days after its newest block.

## Run

```bash
fdcx-payout.py --config <path>/fdcx-payout.conf            # one shot (cron/timer)
fdcx-payout.py --config <path>/fdcx-payout.conf --loop     # daemon, --interval N
fdcx-payout.py --config <path>/fdcx-payout.conf --dry-run  # preview payouts
```

Deploy as a systemd **timer** (one-shot every minute), as the user that runs the pool:

```ini
# /etc/systemd/system/fdcx-payout.service
[Unit]
Description=FDCX pool PPLNS payout
After=fdcxpool.service fdcxd.service

[Service]
Type=oneshot
User=<pool user>
ExecStart=/usr/bin/python3 /usr/local/bin/fdcx-payout.py --config <path>/fdcx-payout.conf

# /etc/systemd/system/fdcx-payout.timer
[Unit]
Description=Run the FDCX PPLNS payout every minute

[Timer]
OnBootSec=2min
OnUnitActiveSec=1min
Persistent=true

[Install]
WantedBy=timers.target
```

```bash
sudo systemctl daemon-reload && sudo systemctl enable --now fdcx-payout.timer
```

## Audit trail (answering "why didn't I get paid?")

Three durable records, most authoritative first:

1. **The blockchain** — every payout's `txid` is a `sendmany` whose outputs are
   exactly which address got how much, permanent and public:
   `fdcx-cli -rpcwallet=<wallet> gettransaction <txid>` or the explorer.
2. **`state_file` → `payouts[]`** — each run records
   `{time, txid, count, total_sats, amounts{address: fearcents}}` (rolling last
   200). This is the local proof of who was paid what, and when, tied to the
   txid. `blocks{}` shows each block `pending → distributed | orphaned` with its
   payee count (the newest 5000 are kept, pending ones always); `balances{}`
   shows amounts still owed but **below `min_payout`** (carried forward, not
   lost; an address owed nothing has no entry), `credited{}` the time of each
   one's last credit. An address with no new credit for 7 days is paid what it
   is owed anyway, in a transaction of its own (at most 200 addresses a run,
   oldest first, tried again an hour later if the wallet refuses), and its
   entry is gone; under 0.0001 FDCX is too small to send and is dropped with a
   journal line.
3. **journal** — `journalctl -u fdcx-payout.service` logs found/matured/orphaned
   blocks, a per-recipient line for each payout, and the txid. (Enable
   persistent journald, or rely on the state file, for long retention.)

Common "no payment" reasons, all checkable: the miner's balance is still under
`min_payout` (see `balances`); their block was **orphaned** (paid nothing by
design); or they submitted no accepted shares inside the last-N window (check
the pool sharelog — it has each share's `username`, `diff`, `result`).

**IP addresses are not in the payout records** (payouts are per mining-address,
and one address spans many workers/IPs — and logging user IPs is a privacy
issue). If ever needed for abuse investigation, the pool's own sharelog already
carries the client IP per share (`address` field).
