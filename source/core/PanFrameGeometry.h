#pragma once

#include <QPoint>
#include <QRect>
#include <QSize>
#include <array>

// Physical-pixel mapping for a viewport-sized circular snapshot. A screen
// pixel (x,y) lives at (origin + (x,y)) modulo the storage dimensions.
// No padding, image copies or heap-allocated tile list is required.
namespace PanFrameGeometry {
inline int wrap(qint64 value, int extent)
{
    return extent > 0 ? int((value % extent + extent) % extent) : 0;
}

inline QPoint shiftedOrigin(QPoint origin, QPoint shift, QSize size)
{
    return {wrap(qint64(origin.x()) - shift.x(), size.width()),
            wrap(qint64(origin.y()) - shift.y(), size.height())};
}

struct Part { QRect screen; QRect storage; };
struct Layout {
    std::array<Part, 4> parts;
    int count = 0;
};

inline Layout layout(QSize size, QPoint origin)
{
    Layout result;
    if (size.isEmpty()) return result;
    origin = {wrap(origin.x(), size.width()), wrap(origin.y(), size.height())};
    const int widths[] = {size.width() - origin.x(), origin.x()};
    const int heights[] = {size.height() - origin.y(), origin.y()};
    for (int y = 0; y < 2; ++y) for (int x = 0; x < 2; ++x) {
        if (!widths[x] || !heights[y]) continue;
        result.parts[result.count++] = {
            QRect(x ? widths[0] : 0, y ? heights[0] : 0, widths[x], heights[y]),
            QRect(x ? 0 : origin.x(), y ? 0 : origin.y(), widths[x], heights[y])};
    }
    return result;
}
} // namespace PanFrameGeometry
