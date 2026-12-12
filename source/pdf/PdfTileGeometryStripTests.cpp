// Standalone C++17 tests for PdfTileGeometry::computeMissingStripRegion and
// Catmull-Rom basis equivalence; no Qt/MuPDF dependencies.
#include "PdfTileGeometry.h"
#include <cmath>
#include <iostream>
#include <vector>

struct Rect {
    double x, y, w, h;
    bool empty() const { return !(w > 1e-6) || !(h > 1e-6); }
};

static std::vector<Rect> subtractRect(const std::vector<Rect>& regs, const Rect& c)
{
    std::vector<Rect> out;
    for (const Rect& p : regs) {
        const double ox0 = std::max(p.x, c.x);
        const double oy0 = std::max(p.y, c.y);
        const double ox1 = std::min(p.x + p.w, c.x + c.w);
        const double oy1 = std::min(p.y + p.h, c.y + c.h);
        if (!(ox1 > ox0) || !(oy1 > oy0)) {
            out.push_back(p);
            continue;
        }
        const Rect bands[4] = {
            {p.x, p.y, p.w, oy0 - p.y},
            {p.x, oy1, p.w, (p.y + p.h) - oy1},
            {p.x, oy0, ox0 - p.x, oy1 - oy0},
            {ox1, oy0, (p.x + p.w) - ox1, oy1 - oy0}
        };
        for (const Rect& b : bands) {
            if (!b.empty()) out.push_back(b);
        }
    }
    return out;
}

int main()
{
    int failures = 0;
    const auto check = [&](bool ok, const char* msg) {
        if (!ok) { ++failures; std::cerr << "FAIL: " << msg << '\n'; }
    };

    PdfTileGeometry::Params p;
    p.deviceScale = 4.0;
    p.tileDpi = 384.0;
    p.quantumUnits = 32.0;
    p.marginPx = 160.0;

    const double pageW = 3200.0, pageH = 4400.0;
    const double visW = 320.0, visH = 180.0; // 1280x720 device px at 4x

    // 1. Major miss (> 65%) returns exact full computeRegion
    {
        const auto full = PdfTileGeometry::computeRegion(pageW, pageH, 400, 500, visW, visH, p);
        const auto strip = PdfTileGeometry::computeMissingStripRegion(
            pageW, pageH, 400, 500, visW, visH, 400, 500, visW, visH * 0.8, 0, 1, p);
        check(strip.valid && strip.xUnits == full.xUnits && strip.yUnits == full.yUnits
              && strip.wUnits == full.wUnits && strip.hUnits == full.hUnits,
              "major miss falls back to full computeRegion");
    }

    // 2. Horizontal pan down exposing 25% strip at bottom
    {
        const auto full = PdfTileGeometry::computeRegion(pageW, pageH, 400, 500, visW, visH, p);
        const double missY = 500 + visH * 0.75;
        const double missH = visH * 0.25;
        const auto strip = PdfTileGeometry::computeMissingStripRegion(
            pageW, pageH, 400, 500, visW, visH, 400, missY, visW, missH, 0, 1, p);
        check(strip.valid, "bottom strip is valid");
        check(PdfTileGeometry::regionCovers(strip, 400, missY, visW, missH),
              "bottom strip covers missing region");
        check(strip.xUnits >= 0 && strip.yUnits >= 0
              && strip.xUnits + strip.wUnits <= pageW
              && strip.yUnits + strip.hUnits <= pageH,
              "bottom strip clamped to page");
        check(strip.wUnits * strip.hUnits < full.wUnits * full.hUnits * 0.65,
              "bottom strip saves >35% pixels vs full viewport");
    }

    // 3. Vertical pan right exposing 20% strip on right edge
    {
        const auto full = PdfTileGeometry::computeRegion(pageW, pageH, 400, 500, visW, visH, p);
        const double missX = 400 + visW * 0.80;
        const double missW = visW * 0.20;
        const auto strip = PdfTileGeometry::computeMissingStripRegion(
            pageW, pageH, 400, 500, visW, visH, missX, 500, missW, visH, 1, 0, p);
        check(strip.valid, "right strip is valid");
        check(PdfTileGeometry::regionCovers(strip, missX, 500, missW, visH),
              "right strip covers missing region");
        check(strip.wUnits * strip.hUnits < full.wUnits * full.hUnits * 0.65,
              "right strip saves >35% pixels vs full viewport");
    }

    // 4. Simulate 40-step giant-pan sweep: compare total rasterized megapixels
    {
        std::vector<Rect> legacyCache, stripCache;
        double legacyPixels = 0.0, stripPixels = 0.0;
        int legacyCalls = 0, stripCalls = 0;

        for (int step = 0; step < 40; ++step) {
            const double vx = 100.0 + step * 48.0;
            const double vy = 300.0 + (step / 10) * 140.0;
            const Rect vis{vx, vy, visW, visH};

            // Legacy path
            auto missL = std::vector<Rect>{vis};
            for (const Rect& c : legacyCache) missL = subtractRect(missL, c);
            if (!missL.empty()) {
                const auto r = PdfTileGeometry::computeRegion(pageW, pageH, vx, vy, visW, visH, p);
                legacyPixels += r.pixelWidth(p.tileDpi) * r.pixelHeight(p.tileDpi);
                ++legacyCalls;
                legacyCache.push_back({r.xUnits, r.yUnits, r.wUnits, r.hUnits});
                if (legacyCache.size() > 8) legacyCache.erase(legacyCache.begin());
            }

            // Strip path
            auto missS = std::vector<Rect>{vis};
            for (const Rect& c : stripCache) missS = subtractRect(missS, c);
            if (!missS.empty()) {
                double ux0 = missS[0].x, uy0 = missS[0].y;
                double ux1 = ux0 + missS[0].w, uy1 = uy0 + missS[0].h;
                for (size_t i = 1; i < missS.size(); ++i) {
                    ux0 = std::min(ux0, missS[i].x);
                    uy0 = std::min(uy0, missS[i].y);
                    ux1 = std::max(ux1, missS[i].x + missS[i].w);
                    uy1 = std::max(uy1, missS[i].y + missS[i].h);
                }
                const auto r = PdfTileGeometry::computeMissingStripRegion(
                    pageW, pageH, vx, vy, visW, visH, ux0, uy0, ux1 - ux0, uy1 - uy0, 1, 0, p);
                stripPixels += r.pixelWidth(p.tileDpi) * r.pixelHeight(p.tileDpi);
                ++stripCalls;
                stripCache.push_back({r.xUnits, r.yUnits, r.wUnits, r.hUnits});
                if (stripCache.size() > 16) stripCache.erase(stripCache.begin());
                // Verify coverage after insert
                auto after = std::vector<Rect>{vis};
                for (const Rect& c : stripCache) after = subtractRect(after, c);
                check(after.empty(), "strip insertion leaves zero uncovered visible area");
            }
        }
        check(stripPixels < legacyPixels * 0.70,
              "strip pan sweep rasterizes significantly fewer pixels than full-viewport overlap");
        std::cout << "Giant-pan 40-step sim: legacy=" << (legacyPixels / 1e6) << " MP ("
                  << legacyCalls << " calls), strip=" << (stripPixels / 1e6) << " MP ("
                  << stripCalls << " calls), reduction="
                  << ((1.0 - stripPixels / legacyPixels) * 100.0) << "%\n";
    }

    // 5. Verify precomputed Catmull-Rom basis weights match cubic polynomial exactly
    {
        static constexpr double kWeights[4][4] = {
            { -0.0703125,  0.8671875,  0.2265625, -0.0234375 },
            { -0.0625,     0.5625,     0.5625,    -0.0625    },
            { -0.0234375,  0.2265625,  0.8671875, -0.0703125 },
            {  0.0,        0.0,        1.0,        0.0       }
        };
        double maxErr = 0.0;
        for (int i = 0; i < 1000; ++i) {
            const double p0 = std::sin(i * 0.37) * 500.0;
            const double p1 = std::cos(i * 0.71) * 500.0;
            const double p2 = std::sin(i * 1.13) * 500.0;
            const double p3 = std::cos(i * 1.59) * 500.0;
            for (int s = 1; s <= 4; ++s) {
                const double t = s / 4.0, t2 = t * t, t3 = t2 * t;
                const double ref = 0.5 * (2.0 * p1 + (-p0 + p2) * t
                    + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t2
                    + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t3);
                const double got = kWeights[s - 1][0] * p0 + kWeights[s - 1][1] * p1
                                 + kWeights[s - 1][2] * p2 + kWeights[s - 1][3] * p3;
                maxErr = std::max(maxErr, std::abs(ref - got));
            }
        }
        check(maxErr < 1e-11, "Catmull-Rom precomputed basis matches cubic formula");
    }

    std::cout << "PdfTileGeometryStripTests: " << failures << " failures\n";
    return failures ? 1 : 0;
}
