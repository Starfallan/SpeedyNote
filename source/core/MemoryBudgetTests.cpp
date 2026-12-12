// Standalone C++17 checks for MemoryBudget; no Qt/MuPDF dependencies.
#include "MemoryBudget.h"
#include <cstdint>
#include <iostream>

int main()
{
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
    };

    constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    constexpr std::int64_t kMiB = 1024LL * 1024LL;

    // 32-bit Windows / low-RAM tablets -> Low tier
    const auto win32_4gb = MemoryBudget::computeProfile(4ULL * kGiB, true);
    check(win32_4gb.tier == MemoryBudget::Tier::Low, "32-bit process always uses Low tier");
    check(win32_4gb.pdfPageBudgetBytes == 64 * kMiB, "Low tier PDF page budget = 64 MiB");
    check(win32_4gb.pdfTileBudgetBytes == 64 * kMiB, "Low tier PDF tile budget = 64 MiB");
    check(win32_4gb.maxStrokeCacheDim == 2048, "Low tier stroke cache cap = 2048");
    check(win32_4gb.mupdfActiveStorePercent == 25u, "Low tier MuPDF active store = 25%");

    const auto tablet_2gb = MemoryBudget::computeProfile(2ULL * kGiB, false);
    check(tablet_2gb.tier == MemoryBudget::Tier::Low, "2 GiB 64-bit tablet uses Low tier");
    check(tablet_2gb.maxStrokeCacheDim == 2048, "2 GiB tablet stroke cache cap = 2048");

    // 4 GB Celeron N4000 / RK3399 / unknown RAM -> Mid tier
    const auto n4000_4gb = MemoryBudget::computeProfile(4ULL * kGiB, false);
    check(n4000_4gb.tier == MemoryBudget::Tier::Mid, "4 GiB 64-bit uses Mid tier");
    check(n4000_4gb.pdfPageBudgetBytes == 96 * kMiB, "Mid tier PDF page budget = 96 MiB");
    check(n4000_4gb.maxStrokeCacheDim == 3072, "Mid tier stroke cache cap = 3072");

    const auto unknown_ram = MemoryBudget::computeProfile(0, false);
    check(unknown_ram.tier == MemoryBudget::Tier::Mid, "Unknown RAM falls back to Mid tier");

    // 8 GB+ devices -> Standard tier (preserves legacy 192 MiB / 4096 caps)
    const auto laptop_8gb = MemoryBudget::computeProfile(8ULL * kGiB, false);
    check(laptop_8gb.tier == MemoryBudget::Tier::Standard, "8 GiB uses Standard tier");
    check(laptop_8gb.pdfPageBudgetBytes == 192 * kMiB, "Standard tier PDF page budget = 192 MiB");
    check(laptop_8gb.pdfTileBudgetBytes == 192 * kMiB, "Standard tier PDF tile budget = 192 MiB");
    check(laptop_8gb.maxStrokeCacheDim == 4096, "Standard tier stroke cache cap = 4096");

    // Host detection sanity
    const auto& host = MemoryBudget::hostProfile();
    check(host.totalRamBytes > 0, "Host RAM detection returned non-zero");
    check(host.pdfPageBudgetBytes >= 64 * kMiB && host.pdfPageBudgetBytes <= 192 * kMiB,
          "Host PDF page budget within expected bounds");
    check(host.maxStrokeCacheDim >= 2048 && host.maxStrokeCacheDim <= 4096,
          "Host stroke cache dim within expected bounds");

    std::cout << "MemoryBudget: " << failures << " failures (host RAM="
              << (host.totalRamBytes / (1024ULL * 1024ULL)) << " MiB, strokeCap="
              << host.maxStrokeCacheDim << ")\n";
    return failures ? 1 : 0;
}
