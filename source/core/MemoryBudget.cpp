// ============================================================================
// MemoryBudget - Platform physical RAM detection
// ============================================================================

#include "MemoryBudget.h"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <sys/types.h>
#  include <sys/sysctl.h>
#elif defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
#  include <unistd.h>
#endif

namespace MemoryBudget {

std::uint64_t detectTotalPhysicalRamBytes() noexcept
{
#if defined(_WIN32)
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof(st);
    if (GlobalMemoryStatusEx(&st)) {
        return static_cast<std::uint64_t>(st.ullTotalPhys);
    }
    return 0;
#elif defined(__APPLE__)
    std::uint64_t bytes = 0;
    std::size_t len = sizeof(bytes);
    int mib[2] = {CTL_HW, HW_MEMSIZE};
    if (sysctl(mib, 2, &bytes, &len, nullptr, 0) == 0) {
        return bytes;
    }
    return 0;
#elif defined(__linux__) || defined(__ANDROID__) || defined(__OHOS__)
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long pageSize = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && pageSize > 0) {
        return static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(pageSize);
    }
    return 0;
#else
    return 0;
#endif
}

const Profile& hostProfile() noexcept
{
    static const Profile kProfile = computeProfile(
        detectTotalPhysicalRamBytes(),
        sizeof(void*) <= 4);
    return kProfile;
}

} // namespace MemoryBudget
