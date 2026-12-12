#pragma once

// ============================================================================
// PdfTileGeometry - region math for high-DPI ("tiled") PDF background rendering
// ============================================================================
// Why this exists
// ---------------
// DocumentViewport::effectivePdfDpi() caps whole-page PDF rasterisation at
// 300 DPI. Beyond that zoom level the on-screen image is a 300 DPI bitmap
// stretched to the screen, so any PDF -- including one whose source detail
// goes to 1000+ DPI -- turns soft as soon as 96 * zoom * dpr exceeds the cap.
//
// Raising the cap is not an option: a 1024x1366 pt page is already ~24 MP
// (~97 MB) at 300 DPI, and MuPdfProvider rejects whole-page renders above
// 64 MP, so the page would go blank.
//
// The fix is to rasterise only the region the user can actually see, at the
// DPI the screen really needs. Peak memory then follows the window size
// instead of the page size, and zoom is no longer limited by the cap.
//
// This header holds that region math with no Qt and no MuPDF dependency, so it
// can be unit tested on its own (see PdfTileGeometryTests.h).
//
// Coordinate systems
// ------------------
// * page units  : SpeedyNote page space, 96 DPI, Y down, origin at the page's
//                 top-left corner. This is what DocumentViewport paints in.
// * PDF points  : 72 DPI, Y down, origin at the page's top-left corner. This is
//                 the convention PdfProvider::renderPageRegionToImage() takes
//                 (MuPDF's page space, whose bounds are offsets from that
//                 corner).
// * device px   : physical screen pixels = page units * zoom * devicePixelRatio.
//
// At the DPI we ask for, one page unit maps to exactly one device pixel, which
// is what keeps a tile pixel-exact instead of slightly resampled.
// ============================================================================

#include <algorithm>
#include <cmath>

namespace PdfTileGeometry {

/// A page region to rasterise, expressed in both coordinate systems.
struct TileRegion {
    bool valid = false;

    /// Region in PDF points from the page's top-left corner (Y down).
    double xPt = 0.0;
    double yPt = 0.0;
    double wPt = 0.0;
    double hPt = 0.0;

    /// The same region in page units (96 DPI, Y down).
    double xUnits = 0.0;
    double yUnits = 0.0;
    double wUnits = 0.0;
    double hUnits = 0.0;

    /// Pixel size the region must be rendered at, for the given DPI.
    double pixelWidth(double dpi) const { return wUnits * dpi / 96.0; }
    double pixelHeight(double dpi) const { return hUnits * dpi / 96.0; }
};

/// Tuning knobs for computeRegion().
struct Params {
    /// Screen pixels per page unit (zoom * devicePixelRatio).
    double deviceScale = 1.0;
    /// DPI the region will be rasterised at.
    double tileDpi = 96.0;
    /// Grid the region is snapped to, in page units. Snapping lets a small pan
    /// reuse the cached tile instead of forcing a re-render.
    double quantumUnits = 32.0;
    /// Extra margin kept around the viewport, in device pixels, so a modest pan
    /// stays inside the already-rendered tile.
    double marginPx = 160.0;
};

/**
 * @brief Region of a page that must be rasterised to fill the viewport.
 *
 * @param pageW,pageH  Page size in page units.
 * @param viewX,viewY  Viewport origin in page coordinates.
 * @param viewW,viewH  Viewport size in page units.
 * @param p            Tuning knobs; see Params.
 * @return The region to render, or an invalid region when the page is not
 *         visible / the inputs are degenerate.
 *
 * The region is the visible part of the page expanded by p.marginPx pixels,
 * snapped outwards to the p.quantumUnits grid, and clamped to the page. The
 * result is therefore deterministic for a given viewport, which is what lets
 * the cache key on it.
 */
inline TileRegion computeRegion(double pageW, double pageH,
                                double viewX, double viewY,
                                double viewW, double viewH,
                                const Params& p)
{
    TileRegion r;

    if (!(pageW > 0.0) || !(pageH > 0.0) || !(viewW > 0.0) || !(viewH > 0.0))
        return r;
    if (!(p.deviceScale > 0.0) || !(p.tileDpi > 0.0) || !(p.quantumUnits > 0.0))
        return r;

    // 1. Visible part of the page, in page units.
    double x0 = std::max(0.0, viewX);
    double y0 = std::max(0.0, viewY);
    double x1 = std::min(pageW, viewX + viewW);
    double y1 = std::min(pageH, viewY + viewH);
    if (!(x1 > x0) || !(y1 > y0))
        return r;                       // page off-screen

    // 2. Margin, converted from device pixels to page units.
    const double marginUnits = p.marginPx / p.deviceScale;
    x0 -= marginUnits;
    y0 -= marginUnits;
    x1 += marginUnits;
    y1 += marginUnits;

    // 3. Snap outwards to the grid, then clamp back to the page.
    x0 = std::max(0.0, std::floor(x0 / p.quantumUnits) * p.quantumUnits);
    y0 = std::max(0.0, std::floor(y0 / p.quantumUnits) * p.quantumUnits);
    x1 = std::min(pageW, std::ceil(x1 / p.quantumUnits) * p.quantumUnits);
    y1 = std::min(pageH, std::ceil(y1 / p.quantumUnits) * p.quantumUnits);
    if (!(x1 > x0) || !(y1 > y0))
        return r;

    r.xUnits = x0;
    r.yUnits = y0;
    r.wUnits = x1 - x0;
    r.hUnits = y1 - y0;

    constexpr double kUnitsToPoints = 72.0 / 96.0;
    r.xPt = x0 * kUnitsToPoints;
    r.yPt = y0 * kUnitsToPoints;
    r.wPt = r.wUnits * kUnitsToPoints;
    r.hPt = r.hUnits * kUnitsToPoints;

    r.valid = true;
    return r;
}

/**
 * @brief Compute a minimal snapped strip region covering uncovered pan exposure.
 *
 * When a small pan exposes only an edge strip of the viewport (<= 65% of the
 * visible page area), rasterising only that uncovered bounding box plus a
 * forward lead margin avoids re-rendering the 65-85% of the viewport already
 * covered by cached tiles. Falls back to computeRegion() when the uncovered
 * fraction is large or when snapping would approach full-viewport area.
 *
 * @param pageW,pageH   Page dimensions in page units.
 * @param visX,visY,visW,visH Visible page rectangle in page units.
 * @param missX,missY,missW,missH Bounding box of missing regions in page units.
 * @param dirX,dirY     Travel direction (-1, 0, +1) for directional lead margin.
 * @param p             Tuning knobs.
 */
inline TileRegion computeMissingStripRegion(double pageW, double pageH,
                                            double visX, double visY,
                                            double visW, double visH,
                                            double missX, double missY,
                                            double missW, double missH,
                                            int dirX, int dirY,
                                            const Params& p)
{
    const TileRegion full = computeRegion(pageW, pageH, visX, visY, visW, visH, p);
    if (!full.valid || !(missW > 0.0) || !(missH > 0.0))
        return full;

    const double visArea = std::max(1e-6, visW * visH);
    const double missArea = missW * missH;
    // Major miss (initial open, jump, zoom): render the full viewport+margin
    // in one atomic tile so we do not fragment the cache.
    if (missArea > visArea * 0.65)
        return full;

    const double marginUnits = p.marginPx / p.deviceScale;
    const double seamUnits = std::min(p.quantumUnits, std::max(2.0, 8.0 / p.deviceScale));

    // Clamp missing box to page
    double x0 = std::max(0.0, missX);
    double y0 = std::max(0.0, missY);
    double x1 = std::min(pageW, missX + missW);
    double y1 = std::min(pageH, missY + missH);
    if (!(x1 > x0) || !(y1 > y0))
        return full;

    // Expand generously along the leading/unconstrained sides and keep only a
    // thin seam overlap along the already-covered edge.
    const bool horizontalStrip = (missW >= visW * 0.85) && (missH < visH * 0.85);
    const bool verticalStrip   = (missH >= visH * 0.85) && (missW < visW * 0.85);

    if (horizontalStrip) {
        x0 -= marginUnits;
        x1 += marginUnits;
        if (dirY > 0) {
            y0 -= seamUnits;
            y1 += marginUnits;
        } else if (dirY < 0) {
            y0 -= marginUnits;
            y1 += seamUnits;
        } else {
            y0 -= seamUnits;
            y1 += seamUnits;
        }
    } else if (verticalStrip) {
        y0 -= marginUnits;
        y1 += marginUnits;
        if (dirX > 0) {
            x0 -= seamUnits;
            x1 += marginUnits;
        } else if (dirX < 0) {
            x0 -= marginUnits;
            x1 += seamUnits;
        } else {
            x0 -= seamUnits;
            x1 += seamUnits;
        }
    } else {
        x0 -= (dirX < 0) ? marginUnits : seamUnits;
        x1 += (dirX > 0) ? marginUnits : seamUnits;
        y0 -= (dirY < 0) ? marginUnits : seamUnits;
        y1 += (dirY > 0) ? marginUnits : seamUnits;
    }

    // Snap outwards to the quantum grid and clamp back to the page.
    x0 = std::max(0.0, std::floor(x0 / p.quantumUnits) * p.quantumUnits);
    y0 = std::max(0.0, std::floor(y0 / p.quantumUnits) * p.quantumUnits);
    x1 = std::min(pageW, std::ceil(x1 / p.quantumUnits) * p.quantumUnits);
    y1 = std::min(pageH, std::ceil(y1 / p.quantumUnits) * p.quantumUnits);
    if (!(x1 > x0) || !(y1 > y0))
        return full;

    const double stripArea = (x1 - x0) * (y1 - y0);
    const double fullArea = std::max(1e-6, full.wUnits * full.hUnits);
    if (stripArea >= fullArea * 0.85)
        return full;

    TileRegion r;
    r.xUnits = x0;
    r.yUnits = y0;
    r.wUnits = x1 - x0;
    r.hUnits = y1 - y0;

    constexpr double kUnitsToPoints = 72.0 / 96.0;
    r.xPt = x0 * kUnitsToPoints;
    r.yPt = y0 * kUnitsToPoints;
    r.wPt = r.wUnits * kUnitsToPoints;
    r.hPt = r.hUnits * kUnitsToPoints;
    r.valid = true;
    return r;
}

/**
 * @brief Does an already-rendered region fully cover the given viewport?
 *
 * Snapping alone cannot make a small pan reuse a tile: the snapped key moves a
 * whole grid step as soon as the viewport crosses a grid line. So the cache
 * lookup asks this instead -- a tile is good enough while it still covers what
 * the user can see, no matter which grid cell the viewport currently lands in.
 */
inline bool regionCovers(const TileRegion& r,
                         double viewX, double viewY, double viewW, double viewH)
{
    if (!r.valid)
        return false;
    constexpr double kEps = 1e-6;
    return viewX >= r.xUnits - kEps && viewY >= r.yUnits - kEps &&
           viewX + viewW <= r.xUnits + r.wUnits + kEps &&
           viewY + viewH <= r.yUnits + r.hUnits + kEps;
}

/// Overlap test between a rendered region and a page-space rectangle.
inline bool regionIntersects(const TileRegion& r,
                             double x, double y, double w, double h)
{
    if (!r.valid)
        return false;
    return x < r.xUnits + r.wUnits && x + w > r.xUnits &&
           y < r.yUnits + r.hUnits && y + h > r.yUnits;
}

/**
 * @brief Tile DPI to use for a given on-screen demand.
 *
 * The requested DPI is what the screen actually needs (96 * zoom * dpr), so a
 * tile is rendered 1:1 with the display. It is capped only to keep a
 * pathologically large window (or an extreme zoom) from allocating an absurd
 * pixmap.
 *
 * @param requiredDpi Screen demand in DPI.
 * @param maxDpi      Hard ceiling for a single tile.
 * @param wUnits,hUnits Region size in page units (for the pixel budget).
 * @param maxPixels   Pixel budget for one tile.
 */
inline double effectiveTileDpi(double requiredDpi, double maxDpi,
                               double wUnits, double hUnits, double maxPixels)
{
    if (!(requiredDpi > 0.0))
        return 0.0;

    double dpi = std::min(requiredDpi, maxDpi);

    // Shrink further if the region would blow the pixel budget (only reachable
    // with a very large window at a very high zoom).
    if (maxPixels > 0.0 && wUnits > 0.0 && hUnits > 0.0) {
        const double areaUnits = wUnits * hUnits;
        const double areaPx = areaUnits * (dpi / 96.0) * (dpi / 96.0);
        if (areaPx > maxPixels) {
            const double maxDpiForBudget =
                std::sqrt(maxPixels * 96.0 * 96.0 / areaUnits);
            dpi = std::min(dpi, maxDpiForBudget);
        }
    }

    return std::max(1.0, dpi);
}

/**
 * @brief Clip whole-page pixel rectangles to a tile and shift them to tile-local
 *        coordinates.
 *
 * Used to keep dark-mode image masking working for a region render: the backend
 * reports raster-image rectangles relative to the whole page, but
 * invertImageLightness() needs them relative to the tile.
 */
struct RectD {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

inline bool clipRectsToTile(const RectD* in, int count,
                            const TileRegion& region, double dpi,
                            RectD* out, int* outCount)
{
    if (!out || !outCount || !region.valid)
        return false;

    const double originX = region.xUnits * dpi / 96.0;
    const double originY = region.yUnits * dpi / 96.0;
    const double tileW = region.pixelWidth(dpi);
    const double tileH = region.pixelHeight(dpi);

    int n = 0;
    for (int i = 0; i < count; ++i) {
        const double x0 = std::max(0.0, in[i].x - originX);
        const double y0 = std::max(0.0, in[i].y - originY);
        const double x1 = std::min(tileW, in[i].x + in[i].w - originX);
        const double y1 = std::min(tileH, in[i].y + in[i].h - originY);
        if (!(x1 > x0) || !(y1 > y0))
            continue;                   // fully outside this tile
        out[n].x = x0;
        out[n].y = y0;
        out[n].w = x1 - x0;
        out[n].h = y1 - y0;
        ++n;
    }

    *outCount = n;
    return true;
}

} // namespace PdfTileGeometry
