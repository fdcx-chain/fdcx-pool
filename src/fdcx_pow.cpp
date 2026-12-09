/*
 * fdcx_pow.cpp - C-linkage bridge from fdcxpool (C) to FDCXHash (C++).
 *
 * Part of fdcx-pool (GPL-3.0), Copyright (c) 2026 FearDC Team.
 */
#include "fdcx_pow.h"

#include <fdcxhash.h>

extern "C" void fdcx_pow_hash(const uint8_t *header80, uint8_t *out32)
{
    // Light-cache context (~75 MB), built once on first use. C++ magic-static
    // init is thread-safe, so concurrent stratifier threads share one context.
    // Mirrors the node's CBlockHeader::GetPoWHash so shares match consensus.
    static FDCXHash::fdcxhash_context *const ctx = FDCXHash::get_context(/*full=*/false);
    FDCXHash::hash(out32, ctx, header80, 80);
}
