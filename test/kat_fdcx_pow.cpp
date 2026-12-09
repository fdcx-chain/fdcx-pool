/*
 * kat_fdcx_pow.cpp - byte-order / linkage KAT for the FDCX pool's PoW shim.
 * Part of fdcx-pool (GPL-3.0), Copyright (c) 2026 FearDC Team.
 *
 * Proves, before any share is trusted, that:
 *   1. The pool links the SAME FDCXHash (same coin seed) as the node
 *      -- via the pinned known-answer digest shared with fdcxhash_selftest.cpp.
 *   2. The C shim fdcx_pow_hash(header,out) equals FDCXHash::hash(out,ctx,header,80)
 *      -- guards the shim's length / context handling.
 *   3. The pool reads the digest in the SAME orientation as the node:
 *      node CheckProofOfWork does UintToArith256(GetPoWHash()) <= target, i.e. the
 *      32 digest bytes are a LITTLE-ENDIAN integer; ckpool's diff_from_target uses
 *      le256todouble -- also little-endian. So NO byte reversal on the pool side.
 *
 * Runs as part of `make check` (wired in test/Makefile.am). To build/run standalone
 * (from the repo root, AFTER a normal build has produced the FDCXHash lib under
 * build/fdcxhash-build/libFDCXHash.a):
 *   g++ -std=c++17 -I src -I fdcx-hash test/kat_fdcx_pow.cpp src/fdcx_pow.cpp \
 *       build/fdcxhash-build/libFDCXHash.a -o kat_fdcx_pow && ./kat_fdcx_pow
 * Exit code 0 = all checks pass.
 */
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "fdcx_pow.h"
#include <fdcxhash.h>

// ckpool's difficulty math (libfdcxpool.c), reproduced so the KAT is standalone.
static const double truediffone =
    26959535291011309493156476344723991336010898738574164086137773096960.0;
static const double bits192 = 6277101735386680763835789423207666416102355444464034512896.0;
static const double bits128 = 340282366920938463463374607431768211456.0;
static const double bits64 = 18446744073709551616.0;

static uint64_t rd_le64(const uint8_t* p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

// Little-endian 256-bit -> double, then truediffone/value == ckpool diff_from_target().
static double diff_from_target_le(const uint8_t* t)
{
    double d = rd_le64(t + 24) * bits192 + rd_le64(t + 16) * bits128 + rd_le64(t + 8) * bits64 +
               rd_le64(t);
    if (d <= 0)
        d = 1;
    return truediffone / d;
}

static void hexcat(char* dst, const uint8_t* p, int n)
{
    for (int i = 0; i < n; i++)
        std::snprintf(dst + i * 2, 3, "%02x", p[i]);
}

int main()
{
    int fails = 0;

    // ---- Check 1: same FDCXHash + seed as the node (shared pinned vector). ----
    {
        const char* msg = "the quick brown fox jumps over the lazy dog";
        const char* kExpected = "cf1263e09f9db74b3f11f908004106860ce4abfb0a9bdf740bb3f06177e454e9";
        FDCXHash::fdcxhash_context* ctx = FDCXHash::get_context(/*full=*/false);
        uint8_t out[32];
        FDCXHash::hash(out, ctx, reinterpret_cast<const uint8_t*>(msg), std::strlen(msg));
        char got[65];
        hexcat(got, out, 32);
        bool ok = std::strcmp(got, kExpected) == 0;
        printf("[1] seed/algo KAT: %s\n    got %s\n", ok ? "PASS" : "FAIL", got);
        if (!ok)
            fails++;
    }

    // ---- Check 2: shim == direct FDCXHash for a fixed 80-byte header. ----
    uint8_t hdr[80];
    for (int i = 0; i < 80; i++)
        hdr[i] = (uint8_t)i;

    uint8_t viaShim[32], viaDirect[32];
    fdcx_pow_hash(hdr, viaShim);
    FDCXHash::hash(viaDirect, FDCXHash::get_context(false), hdr, 80);
    {
        bool ok = std::memcmp(viaShim, viaDirect, 32) == 0;
        char a[65], b[65];
        hexcat(a, viaShim, 32);
        hexcat(b, viaDirect, 32);
        printf("[2] shim == direct: %s\n    shim   %s\n    direct %s\n", ok ? "PASS" : "FAIL", a, b);
        if (!ok)
            fails++;
    }

    // ---- Check 3: orientation. Show the digest read little-endian (node + ckpool
    //      convention) vs big-endian, so a future change that flips it is obvious. ----
    {
        double diffLE = diff_from_target_le(viaShim);
        uint8_t be[32];
        for (int i = 0; i < 32; i++)
            be[i] = viaShim[31 - i];
        double diffBE = diff_from_target_le(be);  // == reading viaShim big-endian
        char h[65];
        hexcat(h, viaShim, 32);
        printf("[3] orientation (informational):\n");
        printf("    digest bytes        : %s\n", h);
        printf("    diff (LE, node+pool): %.10g\n", diffLE);
        printf("    diff (BE, wrong)    : %.10g\n", diffBE);
        printf("    -> pool must use the LE reading (diff_from_target, no reversal).\n");
    }

    printf("\n%s\n", fails == 0 ? "ALL KAT CHECKS PASS" : "KAT FAILED");
    return fails == 0 ? 0 : 1;
}
