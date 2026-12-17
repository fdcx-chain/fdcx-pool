#!/usr/bin/env python3
"""fdcx-payout — PPLNS payout layer for fdcxpool.

fdcxpool validates shares and finds blocks but pays every reward to the single
config `fdcxaddress`. This script distributes those rewards to the miners who
actually contributed, Pay-Per-Last-N-Shares:

  1. Find blocks the pool mined      -> node wallet coinbase transactions
  2. Wait until spendable (101 confs) -> orphaned blocks pay nothing
  3. Split the matured reward        -> last-N-shares window from the sharelog
  4. Pay out                         -> sendmany from the pool wallet

No database server, no ckdb. State is one JSON file. Talks to fdcxd over
localhost JSON-RPC with its own login (the pool's login has no wallet calls) and
reads the pool's own sharelog. Stdlib only; runs under python3 on the pool box.

Usage:
  fdcx-payout.py --config <path>/fdcx-payout.conf          # one shot
  fdcx-payout.py --config <path>/fdcx-payout.conf --loop   # daemon
  fdcx-payout.py --config <path>/fdcx-payout.conf --dry-run  # no sendmany
"""

import argparse
import base64
import glob
import json
import os
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid

COIN = 100_000_000          # fearcents per FDCX (COIN in src/consensus/amount.h)
MATURITY = 100              # COINBASE_MATURITY (src/consensus/consensus.h)
SPENDABLE = MATURITY + 1    # confirmations before the wallet spends a coinbase (wallet blocks-to-maturity)
PAYOUT_HISTORY_KEEP = 200   # rolling cap on the payouts[] log in the state file
WALLET_TX_LOOK = 1000       # wallet transactions per listtransactions page
# pages are read back to this long before the time asked for: a wallet entry's time is the time
# it was seen or its block's time, so its order and its time can differ a little
WALLET_TX_MARGIN = 7200
# found blocks kept in the state file (pending ones always stay). A removed block must never
# come back through discover_blocks as new, or it would be paid twice: its height is at or under
# "pruned_height", which discover_blocks skips.
BLOCKS_KEEP = 5000
# a balance under min_payout with no new credit for this long is paid anyway, then its entry is gone
IDLE_PAY_SECS = 7 * 86400
# an idle balance under this is too small to send (output dust plus its part of the fee): dropped
# with a log line, the coins stay in the pool wallet
IDLE_PAY_FLOOR = 10_000
# idle addresses paid per run, oldest first, so many small addresses never make one huge transaction
IDLE_PAY_BATCH = 200
# seconds before an idle payout the wallet refused is tried again
IDLE_PAY_RETRY = 3600
# reward points per address (its part of the newest pool blocks), for the graph of its page
REWARDS_KEEP = 12


# --------------------------------------------------------------------------- #
# config
# --------------------------------------------------------------------------- #

def load_json_lenient(path):
    """Parse a JSON file that may carry trailing notes after the top-level
    object (fdcxpool's own .conf files do this)."""
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        depth = 0
        for i, ch in enumerate(text):
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return json.loads(text[: i + 1])
        raise


class Config:
    """Payout config, with the node address + sharelog dir pulled from the pool's
    own config (fdcxpool.conf / fdcx-testnet.conf); the node login is the payout's own."""

    def __init__(self, path):
        cfg = load_json_lenient(path)
        pool_cfg_path = cfg["pool_config"]
        pool = load_json_lenient(pool_cfg_path)
        node = pool["fdcxd"][0]

        self.rpc_url = "http://" + node["url"]        # e.g. 127.0.0.1:13328
        # own node login with the wallet calls (rpcauth + rpcwhitelist in fdcx.conf, see README)
        self.rpc_user = cfg.get("rpc_user", "")
        self.rpc_pass = cfg.get("rpc_pass", "")
        if not self.rpc_user or not self.rpc_pass or self.rpc_pass.startswith("REPLACE_WITH"):
            raise ValueError("rpc_user and rpc_pass (the payout's own node login) must be set")
        self.wallet = cfg["wallet"]                   # node wallet holding fdcxaddress

        # sharelog base: pool "logdir" is relative to the pool config's dir
        logdir = pool.get("logdir", "logs")
        if not os.path.isabs(logdir):
            logdir = os.path.join(os.path.dirname(os.path.abspath(pool_cfg_path)), logdir)
        self.sharelog_dir = logdir

        self.state_file = cfg["state_file"]
        self.window_multiplier = float(cfg.get("window_multiplier", 2.0))
        self.min_payout = int(round(float(cfg.get("min_payout", 1.0)) * COIN))
        self.fee_percent = float(cfg.get("operator_fee_percent", 0.0))
        self.fee_address = cfg.get("operator_fee_address", "").strip()
        # Never below SPENDABLE: the wallet spends a coinbase from 101 confs, so a lower value
        # can't pay anyway — clamp up to the floor.
        self.min_conf = max(int(cfg.get("min_confirmations", SPENDABLE)), SPENDABLE)
        self.dry_run = bool(cfg.get("dry_run", False))
        # Delete per-block sharelog dirs older than this many blocks below the oldest block
        # still needed (the pool never prunes them; they grow ~1 dir/block forever). 0 = keep all.
        # Must comfortably exceed maturity + the PPLNS window's block span; 500 is very safe.
        self.sharelog_keep_blocks = int(cfg.get("sharelog_keep_blocks", 500))
        # fearcents/vB, used only when the wallet has no fee estimate (a quiet chain has none);
        # 1 is the wallet's lowest fee rate (DEFAULT_TRANSACTION_MINFEE)
        self.fallback_fee_rate = float(cfg.get("fallback_fee_rate", 1.0))
        # public pool numbers for the pool's stratum method fdcx.stats (the pool's "publicstats");
        # empty = not written
        self.public_file = cfg.get("public_file", "").strip()

        if self.fallback_fee_rate <= 0:
            raise ValueError("fallback_fee_rate must be > 0")
        if self.fee_percent < 0 or self.fee_percent >= 100:
            raise ValueError("operator_fee_percent must be in [0, 100)")
        if self.fee_percent > 0 and not self.fee_address:
            raise ValueError("operator_fee_percent > 0 requires operator_fee_address")


# --------------------------------------------------------------------------- #
# JSON-RPC
# --------------------------------------------------------------------------- #

class RPC:
    def __init__(self, cfg):
        self.base = cfg.rpc_url
        self.wallet = cfg.wallet
        token = base64.b64encode(f"{cfg.rpc_user}:{cfg.rpc_pass}".encode()).decode()
        self.auth = "Basic " + token
        self._id = 0

    def call(self, method, params=None, wallet=False):
        self._id += 1
        url = self.base + (f"/wallet/{self.wallet}" if wallet else "")
        body = json.dumps({"jsonrpc": "1.0", "id": self._id,
                           "method": method, "params": params or []}).encode()
        req = urllib.request.Request(url, data=body, headers={
            "Authorization": self.auth, "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                out = json.loads(resp.read().decode())
        except urllib.error.HTTPError as e:
            detail = e.read().decode(errors="replace")
            try:
                detail = json.loads(detail)["error"]["message"]
            except Exception:
                pass
            raise RuntimeError(f"RPC {method} failed: {detail}") from e
        if out.get("error"):
            raise RuntimeError(f"RPC {method} error: {out['error']}")
        return out["result"]


# --------------------------------------------------------------------------- #
# state
# --------------------------------------------------------------------------- #

def normalize_address(addr):
    """One spelling per address: bech32 is case-insensitive (FDCX1... == fdcx1...), base58 is not.
    Two spellings of one address in one sendmany fail it ("duplicated address") for everyone."""
    a = addr.strip()
    if a.lower().startswith(("fdcx1", "tfdcx1", "rfdcx1")):
        a = a.lower()
    return a


def load_state(path):
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as f:
            state = json.load(f)
    else:
        state = {
            "blocks": {},      # blockhash -> {height, reward_sats, status, ...}
            "balances": {},    # address   -> owed fearcents (below-threshold carry)
            "payouts": [],     # rolling log of sendmany results
        }
    state.setdefault("inflight", None)   # payout written before sendmany, cleared once its result is known
    state.setdefault("credited", {})     # address -> time of its last credit, kept only while it is owed
    state.setdefault("rewards", {})      # address -> its part of the newest REWARDS_KEEP pool blocks, oldest first
    merged = {}
    for a, s in state["balances"].items():          # older files can hold two spellings of one address
        n = normalize_address(a)
        merged[n] = merged.get(n, 0) + s
    # an address owed nothing has no entry, so paid miners do not stay in the file forever
    state["balances"] = {a: s for a, s in merged.items() if s != 0}
    credited = {}
    for a, t in state["credited"].items():
        n = normalize_address(a)
        credited[n] = max(credited.get(n, 0), t)
    state["credited"] = {a: t for a, t in credited.items() if a in state["balances"]}
    return state


def fill_credited(cfg, state):
    """A balance without a credit time (state file written before credit times existed) starts from
    the address's last share in the pool's logs/users file; no file (the pool deletes it after 7 days
    without a share) or an unreadable one counts as idle."""
    for a in state["balances"]:
        if a in state["credited"]:
            continue
        t = 0
        try:
            with open(os.path.join(cfg.sharelog_dir, "users", a), "r", encoding="utf-8") as f:
                t = int(json.load(f).get("lastshare", 0))
        except (OSError, ValueError, TypeError, AttributeError):
            pass
        state["credited"][a] = t


def prune_blocks(state):
    """Keep the newest BLOCKS_KEEP found blocks; pending blocks are never removed (still owed)."""
    blocks = state["blocks"]
    if len(blocks) <= BLOCKS_KEEP:
        return
    newest = sorted(blocks, key=lambda bh: blocks[bh]["height"], reverse=True)
    removed = 0
    for bh in newest[BLOCKS_KEEP:]:
        if blocks[bh].get("status") != "pending":
            state["pruned_height"] = max(state.get("pruned_height", 0), blocks[bh]["height"])
            del blocks[bh]
            removed += 1
    if removed:
        log(f"state: removed {removed} old finished blocks, {len(blocks)} kept")


def prune_rewards(state):
    """Reward points of an address whose newest block is older than PUBLIC_IDLE go, as the public
    file leaves such an address out."""
    cut = time.time() - PUBLIC_IDLE
    state["rewards"] = {a: pts for a, pts in state["rewards"].items()
                        if pts and max(p["time"] for p in pts) >= cut}


def save_state(path, state):
    """Atomic write so a crash mid-write never corrupts balances."""
    state["payouts"] = state["payouts"][-PAYOUT_HISTORY_KEEP:]
    prune_blocks(state)
    prune_rewards(state)
    d = os.path.dirname(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".payout-", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(state, f, indent=1, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


# --------------------------------------------------------------------------- #
# sharelog -> PPLNS window
# --------------------------------------------------------------------------- #

def read_accepted_shares(height_dir):
    """Yield (createdate_sec, username, diff) for accepted shares under one
    block-height directory. Each *.sharelog is one JSON object per line."""
    for fname in glob.glob(os.path.join(height_dir, "*.sharelog")):
        try:
            with open(fname, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        rec = json.loads(line)
                    except json.JSONDecodeError:
                        continue
                    if not rec.get("result"):          # accepted shares only
                        continue
                    user = rec.get("username")
                    diff = rec.get("diff")
                    if not user or not diff or diff <= 0:
                        continue
                    user = normalize_address(user)
                    cd = rec.get("createdate", "0")     # "sec,nsec"
                    try:
                        sec = float(cd.split(",")[0])
                    except (ValueError, AttributeError):
                        sec = 0.0
                    yield (sec, user, float(diff))
        except OSError:
            continue


def pplns_window(sharelog_dir, block_height, target_diff):
    """Walk sharelog height dirs down from block_height, newest shares first,
    accumulating share difficulty until the window sum reaches target_diff.
    Returns {address: accumulated_diff}, total_diff."""
    shares = []
    gathered = 0.0
    height = block_height
    # keep descending until the window is full or we run out of history; the
    # `- MATURITY` floor stops a runaway walk if the window can't be filled.
    floor = max(0, block_height - 10000)
    while height >= floor:
        d = os.path.join(sharelog_dir, "%08x" % height)
        if os.path.isdir(d):
            start = len(shares)
            shares.extend(read_accepted_shares(d))
            gathered += sum(s[2] for s in shares[start:])
        height -= 1
        # cheap early-out: enough raw shares gathered to very likely cover N
        if gathered >= target_diff and height < block_height - 1:
            break

    shares.sort(key=lambda s: s[0], reverse=True)      # newest first
    per_addr = {}
    total = 0.0
    for _sec, user, diff in shares:
        per_addr[user] = per_addr.get(user, 0.0) + diff
        total += diff
        if total >= target_diff:
            break
    return per_addr, total


def distribute(reward_sats, fee_percent, per_addr, total_diff):
    """Split reward across addresses by share weight, integer fearcents,
    largest-remainder rounding so the parts sum exactly to the spendable
    reward. Returns (credits{addr:sats}, fee_sats)."""
    fee_sats = int(reward_sats * fee_percent / 100.0)
    spendable = reward_sats - fee_sats
    if total_diff <= 0 or not per_addr:
        return {}, 0                                   # nobody to pay -> no split

    exact = {a: spendable * (d / total_diff) for a, d in per_addr.items()}
    floors = {a: int(v) for a, v in exact.items()}
    remainder = spendable - sum(floors.values())
    # hand the leftover fearcents to the largest fractional parts
    order = sorted(exact, key=lambda a: exact[a] - floors[a], reverse=True)
    for a in order[:remainder]:
        floors[a] += 1
    credits = {a: s for a, s in floors.items() if s > 0}
    return credits, fee_sats


# --------------------------------------------------------------------------- #
# pipeline
# --------------------------------------------------------------------------- #

def sats_to_str(sats):
    return f"{sats // COIN}.{sats % COIN:08d}"


def log(msg):
    print(f"[{time.strftime('%Y-%m-%d %H:%M:%S')}] {msg}", flush=True)


def wallet_txs(rpc, since):
    """Wallet transactions, newest first page by page, until a page reaches WALLET_TX_MARGIN before
    since (Unix time), so any number of newer transactions never hides an older one. since None:
    the newest page only."""
    txs = []
    skip = 0
    while True:
        page = rpc.call("listtransactions", ["*", WALLET_TX_LOOK, skip, True], wallet=True)
        txs.extend(page)
        if since is None or len(page) < WALLET_TX_LOOK:
            return txs
        if min(t.get("time", 0) for t in page) < since - WALLET_TX_MARGIN:
            return txs
        skip += WALLET_TX_LOOK


def discover_blocks(rpc, state):
    """Record every coinbase reward the pool wallet has mined. Confirmations
    and orphan status are refreshed on each run from the wallet itself."""
    started = int(time.time())
    txs = wallet_txs(rpc, state.get("scan_time"))
    for tx in txs:
        if tx.get("category") not in ("immature", "generate", "orphan"):
            continue
        if not tx.get("generated"):
            continue
        bh = tx.get("blockhash")
        if not bh:
            continue
        blk = state["blocks"].get(bh)
        height = tx.get("blockheight")
        if height is None:
            height = rpc.call("getblock", [bh])["height"]
        reward_sats = int(round(tx["amount"] * COIN))
        if blk is None and height <= state.get("pruned_height", 0):
            continue                          # finished and removed from the state file
        if blk is None:
            state["blocks"][bh] = {
                "height": height,
                "reward_sats": reward_sats,
                "blocktime": tx.get("blocktime", 0),
                "status": "pending",          # pending -> distributed | orphaned
            }
            log(f"found block {height} reward {sats_to_str(reward_sats)} "
                f"({tx.get('confirmations', 0)} conf)")
    # note: saved with the blocks found, the next run reads back to here
    state["scan_time"] = started


def mature_blocks(rpc, cfg, state):
    """For each pending block, orphan-drop or (at maturity) run PPLNS."""
    for bh, blk in state["blocks"].items():
        if blk["status"] != "pending":
            continue
        # note: the node answers -1 for a block off the main chain (orphaned, its coinbase is gone);
        # an RPC failure (node restarting, timeout) is no answer: the block stays pending for the next run
        try:
            conf = rpc.call("getblockheader", [bh])["confirmations"]
        except Exception as e:
            log(f"block {blk['height']}: no answer from the node, checked again next run ({e})")
            continue
        if conf < 0:
            blk["status"] = "orphaned"
            blk.pop("preview", None)
            settle_reward_points(state, bh, blk, None)
            log(f"block {blk['height']} orphaned -> paying nothing")
            continue
        if conf < cfg.min_conf:
            preview_block(rpc, cfg, state, bh, blk, conf)
            continue

        difficulty = rpc.call("getblock", [bh])["difficulty"]
        target = difficulty * cfg.window_multiplier
        per_addr, total = pplns_window(cfg.sharelog_dir, blk["height"], target)

        # keep only payable (valid) addresses, then renormalise over them; a failed check is no answer,
        # the whole block waits for the next run instead of giving that miner's part to the others
        valid = {}
        try:
            for addr, d in per_addr.items():
                if rpc.call("validateaddress", [addr]).get("isvalid"):
                    valid[addr] = d
        except Exception as e:
            log(f"block {blk['height']}: address check failed, split again next run ({e})")
            continue
        vtotal = sum(valid.values())
        credits, fee_sats = distribute(blk["reward_sats"], cfg.fee_percent, valid, vtotal)

        now = int(time.time())
        for addr, sats in credits.items():
            state["balances"][addr] = state["balances"].get(addr, 0) + sats
            state["credited"][addr] = now
        if fee_sats > 0 and cfg.fee_address:
            state["balances"][cfg.fee_address] = \
                state["balances"].get(cfg.fee_address, 0) + fee_sats
            state["credited"][cfg.fee_address] = now

        blk["status"] = "distributed"
        blk.pop("preview", None)
        blk["window_total_diff"] = total
        blk["payees"] = len(credits)
        add_reward_points(cfg, state, bh, blk, credits)
        settle_reward_points(state, bh, blk, credits)
        log(f"block {blk['height']} matured: split {sats_to_str(blk['reward_sats'])} "
            f"across {len(credits)} miners (window diff {total:.0f}/{target:.0f}, "
            f"fee {sats_to_str(fee_sats)})")


def preview_block(rpc, cfg, state, bh, blk, conf):
    """Each miner's part of a block that is not spendable yet, shown as "pending" in the public
    file. The window holds only shares before the block, so it is final once one more block is
    on top (2 confs); worked out once then. The real split at maturity also drops invalid
    addresses, so a part can still change there."""
    if "preview" in blk:
        add_reward_points(cfg, state, bh, blk, blk["preview"])   # note: a split made before points existed
        return
    if conf < 2:
        return
    try:
        difficulty = rpc.call("getblock", [bh])["difficulty"]
    except Exception as e:
        log(f"block {blk['height']}: no pending split this run ({e})")
        return
    per_addr, total = pplns_window(cfg.sharelog_dir, blk["height"], difficulty * cfg.window_multiplier)
    credits, _fee = distribute(blk["reward_sats"], cfg.fee_percent, per_addr, total)
    blk["preview"] = credits
    add_reward_points(cfg, state, bh, blk, credits)


def user_hashrate(cfg, addr):
    """An address's hash rate of the last hour from the pool's logs/users file, 0 when there is none."""
    if not addr or os.path.basename(addr) != addr or addr.startswith("."):
        return 0.0
    try:
        with open(os.path.join(cfg.sharelog_dir, "users", addr), "r", encoding="utf-8") as f:
            return parse_hashrate(json.load(f).get("hashrate1hr", 0))
    except (OSError, ValueError, AttributeError):
        return 0.0


def add_reward_points(cfg, state, bh, blk, credits):
    """Each address's part of one pool block as a point of its graph, with its hash rate of the last
    hour at that time; once per block (2 confs, or at maturity when the run missed that), the newest
    REWARDS_KEEP blocks of an address stay."""
    if blk.get("points"):
        return
    blk["points"] = True
    for addr, sats in credits.items():
        pts = state["rewards"].setdefault(addr, [])
        pts.append({"height": blk["height"], "hash": bh, "time": blk.get("blocktime", 0), "amount": sats,
                    "hashrate": user_hashrate(cfg, addr), "status": "pending"})
        pts.sort(key=lambda p: p["height"])
        del pts[:-REWARDS_KEEP]


def settle_reward_points(state, bh, blk, credits):
    """Points of a block take its end: the split at maturity (which leaves invalid addresses out),
    or orphaned, keeping the part it would have paid."""
    for addr, pts in state["rewards"].items():
        for p in pts:
            if p["hash"] == bh:
                p["status"] = blk["status"]
                if credits is not None:
                    p["amount"] = credits.get(addr, 0)


def parse_hashrate(s):
    """fdcxpool writes hash rates as text with a unit letter ("22.1M"); H/s as a number, 0 if unreadable."""
    mult = {"K": 1e3, "M": 1e6, "G": 1e9, "T": 1e12, "P": 1e15, "E": 1e18}
    s = str(s).strip()
    try:
        if s and s[-1].upper() in mult:
            return float(s[:-1]) * mult[s[-1].upper()]
        return float(s)
    except ValueError:
        return 0.0


PUBLIC_LIST_KEEP = 20       # blocks and payouts in the public file
PUBLIC_MINER_PAYOUTS = 10   # payouts per address in the public file
PUBLIC_WORKERS = 50         # rigs per address in the public file
PUBLIC_IDLE = 7 * 86400     # an address without shares this long is left out (unless owed coins)


def read_pool_files(cfg):
    """Pool numbers (logs/pool/pool.status, three JSON lines) and each address's numbers
    (logs/users/<address>), as fdcxpool writes them about once a minute."""
    pool = {}
    try:
        with open(os.path.join(cfg.sharelog_dir, "pool", "pool.status"), "r", encoding="utf-8") as f:
            for line in f:
                try:
                    pool.update(json.loads(line))
                except json.JSONDecodeError:
                    continue
    except OSError:
        pass
    users = {}
    now = time.time()
    for path in glob.glob(os.path.join(cfg.sharelog_dir, "users", "*")):
        try:
            # the pool writes an active address's file every minute: an old file is not opened
            if now - os.path.getmtime(path) > PUBLIC_IDLE:
                continue
            with open(path, "r", encoding="utf-8") as f:
                u = json.load(f)
        except (OSError, json.JSONDecodeError):
            continue
        if not isinstance(u, dict) or now - u.get("lastshare", 0) > PUBLIC_IDLE:
            continue
        users[normalize_address(os.path.basename(path))] = u
    return pool, users


def write_public(rpc, cfg, state):
    """Public pool numbers for the pool's stratum method fdcx.stats: no IPs, no wallet data,
    only what the chain and the pool page show anyway. Written atomically, the pool reads it
    when its time changes."""
    if not cfg.public_file:
        return
    info = rpc.call("getblockchaininfo")
    tip = info["blocks"]
    pool, users = read_pool_files(cfg)

    miners = {}

    def miner(addr):
        if addr not in miners:
            miners[addr] = {"hashrate1m": 0.0, "hashrate1hr": 0.0, "hashrate1d": 0.0,
                            "lastshare": 0, "workers": [], "unpaid": 0, "pending": 0, "payouts": [],
                            "rewards": []}
        return miners[addr]

    for addr, u in users.items():
        m = miner(addr)
        for k in ("hashrate1m", "hashrate1hr", "hashrate1d"):
            m[k] = parse_hashrate(u.get(k, 0))
        m["lastshare"] = int(u.get("lastshare", 0))
        workers = []
        for w in u.get("worker", []):
            name = str(w.get("workername", ""))
            workers.append({
                "name": (name.split(".", 1)[1] if "." in name else "")[:32],
                "hashrate1m": parse_hashrate(w.get("hashrate1m", 0)),
                "hashrate1hr": parse_hashrate(w.get("hashrate1hr", 0)),
                "lastshare": int(w.get("lastshare", 0)),
            })
        workers.sort(key=lambda w: w["hashrate1hr"], reverse=True)
        m["workers"] = workers[:PUBLIC_WORKERS]
    for addr, sats in state["balances"].items():
        if sats > 0:
            miner(addr)["unpaid"] = sats
    for blk in state["blocks"].values():
        if blk.get("status") == "pending":
            for addr, sats in blk.get("preview", {}).items():
                miner(addr)["pending"] += sats
    for addr, pts in state["rewards"].items():
        if addr in miners:
            miners[addr]["rewards"] = pts                # oldest first
    for p in reversed(state["payouts"]):                 # newest first
        for addr, sats in p.get("amounts", {}).items():
            m = miners.get(addr)
            if m is not None and len(m["payouts"]) < PUBLIC_MINER_PAYOUTS:
                m["payouts"].append({"time": p["time"], "txid": p["txid"], "amount": sats})

    blocks = []
    for bh, blk in sorted(state["blocks"].items(), key=lambda kv: kv[1]["height"], reverse=True)[:PUBLIC_LIST_KEEP]:
        blocks.append({
            "height": blk["height"],
            "hash": bh,
            "time": blk.get("blocktime", 0),
            "reward": blk["reward_sats"],
            "status": blk["status"],                     # pending | distributed | orphaned
            "confirmations": 0 if blk["status"] == "orphaned" else max(0, tip - blk["height"] + 1),
        })
    payouts = [{"time": p["time"], "txid": p["txid"], "count": p["count"], "total": p["total_sats"]}
               for p in reversed(state["payouts"][-PUBLIC_LIST_KEEP:])]

    out = {
        "updated": int(time.time()),
        "network": info.get("chain", ""),
        "tip": tip,
        "fee_percent": cfg.fee_percent,
        "min_payout": cfg.min_payout,
        "min_confirmations": cfg.min_conf,
        "window_multiplier": cfg.window_multiplier,
        "pool": {
            "updated": int(pool.get("lastupdate", 0)),
            "miners": int(pool.get("Users", 0)),
            "workers": int(pool.get("Workers", 0)),
            "hashrate1m": parse_hashrate(pool.get("hashrate1m", 0)),
            "hashrate1hr": parse_hashrate(pool.get("hashrate1hr", 0)),
            "hashrate1d": parse_hashrate(pool.get("hashrate1d", 0)),
        },
        "blocks": blocks,
        "payouts": payouts,
        "miners": miners,
    }
    d = os.path.dirname(os.path.abspath(cfg.public_file))
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".public-", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(out, f, separators=(",", ":"))
        os.chmod(tmp, 0o644)
        os.replace(tmp, cfg.public_file)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


def _sendmany(rpc, cfg, amounts, comment):
    """sendmany with the wallet's own fee estimate; when the wallet has none (no transactions in
    recent blocks), again with fallback_fee_rate. Returns the txid.

    The wallet holds only what the miners are owed, so the fee comes out of the payouts: every
    address pays an equal part of it (subtractfeefrom)."""
    params = ["", amounts, cfg.min_conf, comment, list(amounts)]
    try:
        return rpc.call("sendmany", params, wallet=True)
    except RuntimeError as e:
        if "Fee estimation failed" not in str(e):
            raise
    log(f"no fee estimate, paying {cfg.fallback_fee_rate} fearcents/vB")
    # replaceable, conf_target left at the wallet defaults; estimate_mode, fee_rate
    return rpc.call("sendmany", params + [None, None, "unset", cfg.fallback_fee_rate], wallet=True)


def _apply_payout(state, due, txid, total):
    for a in due:
        rest = state["balances"].get(a, 0) - due[a]     # paid in full; remainder is 0
        if rest:
            state["balances"][a] = rest
        else:
            state["balances"].pop(a, None)              # owed nothing: no entry kept
            state["credited"].pop(a, None)
    state["payouts"].append({
        "time": int(time.time()),
        "txid": txid,
        "count": len(due),
        "total_sats": total,
        "amounts": dict(due),                           # per-address breakdown (fearcents)
    })


def resolve_inflight(rpc, cfg, state):
    """A payout written before its sendmany: find out whether the wallet made it. Made -> book it as paid;
    not in the wallet -> nothing went out, it is dropped and paid again from the balances. True when resolved."""
    inflight = state.get("inflight")
    if not inflight:
        return True
    comment = "fdcx-payout " + inflight["id"]
    try:
        txs = wallet_txs(rpc, inflight.get("time", 0))
    except Exception as e:
        log(f"payout {inflight['id']}: wallet not readable, nothing is paid until it is ({e})")
        return False
    sent = [t for t in txs if t.get("comment") == comment and t.get("category") == "send"]
    if sent:
        _apply_payout(state, inflight["due"], sent[0]["txid"], inflight["total"])
        log(f"payout {inflight['id']} was sent before an interruption: {sent[0]['txid']}")
    else:
        log(f"payout {inflight['id']} never left the wallet, balances stay owed")
    state["inflight"] = None
    save_state(cfg.state_file, state)
    return True


def do_payouts(rpc, cfg, state):
    """sendmany everyone whose owed balance has reached the threshold, then, in a transaction of
    their own, the balances under it that had no new credit for IDLE_PAY_SECS."""
    if not resolve_inflight(rpc, cfg, state):
        return
    due = {a: s for a, s in state["balances"].items() if s >= cfg.min_payout}
    if due:
        _pay(rpc, cfg, state, due, "")
    idle = sorted((a for a, s in state["balances"].items()
                   if 0 < s < cfg.min_payout and time.time() - state["credited"].get(a, 0) >= IDLE_PAY_SECS),
                  key=lambda a: state["credited"].get(a, 0))
    for a in [a for a in idle if state["balances"][a] < IDLE_PAY_FLOOR]:
        log(f"idle {IDLE_PAY_SECS // 86400} days, {sats_to_str(state['balances'][a])} owed to {a} is under "
            f"{sats_to_str(IDLE_PAY_FLOOR)}, too small to send: dropped, the coins stay in the pool wallet")
        idle.remove(a)
        if not cfg.dry_run:
            state["balances"].pop(a)
            state["credited"].pop(a, None)
    if len(idle) > IDLE_PAY_BATCH:
        log(f"{len(idle)} idle balances, paying the oldest {IDLE_PAY_BATCH} this run, the rest in the next runs")
        idle = idle[:IDLE_PAY_BATCH]
    if idle and time.time() - state.get("idle_failed", 0) >= IDLE_PAY_RETRY:
        # note: an idle payout that fails (no spendable coin yet, wallet error) leaves the balances owed and
        # is tried again an hour later; it never stops the run, so pruning and the public file go on
        try:
            _pay(rpc, cfg, state, {a: state["balances"][a] for a in idle}, "idle ")
            state.pop("idle_failed", None)
        except RuntimeError as e:
            state["idle_failed"] = int(time.time())
            log(f"idle payout not sent, tried again in {IDLE_PAY_RETRY // 60} min ({e})")


def _pay(rpc, cfg, state, due, kind):
    """One sendmany of the balances in due, booked in the state file."""
    amounts = {a: sats_to_str(s) for a, s in due.items()}
    total = sum(due.values())
    log(f"{kind}paying {len(due)} miners, total {sats_to_str(total)}"
        + (" [dry-run]" if cfg.dry_run else ""))
    for a, s in due.items():                            # per-recipient audit line
        log(f"  {a}  {sats_to_str(s)}")
    if cfg.dry_run:
        return
    # note: written to disk before sendmany; if anything stops after the wallet made the transaction
    # (timeout, crash, full disk), the next run finds it by its comment and never pays these balances twice
    pid = uuid.uuid4().hex
    state["inflight"] = {"id": pid, "due": dict(due), "total": total, "time": int(time.time())}
    save_state(cfg.state_file, state)
    try:
        txid = _sendmany(rpc, cfg, amounts, "fdcx-payout " + pid)
    except RuntimeError:
        # note: the node answered with an error, so no transaction was made; balances stay owed
        state["inflight"] = None
        save_state(cfg.state_file, state)
        raise
    _apply_payout(state, due, txid, total)
    state["inflight"] = None
    save_state(cfg.state_file, state)
    log(f"sent: {txid}")


def prune_sharelogs(rpc, cfg, state):
    """Delete per-block sharelog dirs (<logdir>/<height8hex>/) no longer needed. The pool never
    prunes them (~1 dir/block, unbounded). Keep `sharelog_keep_blocks` of history below the oldest
    block still in play — the oldest PENDING block, or the tip if none — which is comfortably more
    than maturity + the PPLNS window's block span, so nothing still owed can lose its input. Only
    the payout deletes these (never logrotate): it alone knows which blocks are done."""
    if cfg.sharelog_keep_blocks <= 0:
        return
    try:
        tip = rpc.call("getblockcount")
    except Exception as e:                              # no tip -> skip, try next run
        log(f"prune: skipped ({e})")
        return
    anchor = tip
    for blk in state["blocks"].values():
        if blk.get("status") == "pending":
            anchor = min(anchor, blk["height"])
    keep_below = anchor - cfg.sharelog_keep_blocks
    if keep_below <= 0:
        return
    removed = 0
    try:
        names = os.listdir(cfg.sharelog_dir)
    except OSError:
        return
    for name in names:                                  # height dirs are 8 hex chars; skip logs/users/pool/*.log
        if len(name) != 8:
            continue
        try:
            h = int(name, 16)
        except ValueError:
            continue
        p = os.path.join(cfg.sharelog_dir, name)
        if h < keep_below and os.path.isdir(p):
            try:
                shutil.rmtree(p)
                removed += 1
            except OSError:
                pass
    if removed:
        log(f"pruned {removed} sharelog dirs below height {keep_below}")


def run_once(cfg):
    rpc = RPC(cfg)
    state = load_state(cfg.state_file)
    fill_credited(cfg, state)
    discover_blocks(rpc, state)
    mature_blocks(rpc, cfg, state)
    do_payouts(rpc, cfg, state)
    prune_sharelogs(rpc, cfg, state)
    save_state(cfg.state_file, state)
    try:
        write_public(rpc, cfg, state)
    except Exception as e:                              # the public numbers never stop a payout run
        log(f"public file not written ({e})")


def main():
    ap = argparse.ArgumentParser(description="PPLNS payout for fdcxpool")
    ap.add_argument("--config", required=True, help="path to fdcx-payout.conf")
    ap.add_argument("--loop", action="store_true", help="run continuously")
    ap.add_argument("--interval", type=int, default=60, help="--loop seconds between runs")
    ap.add_argument("--dry-run", action="store_true", help="compute but never sendmany")
    args = ap.parse_args()

    cfg = Config(args.config)
    if args.dry_run:
        cfg.dry_run = True

    if not args.loop:
        run_once(cfg)
        return

    log("fdcx-payout loop started")
    while True:
        try:
            run_once(cfg)
        except Exception as e:                         # keep the daemon alive
            log(f"ERROR: {e}")
        time.sleep(args.interval)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
