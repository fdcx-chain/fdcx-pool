/*
 * fdcx_pow.cpp - C-linkage bridge from fdcxpool (C) to FDCXHash (C++).
 *
 * Part of fdcx-pool (GPL-3.0), Copyright (c) 2026 FearDC Team.
 */
#include "fdcx_pow.h"

#include <fdcxhash.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <new>
#include <sys/mman.h>

namespace {

// Light-cache context (~75 MB), built once on first use. C++ magic-static init is thread-safe,
// so concurrent stratifier threads share one context.
const FDCXHash::fdcxhash_context *light_context()
{
    static FDCXHash::fdcxhash_context *const ctx = FDCXHash::get_context(/*full=*/false);
    return ctx;
}

// Full-dataset context, set once fdcx_pow_full_build has filled and checked the whole dataset;
// until then every share is hashed with the light cache. Both give the same hash.
std::atomic<const FDCXHash::fdcxhash_context *> full_context{nullptr};

// Headers hashed with both contexts before the dataset is used
constexpr int FULL_CHECK_HEADERS = 16;

}

extern "C" void fdcx_pow_hash(const uint8_t *header80, uint8_t *out32)
{
    // Mirrors the node's CBlockHeader::GetPoWHash so shares match consensus.
    const FDCXHash::fdcxhash_context *ctx = full_context.load(std::memory_order_acquire);
    if (!ctx)
        ctx = light_context();
    FDCXHash::hash(out32, ctx, header80, 80);
}

extern "C" uint64_t fdcx_pow_full_size(void)
{
    const FDCXHash::fdcxhash_context *light = light_context();
    return light ? static_cast<uint64_t>(light->full_dataset_num_items) * sizeof(FDCXHash::hash1024) : 0;
}

extern "C" int fdcx_pow_full_build(int threads)
{
    const FDCXHash::fdcxhash_context *light = light_context();
    if (!light)
        return ENOMEM;
    const size_t size = static_cast<size_t>(fdcx_pow_full_size());
    void *mem = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        return errno;
#ifdef MADV_HUGEPAGE
    // Share checks read the dataset at random places: huge pages spare most address lookups
    madvise(mem, size, MADV_HUGEPAGE);
#endif
    auto *ctx = new (std::nothrow) FDCXHash::fdcxhash_context{light->light_cache_num_items, light->light_cache,
                                                             light->full_dataset_num_items,
                                                             static_cast<FDCXHash::hash1024 *>(mem)};
    if (!ctx) {
        munmap(mem, size);
        return ENOMEM;
    }
    FDCXHash::prebuild_dataset(ctx, threads > 0 ? static_cast<uint32_t>(threads) : 1);

    // Same hashes as the light cache, or the dataset is not used
    for (int i = 0; i < FULL_CHECK_HEADERS; ++i) {
        uint8_t header[80], from_light[32], from_full[32];

        for (int j = 0; j < 80; ++j)
            header[j] = static_cast<uint8_t>(i * 131 + j * 7 + 1);
        FDCXHash::hash(from_light, light, header, sizeof(header));
        FDCXHash::hash(from_full, ctx, header, sizeof(header));
        if (std::memcmp(from_light, from_full, sizeof(from_light)) != 0) {
            delete ctx;
            munmap(mem, size);
            return -1;
        }
    }
    full_context.store(ctx, std::memory_order_release);
    return 0;
}
