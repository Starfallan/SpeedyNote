// ============================================================================
// DarkModeUtils - Implementation
// ============================================================================

#include "DarkModeUtils.h"
#include "../compat/qt_compat.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#if (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)) && (Q_BYTE_ORDER == Q_LITTLE_ENDIAN)
#  define SN_DARKMODE_SSE2 1
#  include <emmintrin.h>
#elif (defined(__ARM_NEON) || defined(__aarch64__)) && (Q_BYTE_ORDER == Q_LITTLE_ENDIAN)
#  define SN_DARKMODE_NEON 1
#  include <arm_neon.h>
#endif

namespace DarkModeUtils {

// ---------------------------------------------------------------------------
// Exact branchless HSL lightness inversion directly in RGB space
// ---------------------------------------------------------------------------
// In HSL:
//   L = (max + min) / 2
//   S = (max - min) / (1 - |2L - 1|)
// Inverting L' = 1 - L preserves |2L' - 1| == |2L - 1|, so holding H and S
// constant preserves delta = max - min exactly. Thus:
//   max' = 255 - min,  min' = 255 - max
//   shift = 255 - (max + min)
//   (r', g', b') = (r + shift, g + shift, b + shift)
// Every channel stays mathematically within [0, 255], so 8-bit unsigned
// modular addition (r + uint8_t(255 - max - min)) produces the exact result
// with zero divisions, zero quantization drift, and native SSE2/NEON SIMD.

static inline QRgb invertPixelLightnessRgb32(QRgb px) noexcept
{
    const int r = qRed(px);
    const int g = qGreen(px);
    const int b = qBlue(px);
    const int cMax = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
    const int cMin = (r < g) ? ((r < b) ? r : b) : ((g < b) ? g : b);
    const int shift = 255 - (cMax + cMin);
    return (px & 0xFF000000u)
        | (static_cast<QRgb>(r + shift) << 16)
        | (static_cast<QRgb>(g + shift) << 8)
        | static_cast<QRgb>(b + shift);
}

static inline void invertSpanRgb32(QRgb* scanline, int xStart, int xEnd) noexcept
{
    int x = xStart;
#if defined(SN_DARKMODE_SSE2)
    const __m128i maskFF = _mm_set1_epi32(0x000000FF);
    const __m128i v255   = _mm_set1_epi32(0x000000FF);
    for (; x + 4 <= xEnd; x += 4) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(scanline + x));
        const __m128i b = _mm_and_si128(v, maskFF);
        const __m128i g = _mm_and_si128(_mm_srli_epi32(v, 8), maskFF);
        const __m128i r = _mm_and_si128(_mm_srli_epi32(v, 16), maskFF);
        const __m128i cMax = _mm_max_epu8(_mm_max_epu8(r, g), b);
        const __m128i cMin = _mm_min_epu8(_mm_min_epu8(r, g), b);
        const __m128i shift8 = _mm_and_si128(_mm_sub_epi8(_mm_sub_epi8(v255, cMax), cMin), maskFF);
        const __m128i shiftRGB = _mm_or_si128(
            _mm_or_si128(shift8, _mm_slli_epi32(shift8, 8)),
            _mm_slli_epi32(shift8, 16));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(scanline + x), _mm_add_epi8(v, shiftRGB));
    }
#elif defined(SN_DARKMODE_NEON)
    const uint8x16_t v255 = vdupq_n_u8(255);
    for (; x + 16 <= xEnd; x += 16) {
        auto* ptr = reinterpret_cast<std::uint8_t*>(scanline + x);
        uint8x16x4_t px = vld4q_u8(ptr);  // little-endian QRgb: [B, G, R, A]
        const uint8x16_t cMax = vmaxq_u8(vmaxq_u8(px.val[0], px.val[1]), px.val[2]);
        const uint8x16_t cMin = vminq_u8(vminq_u8(px.val[0], px.val[1]), px.val[2]);
        const uint8x16_t shift = vsubq_u8(vsubq_u8(v255, cMax), cMin);
        px.val[0] = vaddq_u8(px.val[0], shift);
        px.val[1] = vaddq_u8(px.val[1], shift);
        px.val[2] = vaddq_u8(px.val[2], shift);
        vst4q_u8(ptr, px);
    }
#endif
    for (; x < xEnd; ++x) {
        scanline[x] = invertPixelLightnessRgb32(scanline[x]);
    }
}

static inline void invertSpanArgb32(QRgb* scanline, int xStart, int xEnd) noexcept
{
    for (int x = xStart; x < xEnd; ++x) {
        const QRgb px = scanline[x];
        if ((px & 0xFF000000u) == 0u) continue;
        scanline[x] = invertPixelLightnessRgb32(px);
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void invertImageLightness(QImage& image, const QVector<QRect>& imageRegions)
{
    if (image.isNull()) return;

    // RGB32 is already opaque, non-premultiplied QRgb storage. Preserve it so
    // opaque PDF results do not allocate/convert another full raster here.
    if (image.format() != QImage::Format_ARGB32 && image.format() != QImage::Format_RGB32) {
        image = image.convertToFormat(QImage::Format_ARGB32);
    }

    const int w = image.width();
    const int h = image.height();
    if (w <= 0 || h <= 0) return;

    const bool opaqueRgb32 = (image.format() == QImage::Format_RGB32);

    // Fast path: no image regions to mask. Zero heap allocations and tight
    // branchless inner loops (RGB32) that auto-vectorize cleanly.
    if (imageRegions.isEmpty()) {
        for (int y = 0; y < h; ++y) {
            auto* scanline = reinterpret_cast<QRgb*>(image.scanLine(y));
            if (opaqueRgb32) {
                invertSpanRgb32(scanline, 0, w);
            } else {
                invertSpanArgb32(scanline, 0, w);
            }
        }
        return;
    }

    // Filter and clamp image regions once against [0, w) x [0, h).
    struct ClampedRect {
        int x0, y0, x1, y1;  // inclusive bounds
    };
    std::vector<ClampedRect> rects;
    rects.reserve(static_cast<std::size_t>(imageRegions.size()));
    for (const QRect& r : imageRegions) {
        if (!r.isValid()) continue;
        if (r.right() < 0 || r.left() >= w || r.bottom() < 0 || r.top() >= h) continue;
        rects.push_back({
            std::clamp(r.left(),   0, w - 1),
            std::clamp(r.top(),    0, h - 1),
            std::clamp(r.right(),  0, w - 1),
            std::clamp(r.bottom(), 0, h - 1)
        });
    }

    if (rects.empty()) {
        for (int y = 0; y < h; ++y) {
            auto* scanline = reinterpret_cast<QRgb*>(image.scanLine(y));
            if (opaqueRgb32) {
                invertSpanRgb32(scanline, 0, w);
            } else {
                invertSpanArgb32(scanline, 0, w);
            }
        }
        return;
    }

    // Reuse a single tiny span buffer across scanlines instead of allocating h
    // separate QVectors. Merge overlapping skip spans per scanline so masked
    // regions (e.g. full-page scans) skip entire rows in O(1).
    std::vector<std::pair<int, int>> spans;
    spans.reserve(rects.size());

    for (int y = 0; y < h; ++y) {
        spans.clear();
        for (const ClampedRect& r : rects) {
            if (y >= r.y0 && y <= r.y1) {
                spans.emplace_back(r.x0, r.x1);
            }
        }

        auto* scanline = reinterpret_cast<QRgb*>(image.scanLine(y));
        if (spans.empty()) {
            if (opaqueRgb32) {
                invertSpanRgb32(scanline, 0, w);
            } else {
                invertSpanArgb32(scanline, 0, w);
            }
            continue;
        }

        if (spans.size() > 1) {
            std::sort(spans.begin(), spans.end());
        }

        int cursor = 0;
        for (const auto& span : spans) {
            if (span.first > cursor) {
                if (opaqueRgb32) {
                    invertSpanRgb32(scanline, cursor, span.first);
                } else {
                    invertSpanArgb32(scanline, cursor, span.first);
                }
            }
            if (span.second + 1 > cursor) {
                cursor = span.second + 1;
            }
            if (cursor >= w) break;
        }
        if (cursor < w) {
            if (opaqueRgb32) {
                invertSpanRgb32(scanline, cursor, w);
            } else {
                invertSpanArgb32(scanline, cursor, w);
            }
        }
    }
}

QColor invertColorLightness(const QColor& color)
{
    SN_ColorFloat h, s, l, a;
    color.getHslF(&h, &s, &l, &a);
    return QColor::fromHslF(h, s, SN_ColorFloat(1) - l, a);
}

QColor darkenColorForExport(const QColor& color)
{
    SN_ColorFloat h, s, l, a;
    color.getHslF(&h, &s, &l, &a);
    if (l > SN_ColorFloat(0.5)) {
        l = SN_ColorFloat(1) - l;
    }
    return QColor::fromHslF(h, s, l, a);
}

QColor sourceShade(int slot, bool darkMode)
{
    if (slot < 0) {
        return QColor();  // invalid: no accent (single-source case)
    }

    // Ordered neutral grays (Q13.3: the panel uses gray shades; the scroll bar
    // later renders the same slot as a color). Slot 0 (primary) is the strongest
    // neutral; later slots fade. Light-mode shades read as mid grays on the
    // #F5F5F5 panel; dark-mode shades read as light grays on the #2a2e32 panel.
    static const QColor kLight[] = {
        QColor("#6B7280"),  // slot 0 (primary): strongest neutral
        QColor("#8A8F98"),  // slot 1
        QColor("#A7ABB3"),  // slot 2
        QColor("#C2C5CB"),  // slot 3
    };
    static const QColor kDark[] = {
        QColor("#C7CDD4"),
        QColor("#A2A8B0"),
        QColor("#7E848C"),
        QColor("#5E646C"),
    };
    constexpr int kCount = int(sizeof(kLight) / sizeof(kLight[0]));
    const QColor* palette = darkMode ? kDark : kLight;
    return palette[slot % kCount];
}

QColor sourceAccentColor(int slot, bool darkMode)
{
    if (slot < 0) {
        return QColor();  // invalid: no accent (single-source / plain pages)
    }

    // Saturated, well-separated hues sharing the slot index with sourceShade().
    // Dark-mode variants are a touch lighter/less saturated so they read on the
    // dark track without glowing. Order: blue, amber, green, violet, then cycle.
    static const QColor kLight[] = {
        QColor("#3B82F6"),  // slot 0 (primary): blue
        QColor("#F59E0B"),  // slot 1: amber
        QColor("#10B981"),  // slot 2: green
        QColor("#8B5CF6"),  // slot 3: violet
    };
    static const QColor kDark[] = {
        QColor("#60A5FA"),
        QColor("#FBBF24"),
        QColor("#34D399"),
        QColor("#A78BFA"),
    };
    constexpr int kCount = int(sizeof(kLight) / sizeof(kLight[0]));
    const QColor* palette = darkMode ? kDark : kLight;
    return palette[slot % kCount];
}

QColor searchHitColor(bool darkMode)
{
    // A single fixed amber for every search tick (SBS3), distinct enough from
    // the per-source accent palette to read as "search". The bar derives a
    // brighter variant for the current match.
    return darkMode ? QColor(255, 176, 64) : QColor(226, 135, 10);
}

} // namespace DarkModeUtils
