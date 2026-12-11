/*
 * fdcx_pow.h - C entry point to FDCXHash for fdcxpool (FearDC).
 *
 * Part of fdcx-pool (GPL-3.0), Copyright (c) 2026 FearDC Team.
 * fdcxpool is C; FDCXHash (fdcx-hash submodule) is C++ — this is the thin C-linkage bridge.
 */
#ifndef FDCX_POW_H
#define FDCX_POW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PoW hash of a raw 80-byte block header via FDCXHash. Output is 32 bytes in the
 * node's byte order (same as CBlockHeader::GetPoWHash) — feed the raw serialized
 * header (fdcxpool's flip_80 'swap' buffer) and compare with diff_from_target as-is.
 * The FDCXHash light-cache context is built once, thread-safe, on first call; once
 * fdcx_pow_full_build has finished, the full dataset is used instead (same hash, far less CPU). */
void fdcx_pow_hash(const uint8_t *header80, uint8_t *out32);

/* Bytes of RAM the full dataset takes (4.83 GB), 0 when the light cache could not be made. */
uint64_t fdcx_pow_full_size(void);

/* Build the full FDCXHash dataset on 'threads' threads (they inherit the caller's CPU priority),
 * check it against the light cache and switch fdcx_pow_hash to it. Takes many minutes; shares
 * are hashed with the light cache meanwhile. Returns 0 when in use, an errno value when the
 * memory could not be had, -1 when its hashes differ from the light cache (not used). */
int fdcx_pow_full_build(int threads);

#ifdef __cplusplus
}
#endif

#endif /* FDCX_POW_H */
