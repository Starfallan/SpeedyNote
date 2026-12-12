#pragma once

// ============================================================================
// MemoryBudget - Budget-hardware adaptive memory & cache sizing
// ============================================================================
// Computes conservative cache budgets from total physical RAM and pointer
// width so SpeedyNote stays responsive on budget devices (Celeron N4000,
// RK3399, Snapdragon 7c, 32-bit Windows, 2-4 GB tablets) without penalizing
// 8 GB+ machines.
// ============================================================================

#include <cstdint>

namespace MemoryBudget {

enum class Tier {
    Low,       ///< 32-bit process or <= 3 GiB RAM (budget tablets / Win7 x86)
    Mid,       ///< Unknown RAM or <= 6 GiB RAM (4 GB laptops / SBCs)
    Standard   ///< > 6 GiB RAM (8 GB+ devices)
};

struct Profile {
    Tier tier = Tier::Mid;
    std::uint64_t totalRamBytes = 0;
    std::int64_t pdfPageBudgetBytes = 96LL * 1024 * 1024;
    std::int64_t pdfTileBudgetBytes = 96LL * 1024 * 1024;
    unsigned int mupdfActiveStorePercent = 35u;
    unsigned int mupdfWholePageStorePercent = 20u;
    int maxStrokeCacheDim = 3072;
};

/**
 * @brief Pure tier calculation (exposed for unit testing across simulated hardware).
 */
inline Profile computeProfile(std::uint64_t totalRamBytes, bool is32Bit) noexcept
{
    constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    Profile p;
    p.totalRamBytes = totalRamBytes;

    if (is32Bit || (totalRamBytes > 0 && totalRamBytes <= 3ULL * kGiB)) {
        p.tier = Tier::Low;
        p.pdfPageBudgetBytes = 64LL * 1024 * 1024;
        p.pdfTileBudgetBytes = 64LL * 1024 * 1024;
        p.mupdfActiveStorePercent = 25u;
        p.mupdfWholePageStorePercent = 15u;
        p.maxStrokeCacheDim = 2048;
    } else if (totalRamBytes == 0 || totalRamBytes <= 6ULL * kGiB) {
        p.tier = Tier::Mid;
        p.pdfPageBudgetBytes = 96LL * 1024 * 1024;
        p.pdfTileBudgetBytes = 96LL * 1024 * 1024;
        p.mupdfActiveStorePercent = 35u;
        p.mupdfWholePageStorePercent = 20u;
        p.maxStrokeCacheDim = 3072;
    } else {
        p.tier = Tier::Standard;
        p.pdfPageBudgetBytes = 192LL * 1024 * 1024;
        p.pdfTileBudgetBytes = 192LL * 1024 * 1024;
        p.mupdfActiveStorePercent = 50u;
        p.mupdfWholePageStorePercent = 25u;
        p.maxStrokeCacheDim = 4096;
    }
    return p;
}

/**
 * @brief Query total physical RAM on the current host (0 if unavailable).
 */
std::uint64_t detectTotalPhysicalRamBytes() noexcept;

/**
 * @brief Cached host memory budget profile (computed once per process).
 */
const Profile& hostProfile() noexcept;

} // namespace MemoryBudget
