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
 * The FDCXHash light-cache context is built once, thread-safe, on first call. */
void fdcx_pow_hash(const uint8_t *header80, uint8_t *out32);

#ifdef __cplusplus
}
#endif

#endif /* FDCX_POW_H */
