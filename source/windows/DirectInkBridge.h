#pragma once

// ============================================================================
// DirectInkBridge - Windows DirectInk wet-ink overlay bridge
// ============================================================================
// Enabled by default on 64-bit Qt6 Windows builds (toggleable in Stylus
// Settings via QSettings "stylus/directInkEnabled", or overridden at launch
// via SPEEDYNOTE_DIRECTINK=0/1).
//
// Architecture:
// - Shares one D3D11 + DirectComposition target + IInkDesktopHost per top-level
//   HWND, with an independent child IDCompositionVisual2 + IInkPresenterDesktop
//   slot per visible DocumentViewport (supports Split View natively).
// - Automatically detects visible floating overlays above DocumentViewport
//   (ActionBarContainer, MissingPdfBanner, PdfSearchBar, ViewportScrollBar,
//   PageWheelPicker, TextBoxFormatBar, LinkObjectBar, etc.):
//     * Edge-docked strips (e.g. left ActionBarContainer, top MissingPdfBanner)
//       are geometrically excluded from the DirectInk visual bounds so even
//       zero-hover pen taps/drags go straight to Qt.
//     * Other floating overlays dynamically suppress DirectInk on pen hover
//       and resume when the pen returns to the canvas.
// - Uses ActivateCustomDrying() + InkSynchronizer with GdiFlush() + non-blocking
//   2-VSync EndDry() grace window for flicker-free wet->dry handoff.
// - Forwards barrel/side buttons and hardware tail eraser via UnprocessedInput
//   into Qt's QTabletEvent pipeline.
// - Detects DXGI device removal (sleep/wake, driver reset) and rebuilds cleanly.
// ============================================================================

#include <QColor>
#include <QObject>
#include <QPointF>
#include <QRect>
#include <QVector>

#include <functional>
#include <memory>

class QWidget;

struct DirectInkSample {
    QPointF viewportPosDips; ///< Position relative to DocumentViewport top-left (Qt logical pixels / DIPs)
    qreal pressure = 0.5;    ///< Hardware pressure in [0.0, 1.0]
    qint64 timestampMs = 0;  ///< Epoch milliseconds
};

struct DirectInkStrokeData {
    QVector<DirectInkSample> points;
    QColor color;
    bool isMarker = false;
};

struct DirectInkUnprocessedEvent {
    enum Type {
        Hover,
        Press,
        Move,
        Release
    };

    Type type = Hover;
    QPointF viewportPosDips; ///< Position relative to DocumentViewport top-left (Qt logical pixels / DIPs)
    qreal pressure = 0.5;    ///< Hardware pressure in [0.0, 1.0]
    float tiltX = 0.0f;
    float tiltY = 0.0f;
    bool isBarrel = false;   ///< Pen barrel/side button held
    bool isRight = false;    ///< Right button flag
    bool isMiddle = false;   ///< Secondary/middle side button held
    bool isEraser = false;   ///< Hardware tail eraser end active
};

struct DirectInkState {
    bool active = false;            ///< True when wet-ink interception should be enabled
    bool isMarker = false;          ///< True for Marker (fixed thickness, no pressure), false for Pen
    QColor penColor = Qt::black;    ///< Current stroke color (with alpha for Marker)
    qreal penThicknessDoc = 3.0;    ///< Base stroke thickness in document units
    qreal zoomLevel = 1.0;          ///< Current viewport zoom level
};

class DirectInkBridge : public QObject {
    Q_OBJECT

public:
    using DryStrokesCallback = std::function<void(const QVector<DirectInkStrokeData>&)>;
    using UnprocessedInputCallback = std::function<void(const DirectInkUnprocessedEvent&)>;

    /// Resolve effective enabled state: SPEEDYNOTE_DIRECTINK env var overrides
    /// QSettings("SpeedyNote","App") "stylus/directInkEnabled" (default: true).
    static bool isEnabledByDefaultOrEnv();

    /// True only when SPEEDYNOTE_DIRECTINK_HUD=1 is explicitly set.
    static bool isDiagnosticHudEnabled();

    explicit DirectInkBridge(QWidget* viewport,
                             DryStrokesCallback onDryStrokes,
                             UnprocessedInputCallback onUnprocessedInput = nullptr);
    ~DirectInkBridge() override;

    /// Synchronize active state, geometry/DPI, floating overlay exclusions, and
    /// pen/marker drawing attributes. Safe to call frequently.
    void syncState(const DirectInkState& state);

    /// Explicitly detach / deactivate (e.g., on viewport hide or destruction).
    void deactivate();

    /// Returns true if the underlying DirectInk slot is initialized and actively
    /// intercepting Pen input for this viewport.
    bool isActive() const;

    /// Returns true while a wet stylus stroke is currently in flight in DirectInk.
    bool isStrokeInFlight() const;

    /// Notify bridge that Qt saw a stylus hover move over the viewport (used to
    /// resume DirectInk promptly after pen leaves a floating overlay widget).
    void notifyQtStylusHover(const QPointF& viewportPosDips);

    /// Human-readable status for the opt-in on-canvas diagnostic badge.
    QString statusText() const;

    /// Total number of strokes successfully dried and handed off to DocumentViewport.
    int collectedStrokeCount() const;

    /// Increment collected stroke count (called by DocumentViewport on commit).
    void recordCommittedStrokes(int count);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
