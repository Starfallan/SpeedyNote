#ifdef SPEEDYNOTE_HAS_DIRECTINK

#include "DirectInkBridge.h"
#include "InkPresenterDesktopCompat.h"

#include <QApplication>
#include <QDateTime>
#include <QDebug>
#include <QEvent>
#include <QHash>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QSettings>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <objbase.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Input.Inking.h>

namespace winrt_ink   = winrt::Windows::UI::Input::Inking;
namespace winrt_input = winrt::Windows::UI::Input;
namespace winrt_core  = winrt::Windows::UI::Core;
namespace winrt_ui    = winrt::Windows::UI;

namespace {

constexpr float kDirectInkPenTipSizeScale    = 0.55f;
constexpr float kDirectInkMarkerTipSizeScale = 1.0f;

bool verboseDirectInkLogging() {
    static const bool s_verbose = []() {
        const QByteArray raw = qgetenv("SPEEDYNOTE_DIRECTINK_LOG").trimmed().toLower();
        return (raw == "1" || raw == "true" || raw == "on" || raw == "yes");
    }();
    return s_verbose;
}

// ============================================================================
// Minimal COM helper implementations (IAgileObject + FTM, no WRL/ATL needed)
// ============================================================================

class CommitRequestHandler final : public IInkCommitRequestHandler, public IAgileObject {
public:
    explicit CommitRequestHandler(std::function<void()> onCommit)
        : m_onCommit(std::move(onCommit)) {
        CoCreateFreeThreadedMarshaler(static_cast<IInkCommitRequestHandler*>(this), m_ftm.put());
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IInkCommitRequestHandler_Compat)) {
            *ppv = static_cast<IInkCommitRequestHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IAgileObject))) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IMarshal)) && m_ftm) {
            return m_ftm->QueryInterface(riid, ppv);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (refs == 0) {
            delete this;
        }
        return refs;
    }

    HRESULT STDMETHODCALLTYPE OnCommitRequested() override {
        if (m_onCommit) {
            m_onCommit();
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{1};
    winrt::com_ptr<IUnknown> m_ftm;
    std::function<void()> m_onCommit;
};

class LambdaWorkItem final : public IInkHostWorkItem, public IAgileObject {
public:
    explicit LambdaWorkItem(std::function<void()> fn)
        : m_fn(std::move(fn)) {
        CoCreateFreeThreadedMarshaler(static_cast<IInkHostWorkItem*>(this), m_ftm.put());
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IInkHostWorkItem_Compat)) {
            *ppv = static_cast<IInkHostWorkItem*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IAgileObject))) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IMarshal)) && m_ftm) {
            return m_ftm->QueryInterface(riid, ppv);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (refs == 0) {
            delete this;
        }
        return refs;
    }

    HRESULT STDMETHODCALLTYPE Invoke() override {
        if (m_fn) {
            m_fn();
        }
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{1};
    winrt::com_ptr<IUnknown> m_ftm;
    std::function<void()> m_fn;
};

QString formatHr(HRESULT hr) {
    return QStringLiteral("0x%1").arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'));
}

// ============================================================================
// Floating Overlay Discovery (viewport-local DIP rects)
// ============================================================================
// Scans:
// 1) Visible direct child widgets of DocumentViewport (e.g. ActionBarButton,
//    TextBoxFormatBar, LinkObjectBar, InlineTextBoxEditor)
// 2) Visible higher-Z-order sibling widgets of DocumentViewport and its
//    ancestors inside the top-level window (e.g. ActionBarContainer,
//    PdfSearchBar, MissingPdfBanner, ViewportScrollBar, PageWheelPicker).
// Returns:
// - effectiveRect: viewport-local rect after trimming edge-docked strips
//   (left ActionBarContainer, top MissingPdfBanner) so even zero-hover taps
//   and drags on those strips bypass DirectInk completely.
// - hoverExclusionRects: remaining floating overlays inside effectiveRect
//   (in effectiveRect-local DIPs) that dynamically suppress DirectInk on hover.
// - overlayWidgets: list of observed overlay widgets for event-filter tracking.

struct OverlayLayout {
    QRect effectiveRect;               ///< Sub-rect of viewport (viewport-local DIPs)
    QVector<QRect> hoverExclusions;    ///< Remaining overlay rects (effectiveRect-local DIPs)
    QVector<QWidget*> watchedOverlays; ///< Floating sibling/child widgets to watch for show/hide/move
};

OverlayLayout computeOverlayLayout(QWidget* vp, QWidget* topWin) {
    OverlayLayout out;
    if (!vp || !topWin) return out;

    const QRect vpLocalRect = vp->rect();
    out.effectiveRect = vpLocalRect;
    if (vpLocalRect.isEmpty()) return out;

    QVector<QRect> rawOverlays;

    auto considerWidget = [&](QWidget* w) {
        if (!w || w == vp || w->isWindow()) return;
        // Skip transparent-for-mouse decorative widgets (e.g. DebugOverlay / non-interactive labels).
        if (w->testAttribute(Qt::WA_TransparentForMouseEvents)) return;
        out.watchedOverlays.append(w);
        if (!w->isVisible() || w->size().isEmpty()) return;

        // Map widget rect into viewport-local coordinates.
        const QPoint topLeftInVp = w->mapTo(topWin, QPoint(0, 0)) - vp->mapTo(topWin, QPoint(0, 0));
        const QRect rInVp(topLeftInVp, w->size());
        const QRect inter = rInVp.intersected(vpLocalRect);
        if (!inter.isEmpty()) {
            rawOverlays.append(inter);
        }
    };

    // 1. Direct children of DocumentViewport.
    for (QObject* childObj : vp->children()) {
        if (auto* childW = qobject_cast<QWidget*>(childObj)) {
            considerWidget(childW);
        }
    }

    // 2. Siblings above each ancestor of DocumentViewport up to topWin.
    QWidget* cur = vp;
    while (cur && cur != topWin) {
        QWidget* parent = cur->parentWidget();
        if (!parent) break;
        const QObjectList& siblings = parent->children();
        bool seenCur = false;
        for (QObject* sibObj : siblings) {
            if (sibObj == cur) {
                seenCur = true;
                continue;
            }
            if (!seenCur) continue; // Below `cur` in Z-order
            if (auto* sibW = qobject_cast<QWidget*>(sibObj)) {
                considerWidget(sibW);
            }
        }
        cur = parent;
    }

    // 3. Geometrically trim edge-docked strips (e.g., left ActionBarContainer
    //    and top MissingPdfBanner) so zero-hover pen taps & wheel drags work natively.
    int leftInset = 0;
    int topInset = 0;
    for (const QRect& r : rawOverlays) {
        // Left-docked vertical action bar strip (ActionBarContainer / PagePanelActionBar)
        if (r.left() <= 28 && r.width() <= 140 && r.height() >= 80) {
            leftInset = std::max(leftInset, r.right() + 6);
        }
        // Top-docked full/wide banner strip (MissingPdfBanner)
        if (r.top() <= 12 && r.height() <= 100 && r.width() >= vpLocalRect.width() / 2) {
            topInset = std::max(topInset, r.bottom() + 4);
        }
    }

    // Guard against degenerate insets if window is tiny.
    if (leftInset >= vpLocalRect.width() - 40) leftInset = 0;
    if (topInset >= vpLocalRect.height() - 40) topInset = 0;

    out.effectiveRect = vpLocalRect.adjusted(leftInset, topInset, 0, 0);

    // 4. Collect remaining overlays that still intersect effectiveRect for hover suppression.
    const QPoint origin = out.effectiveRect.topLeft();
    for (const QRect& r : rawOverlays) {
        const QRect rem = r.intersected(out.effectiveRect);
        if (!rem.isEmpty()) {
            out.hoverExclusions.append(rem.translated(-origin).adjusted(-6, -6, 6, 6));
        }
    }

    return out;
}

struct SlotConfig {
    bool active = false;
    bool isMarker = false;
    QRect visualRectInWindow;           ///< Active ink visual rect relative to top-level HWND (DIPs)
    QPoint visualInsetInViewport;       ///< Offset of visual top-left inside DocumentViewport (DIPs)
    float dpiScale = 1.0f;
    QColor penColor = Qt::black;
    float tipSizeDips = 2.0f;
    QVector<QRect> hoverExclusions;     ///< Remaining overlay rects in visual-local DIPs
};

class DirectInkSlot;

// ============================================================================
// DirectInkWindowHost - Shared D3D11 + DComp Target + InkDesktopHost per HWND
// ============================================================================
// Supports multiple simultaneous DirectInkSlots (e.g. Left & Right panes in
// Split View) by giving each slot its own child IDCompositionVisual2 under
// m_rootVisual and its own IInkPresenterDesktop on the shared ink host thread.

class DirectInkWindowHost : public std::enable_shared_from_this<DirectInkWindowHost> {
public:
    static std::shared_ptr<DirectInkWindowHost> acquire(HWND hwnd) {
        if (!hwnd) return nullptr;
        auto& map = hosts();
        auto it = map.find(hwnd);
        if (it != map.end()) {
            if (auto existing = it.value().lock()) {
                if (existing->isDeviceHealthy()) {
                    return existing;
                }
                qWarning() << "[DirectInk] Existing host device lost for HWND"
                           << reinterpret_cast<quintptr>(hwnd) << "- rebuilding";
                existing->shutdown();
            }
            map.erase(it);
        }
        auto host = std::shared_ptr<DirectInkWindowHost>(new DirectInkWindowHost(hwnd));
        if (!host->initialize()) {
            host->shutdown();
            return nullptr;
        }
        map.insert(hwnd, host);
        return host;
    }

    ~DirectInkWindowHost() {
        shutdown();
        auto& map = hosts();
        auto it = map.find(m_hwnd);
        if (it != map.end() && it.value().expired()) {
            map.erase(it);
        }
    }

    HWND hwnd() const { return m_hwnd; }

    bool isDeviceHealthy() const {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_d3dDevice || !m_dcompDevice) {
            return false;
        }
        const HRESULT reason = m_d3dDevice->GetDeviceRemovedReason();
        if (reason != S_OK) {
            return false;
        }
        return true;
    }

    bool createChildVisual(winrt::com_ptr<IDCompositionVisual2>& outVisual) {
        std::lock_guard<std::mutex> lock(m_dcompMutex);
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_dcompDevice || !m_rootVisual) {
            return false;
        }
        HRESULT hr = m_dcompDevice->CreateVisual(outVisual.put());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] CreateVisual(slot) failed:" << formatHr(hr);
            return false;
        }
        const D2D_RECT_F emptyClip{0.0f, 0.0f, 0.0f, 0.0f};
        outVisual->SetClip(emptyClip);
        hr = m_rootVisual->AddVisual(outVisual.get(), TRUE, nullptr);
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] AddVisual(slot) failed:" << formatHr(hr);
            outVisual = nullptr;
            return false;
        }
        m_dcompDevice->Commit();
        return true;
    }

    void removeChildVisual(IDCompositionVisual2* visual) {
        if (!visual) return;
        std::lock_guard<std::mutex> lock(m_dcompMutex);
        if (m_rootVisual) {
            m_rootVisual->RemoveVisual(visual);
        }
        if (m_dcompDevice) {
            m_dcompDevice->Commit();
        }
    }

    void updateChildVisualGeometry(IDCompositionVisual2* visual,
                                   float offsetXPx, float offsetYPx,
                                   float clipWPx, float clipHPx) {
        if (!visual) return;
        std::lock_guard<std::mutex> lock(m_dcompMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) return;
        visual->SetOffsetX(offsetXPx);
        visual->SetOffsetY(offsetYPx);
        const D2D_RECT_F clipRect{0.0f, 0.0f, clipWPx, clipHPx};
        visual->SetClip(clipRect);
    }

    void commitDComp() {
        std::lock_guard<std::mutex> lock(m_dcompMutex);
        if (m_dcompDevice) {
            const HRESULT hr = m_dcompDevice->Commit();
            // 0x88980801 = DCOMPOSITION_ERROR_SURFACE_BEING_RENDERED
            if (FAILED(hr) && static_cast<quint32>(hr) != 0x88980801u) {
                qWarning() << "[DirectInk] DComp Commit failed:" << formatHr(hr);
            }
        }
    }

    IDCompositionDesktopDevice* dcompDeviceRaw() const { return m_dcompDevice.get(); }
    IInkDesktopHost* inkDesktopHostRaw() const { return m_inkDesktopHost.get(); }

    HRESULT queueOnInkThread(std::function<void()> fn) {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_inkDesktopHost) {
            return E_POINTER;
        }
        winrt::com_ptr<IInkHostWorkItem> item;
        item.attach(new LambdaWorkItem(std::move(fn)));
        return m_inkDesktopHost->QueueWorkItem(item.get());
    }

private:
    static QHash<HWND, std::weak_ptr<DirectInkWindowHost>>& hosts() {
        static QHash<HWND, std::weak_ptr<DirectInkWindowHost>> s_hosts;
        return s_hosts;
    }

    explicit DirectInkWindowHost(HWND hwnd)
        : m_hwnd(hwnd) {}

    bool initialize() {
        qInfo() << "[DirectInk] Initializing DirectInkWindowHost for HWND"
                << reinterpret_cast<quintptr>(m_hwnd);

        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL featureLevel{};
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            nullptr, 0, D3D11_SDK_VERSION,
            m_d3dDevice.put(), &featureLevel, nullptr);
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] Hardware D3D11CreateDevice failed:" << formatHr(hr)
                       << "- trying WARP fallback";
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                nullptr, 0, D3D11_SDK_VERSION,
                m_d3dDevice.put(), &featureLevel, nullptr);
        }
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] D3D11CreateDevice failed:" << formatHr(hr);
            return false;
        }

        hr = m_d3dDevice->QueryInterface(__uuidof(IDXGIDevice), m_dxgiDevice.put_void());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] QueryInterface(IDXGIDevice) failed:" << formatHr(hr);
            return false;
        }

        hr = DCompositionCreateDevice2(
            m_dxgiDevice.get(),
            __uuidof(IDCompositionDesktopDevice),
            m_dcompDevice.put_void());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] DCompositionCreateDevice2 failed:" << formatHr(hr);
            return false;
        }

        hr = m_dcompDevice->CreateTargetForHwnd(m_hwnd, TRUE, m_dcompTarget.put());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] CreateTargetForHwnd failed:" << formatHr(hr);
            return false;
        }

        hr = m_dcompDevice->CreateVisual(m_rootVisual.put());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] CreateVisual(root) failed:" << formatHr(hr);
            return false;
        }

        hr = m_dcompTarget->SetRoot(m_rootVisual.get());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] SetRoot failed:" << formatHr(hr);
            return false;
        }
        commitDComp();

        hr = CoCreateInstance(
            CLSID_InkDesktopHost_Compat,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IInkDesktopHost_Compat,
            m_inkDesktopHost.put_void());
        if (FAILED(hr)) {
            qWarning() << "[DirectInk] CoCreateInstance(InkDesktopHost) failed:" << formatHr(hr);
            return false;
        }

        return true;
    }

    void shutdown() {
        if (m_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_dcompMutex);
            if (m_dcompTarget) {
                m_dcompTarget->SetRoot(nullptr);
            }
            if (m_dcompDevice) {
                m_dcompDevice->Commit();
            }
            m_rootVisual = nullptr;
            m_dcompTarget = nullptr;
            m_dcompDevice = nullptr;
        }
        m_inkDesktopHost = nullptr;
        m_dxgiDevice = nullptr;
        m_d3dDevice = nullptr;
    }

    HWND m_hwnd = nullptr;
    std::atomic<bool> m_shuttingDown{false};
    std::mutex m_dcompMutex;
    winrt::com_ptr<ID3D11Device> m_d3dDevice;
    winrt::com_ptr<IDXGIDevice> m_dxgiDevice;
    winrt::com_ptr<IDCompositionDesktopDevice> m_dcompDevice;
    winrt::com_ptr<IDCompositionTarget> m_dcompTarget;
    winrt::com_ptr<IDCompositionVisual2> m_rootVisual;
    winrt::com_ptr<IInkDesktopHost> m_inkDesktopHost;
};

// ============================================================================
// DirectInkSlot - Per-DocumentViewport child visual + InkPresenterDesktop
// ============================================================================

class DirectInkSlot : public std::enable_shared_from_this<DirectInkSlot> {
public:
    static std::shared_ptr<DirectInkSlot> create(
        std::shared_ptr<DirectInkWindowHost> host,
        QObject* owner,
        DirectInkBridge::DryStrokesCallback dryCb,
        DirectInkBridge::UnprocessedInputCallback unprocessedCb,
        std::atomic<bool>* inFlightFlag)
    {
        if (!host) return nullptr;
        auto slot = std::shared_ptr<DirectInkSlot>(
            new DirectInkSlot(std::move(host), owner, std::move(dryCb),
                              std::move(unprocessedCb), inFlightFlag));
        if (!slot->initialize()) {
            slot->shutdown();
            return nullptr;
        }
        return slot;
    }

    ~DirectInkSlot() {
        shutdown();
    }

    bool isReady() const { return m_inkReady.load(std::memory_order_acquire); }
    bool isDeviceHealthy() const { return m_host && m_host->isDeviceHealthy(); }
    int rawCollectedCount() const { return m_rawCollectedCount.load(std::memory_order_acquire); }

    QString lastError() const {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        return m_lastError;
    }

    void applyConfig(const SlotConfig& cfg) {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_host) return;

        {
            std::lock_guard<std::mutex> lock(m_configMutex);
            m_latestConfig = cfg;
        }

        if (!cfg.active && m_inFlightFlag) {
            m_inFlightFlag->store(false, std::memory_order_release);
        }

        if (!m_configFlushQueued.exchange(true, std::memory_order_acq_rel)) {
            auto self = shared_from_this();
            m_host->queueOnInkThread([self]() {
                self->flushConfigOnInkThread();
            });
        }
    }

    void clearHoverOverlaySuppression() {
        if (!m_hoverOverlaySuppressed.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_host) return;
        if (!m_configFlushQueued.exchange(true, std::memory_order_acq_rel)) {
            auto self = shared_from_this();
            m_host->queueOnInkThread([self]() {
                self->flushConfigOnInkThread();
            });
        }
    }

    void shutdown() {
        if (m_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_ownerMutex);
            m_owner = nullptr;
            m_dryCallback = nullptr;
            m_unprocessedCallback = nullptr;
            m_inFlightFlag = nullptr;
        }

        if (m_host && m_inkReady.load(std::memory_order_acquire)) {
            auto doneMutex = std::make_shared<std::mutex>();
            auto doneCv = std::make_shared<std::condition_variable>();
            auto doneFlag = std::make_shared<bool>(false);

            const HRESULT hr = m_host->queueOnInkThread([this, doneMutex, doneCv, doneFlag]() {
                shutdownOnInkThread();
                {
                    std::lock_guard<std::mutex> lock(*doneMutex);
                    *doneFlag = true;
                }
                doneCv->notify_one();
            });
            if (SUCCEEDED(hr)) {
                std::unique_lock<std::mutex> lock(*doneMutex);
                doneCv->wait_for(lock, std::chrono::milliseconds(500), [&]() { return *doneFlag; });
            }
        }

        if (m_host && m_inkVisual) {
            m_host->removeChildVisual(m_inkVisual.get());
        }
        m_inkVisual = nullptr;
        m_host.reset();
    }

private:
    DirectInkSlot(std::shared_ptr<DirectInkWindowHost> host,
                  QObject* owner,
                  DirectInkBridge::DryStrokesCallback dryCb,
                  DirectInkBridge::UnprocessedInputCallback unprocessedCb,
                  std::atomic<bool>* inFlightFlag)
        : m_host(std::move(host))
        , m_owner(owner)
        , m_dryCallback(std::move(dryCb))
        , m_unprocessedCallback(std::move(unprocessedCb))
        , m_inFlightFlag(inFlightFlag) {}

    bool initialize() {
        if (!m_host->createChildVisual(m_inkVisual)) {
            setError(QStringLiteral("CreateChildVisual failed"));
            return false;
        }
        auto self = shared_from_this();
        const HRESULT hr = m_host->queueOnInkThread([self]() {
            self->initializeOnInkThread();
        });
        if (FAILED(hr)) {
            setError(QStringLiteral("QueueWorkItem ") + formatHr(hr));
            qWarning() << "[DirectInk] Slot QueueWorkItem(init) failed:" << formatHr(hr);
            return false;
        }
        return true;
    }

    void initializeOnInkThread() {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_host || !m_inkVisual) {
            return;
        }
        IInkDesktopHost* desktopHost = m_host->inkDesktopHostRaw();
        IDCompositionDesktopDevice* dcompDev = m_host->dcompDeviceRaw();
        if (!desktopHost || !dcompDev) return;

        HRESULT hr = desktopHost->CreateInkPresenter(
            IID_IInkPresenterDesktop_Compat,
            m_presenterDesktop.put_void());
        if (FAILED(hr)) {
            setError(QStringLiteral("CreateInkPresenter ") + formatHr(hr));
            qWarning() << "[DirectInk] CreateInkPresenter failed:" << formatHr(hr);
            return;
        }

        hr = m_presenterDesktop->QueryInterface(
            winrt::guid_of<winrt_ink::InkPresenter>(),
            winrt::put_abi(m_presenter));
        if (FAILED(hr) || !m_presenter) {
            setError(QStringLiteral("QI(InkPresenter) ") + formatHr(hr));
            qWarning() << "[DirectInk] QueryInterface(WinRT InkPresenter) failed:" << formatHr(hr);
            return;
        }

        try {
            m_synchronizer = m_presenter.ActivateCustomDrying();
            if (!m_synchronizer) {
                setError(QStringLiteral("ActivateCustomDrying null"));
                qWarning() << "[DirectInk] ActivateCustomDrying returned null";
                return;
            }

            auto weakSelf = weak_from_this();
            m_commitHandler.attach(new CommitRequestHandler([weakSelf]() {
                if (auto self = weakSelf.lock()) {
                    if (self->m_host) self->m_host->commitDComp();
                }
            }));
            m_presenterDesktop->SetCommitRequestHandler(m_commitHandler.get());

            hr = m_presenterDesktop->SetRootVisual(m_inkVisual.get(), dcompDev);
            if (FAILED(hr)) {
                setError(QStringLiteral("SetRootVisual ") + formatHr(hr));
                qWarning() << "[DirectInk] SetRootVisual(dcompDevice) failed:" << formatHr(hr);
                return;
            }
            m_presenterDesktop->SetSize(1.0f, 1.0f);

            m_presenter.InputDeviceTypes(winrt_core::CoreInputDeviceTypes::None);
            m_presenter.InputProcessingConfiguration().Mode(
                winrt_ink::InkInputProcessingMode::None);

            auto strokeInput = m_presenter.StrokeInput();
            m_strokeStartedToken = strokeInput.StrokeStarted(
                [weakSelf](const winrt_ink::InkStrokeInput&, const winrt_core::PointerEventArgs&) {
                    if (verboseDirectInkLogging()) qInfo() << "[DirectInk] StrokeStarted";
                    if (auto self = weakSelf.lock()) self->setInFlight(true);
                });
            m_strokeEndedToken = strokeInput.StrokeEnded(
                [weakSelf](const winrt_ink::InkStrokeInput&, const winrt_core::PointerEventArgs&) {
                    if (verboseDirectInkLogging()) qInfo() << "[DirectInk] StrokeEnded";
                    if (auto self = weakSelf.lock()) self->setInFlight(false);
                });
            m_strokeCanceledToken = strokeInput.StrokeCanceled(
                [weakSelf](const winrt_ink::InkStrokeInput&, const winrt_core::PointerEventArgs&) {
                    if (verboseDirectInkLogging()) qInfo() << "[DirectInk] StrokeCanceled";
                    if (auto self = weakSelf.lock()) self->setInFlight(false);
                });

            m_strokesCollectedToken = m_presenter.StrokesCollected(
                [weakSelf](const winrt_ink::InkPresenter&,
                           const winrt_ink::InkStrokesCollectedEventArgs&) {
                    if (auto self = weakSelf.lock()) self->onStrokesCollectedOnInkThread();
                });

            auto unprocessed = m_presenter.UnprocessedInput();
            m_unprocessedHoveredToken = unprocessed.PointerHovered(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) {
                        self->onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Hover, args);
                    }
                });
            m_unprocessedExitedToken = unprocessed.PointerExited(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) self->onUnprocessedExitedOnInkThread(args);
                });
            m_unprocessedPressedToken = unprocessed.PointerPressed(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) {
                        self->onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Press, args);
                    }
                });
            m_unprocessedMovedToken = unprocessed.PointerMoved(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) {
                        self->onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Move, args);
                    }
                });
            m_unprocessedReleasedToken = unprocessed.PointerReleased(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) {
                        self->onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Release, args);
                    }
                });
            m_unprocessedLostToken = unprocessed.PointerLost(
                [weakSelf](const winrt_ink::InkUnprocessedInput&,
                           const winrt_core::PointerEventArgs& args) {
                    if (auto self = weakSelf.lock()) {
                        self->onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Release, args);
                    }
                });

            m_inkReady.store(true, std::memory_order_release);
            qInfo() << "[DirectInk] Slot initialized (Custom Drying + UnprocessedInput active)";
            flushConfigOnInkThread();
        } catch (const winrt::hresult_error& e) {
            setError(QStringLiteral("WinRT init ") + formatHr(e.code()));
            qWarning() << "[DirectInk] Slot WinRT setup failed:"
                       << formatHr(e.code())
                       << QString::fromWCharArray(e.message().c_str());
        }
    }

    DirectInkUnprocessedEvent extractUnprocessedEvent(DirectInkUnprocessedEvent::Type type,
                                                      const winrt_core::PointerEventArgs& args,
                                                      QPointF* outVisualLocalDips = nullptr) const {
        DirectInkUnprocessedEvent ev;
        ev.type = type;
        const float invScale = 1.0f / std::max(0.5f, m_activeDpiScale.load(std::memory_order_acquire));
        const QPoint inset = m_activeVisualInset;
        try {
            const auto pt = args.CurrentPoint();
            const auto pos = pt.Position();
            const QPointF localDips(pos.X * invScale, pos.Y * invScale);
            if (outVisualLocalDips) *outVisualLocalDips = localDips;
            ev.viewportPosDips = localDips + QPointF(inset);
            const auto props = pt.Properties();
            ev.pressure = static_cast<qreal>(props.Pressure());
            ev.tiltX = props.XTilt();
            ev.tiltY = props.YTilt();
            ev.isBarrel = props.IsBarrelButtonPressed();
            ev.isRight = props.IsRightButtonPressed();
            ev.isMiddle = props.IsMiddleButtonPressed();
            ev.isEraser = props.IsEraser();
        } catch (const winrt::hresult_error&) {
        }
        return ev;
    }

    bool isPointInHoverExclusions(const QPointF& visualLocalDips) const {
        const QPoint pt = visualLocalDips.toPoint();
        for (const QRect& r : m_inkThreadHoverExclusions) {
            if (r.contains(pt)) return true;
        }
        return false;
    }

    void dispatchUnprocessedToUi(const DirectInkUnprocessedEvent& ev) {
        QPointer<QObject> ownerGuard;
        DirectInkBridge::UnprocessedInputCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_ownerMutex);
            ownerGuard = m_owner;
            cb = m_unprocessedCallback;
        }
        if (!ownerGuard || !cb) return;

        QMetaObject::invokeMethod(
            ownerGuard.data(),
            [ownerGuard, cb = std::move(cb), ev]() {
                if (ownerGuard && cb) cb(ev);
            },
            Qt::QueuedConnection);
    }

    void onUnprocessedPointerOnInkThread(DirectInkUnprocessedEvent::Type type,
                                         const winrt_core::PointerEventArgs& args) {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_presenter) return;

        QPointF visualLocalDips;
        DirectInkUnprocessedEvent ev = extractUnprocessedEvent(type, args, &visualLocalDips);

        if (type == DirectInkUnprocessedEvent::Hover) {
            // If pen hovers over any floating overlay (PdfSearchBar, TextBoxFormatBar,
            // ViewportScrollBar, etc.), temporarily release DirectInk capture so the
            // user can tap/drag that Qt widget natively. Qt's tabletEvent hover move
            // resumes DirectInk once the pen returns to the canvas.
            if (!m_unprocessedContactDown && isPointInHoverExclusions(visualLocalDips)) {
                if (!m_hoverOverlaySuppressed.exchange(true, std::memory_order_acq_rel)) {
                    try {
                        m_presenter.InputDeviceTypes(winrt_core::CoreInputDeviceTypes::None);
                        m_presenter.InputProcessingConfiguration().Mode(
                            winrt_ink::InkInputProcessingMode::None);
                    } catch (...) {
                    }
                    if (verboseDirectInkLogging()) {
                        qInfo() << "[DirectInk] Hover entered overlay -> paused for Qt widget";
                    }
                }
                return;
            }

            if (ev.isEraser != m_tailEraserOverride) {
                m_tailEraserOverride = ev.isEraser;
                try {
                    if (m_tailEraserOverride) {
                        m_presenter.InputProcessingConfiguration().Mode(
                            winrt_ink::InkInputProcessingMode::None);
                    } else if (m_configActiveOnInkThread) {
                        m_presenter.InputProcessingConfiguration().Mode(
                            winrt_ink::InkInputProcessingMode::Inking);
                    }
                } catch (...) {
                }
            }

            const bool hasModifier = ev.isBarrel || ev.isRight || ev.isMiddle || ev.isEraser;
            if (!hasModifier && !m_lastHoverHadModifier) {
                return;
            }
            m_lastHoverHadModifier = hasModifier;
            dispatchUnprocessedToUi(ev);
            return;
        }

        if (type == DirectInkUnprocessedEvent::Press) {
            m_unprocessedContactDown = true;
            m_lastHoverHadModifier = ev.isBarrel || ev.isRight || ev.isMiddle || ev.isEraser;
            if (verboseDirectInkLogging()) {
                qInfo() << "[DirectInk] Unprocessed Press barrel=" << ev.isBarrel
                        << "right=" << ev.isRight << "middle=" << ev.isMiddle
                        << "eraser=" << ev.isEraser << "pos=" << ev.viewportPosDips;
            }
            dispatchUnprocessedToUi(ev);
            return;
        }

        if (type == DirectInkUnprocessedEvent::Move) {
            if (!m_unprocessedContactDown) return;
            m_lastHoverHadModifier = ev.isBarrel || ev.isRight || ev.isMiddle || ev.isEraser;
            dispatchUnprocessedToUi(ev);
            return;
        }

        // Release / PointerLost
        if (!m_unprocessedContactDown) return;
        m_unprocessedContactDown = false;
        m_lastHoverHadModifier = ev.isBarrel || ev.isRight || ev.isMiddle || ev.isEraser;
        dispatchUnprocessedToUi(ev);

        if (m_deferredDisablePending) {
            m_deferredDisablePending = false;
            flushConfigOnInkThread();
        }
    }

    void onUnprocessedExitedOnInkThread(const winrt_core::PointerEventArgs& args) {
        if (m_shuttingDown.load(std::memory_order_acquire)) return;

        if (m_tailEraserOverride) {
            m_tailEraserOverride = false;
            if (m_presenter && m_configActiveOnInkThread &&
                !m_hoverOverlaySuppressed.load(std::memory_order_acquire)) {
                try {
                    m_presenter.InputProcessingConfiguration().Mode(
                        winrt_ink::InkInputProcessingMode::Inking);
                } catch (...) {
                }
            }
        }

        if (m_lastHoverHadModifier && !m_unprocessedContactDown) {
            m_lastHoverHadModifier = false;
            DirectInkUnprocessedEvent ev = extractUnprocessedEvent(
                DirectInkUnprocessedEvent::Hover, args);
            ev.isBarrel = false;
            ev.isRight = false;
            ev.isMiddle = false;
            ev.isEraser = false;
            dispatchUnprocessedToUi(ev);
        }
    }

    void flushConfigOnInkThread() {
        m_configFlushQueued.store(false, std::memory_order_release);

        if (m_shuttingDown.load(std::memory_order_acquire) ||
            !m_inkReady.load(std::memory_order_acquire) ||
            !m_presenter || !m_presenterDesktop || !m_inkVisual || !m_host) {
            return;
        }

        SlotConfig cfg;
        {
            std::lock_guard<std::mutex> lock(m_configMutex);
            cfg = m_latestConfig;
        }

        const bool effectiveActive = cfg.active && !m_hoverOverlaySuppressed.load(std::memory_order_acquire);

        if (!effectiveActive && m_unprocessedContactDown) {
            m_configActiveOnInkThread = false;
            m_deferredDisablePending = true;
            try {
                m_presenter.InputProcessingConfiguration().Mode(
                    winrt_ink::InkInputProcessingMode::None);
            } catch (...) {
            }
            return;
        }
        m_deferredDisablePending = false;
        m_configActiveOnInkThread = effectiveActive;
        m_inkThreadHoverExclusions = cfg.hoverExclusions;
        m_activeVisualInset = cfg.visualInsetInViewport;

        const float widthDips  = effectiveActive ? std::max(1.0f, static_cast<float>(cfg.visualRectInWindow.width()))  : 1.0f;
        const float heightDips = effectiveActive ? std::max(1.0f, static_cast<float>(cfg.visualRectInWindow.height())) : 1.0f;
        const float scale      = cfg.dpiScale > 0.0f ? cfg.dpiScale : 1.0f;
        const float offsetXPx  = effectiveActive ? static_cast<float>(cfg.visualRectInWindow.x()) * scale : 0.0f;
        const float offsetYPx  = effectiveActive ? static_cast<float>(cfg.visualRectInWindow.y()) * scale : 0.0f;
        const float widthPx    = effectiveActive ? std::max(1.0f, widthDips * scale)  : 1.0f;
        const float heightPx   = effectiveActive ? std::max(1.0f, heightDips * scale) : 1.0f;
        const float clipWPx    = effectiveActive ? widthPx  : 0.0f;
        const float clipHPx    = effectiveActive ? heightPx : 0.0f;

        m_activeDpiScale.store(scale, std::memory_order_release);
        m_activeIsMarker.store(cfg.isMarker, std::memory_order_release);

        try {
            m_host->updateChildVisualGeometry(m_inkVisual.get(), offsetXPx, offsetYPx, clipWPx, clipHPx);

            if (effectiveActive) {
                m_presenterDesktop->SetSize(widthPx, heightPx);

                auto attrs = m_presenter.CopyDefaultDrawingAttributes();
                attrs.Color(winrt_ui::Color{
                    static_cast<uint8_t>(cfg.penColor.alpha()),
                    static_cast<uint8_t>(cfg.penColor.red()),
                    static_cast<uint8_t>(cfg.penColor.green()),
                    static_cast<uint8_t>(cfg.penColor.blue())
                });
                const float clampedTipPx = std::clamp(cfg.tipSizeDips * scale, 1.0f, 400.0f);
                attrs.Size(winrt::Windows::Foundation::Size{clampedTipPx, clampedTipPx});
                attrs.PenTip(winrt_ink::PenTipShape::Circle);
                attrs.FitToCurve(true);
                attrs.IgnorePressure(cfg.isMarker);
                attrs.DrawAsHighlighter(false);
                m_presenter.UpdateDefaultDrawingAttributes(attrs);

                static const bool s_allowMouse = (qgetenv("SPEEDYNOTE_DIRECTINK_MOUSE").trimmed() == "1");
                auto deviceTypes = winrt_core::CoreInputDeviceTypes::Pen;
                if (s_allowMouse) {
                    deviceTypes |= winrt_core::CoreInputDeviceTypes::Mouse;
                }
                m_presenter.InputDeviceTypes(deviceTypes);
                auto inputCfg = m_presenter.InputProcessingConfiguration();
                inputCfg.Mode(m_tailEraserOverride
                    ? winrt_ink::InkInputProcessingMode::None
                    : winrt_ink::InkInputProcessingMode::Inking);
                inputCfg.RightDragAction(winrt_ink::InkInputRightDragAction::LeaveUnprocessed);
                if (verboseDirectInkLogging()) {
                    qInfo() << "[DirectInk] Slot ACTIVE" << (cfg.isMarker ? "Marker" : "Pen")
                            << "winRect=" << cfg.visualRectInWindow
                            << "inset=" << cfg.visualInsetInViewport
                            << "hoverExcl=" << cfg.hoverExclusions.size()
                            << "dpiScale=" << scale;
                }
            } else {
                m_tailEraserOverride = false;
                m_lastHoverHadModifier = false;
                m_presenter.InputDeviceTypes(winrt_core::CoreInputDeviceTypes::None);
                m_presenter.InputProcessingConfiguration().Mode(
                    winrt_ink::InkInputProcessingMode::None);
                setInFlight(false);
            }

            m_host->commitDComp();
        } catch (const winrt::hresult_error& e) {
            qWarning() << "[DirectInk] flushConfigOnInkThread WinRT error:"
                       << formatHr(e.code())
                       << QString::fromWCharArray(e.message().c_str());
        }
    }

    void setInFlight(bool inFlight) {
        std::lock_guard<std::mutex> lock(m_ownerMutex);
        if (m_inFlightFlag) {
            m_inFlightFlag->store(inFlight, std::memory_order_release);
        }
    }

    void onStrokesCollectedOnInkThread() {
        if (m_shuttingDown.load(std::memory_order_acquire) || !m_synchronizer) {
            return;
        }

        if (m_dryInProgress.exchange(true, std::memory_order_acq_rel)) {
            m_moreStrokesPending.store(true, std::memory_order_release);
            return;
        }

        QVector<DirectInkStrokeData> extracted;
        const char* step = "BeginDry";
        bool beganDry = false;
        const bool isMarkerBatch = m_activeIsMarker.load(std::memory_order_acquire);
        const float invScale = 1.0f / std::max(0.5f, m_activeDpiScale.load(std::memory_order_acquire));
        const QPointF insetF(m_activeVisualInset);

        try {
            auto dryStrokes = m_synchronizer.BeginDry();
            beganDry = true;
            step = "Size";
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

            const uint32_t strokeCount = dryStrokes ? dryStrokes.Size() : 0u;
            m_rawCollectedCount.fetch_add(static_cast<int>(strokeCount), std::memory_order_acq_rel);
            extracted.reserve(static_cast<int>(strokeCount));

            for (uint32_t i = 0; i < strokeCount; ++i) {
                step = "GetAt(stroke)";
                auto stroke = dryStrokes.GetAt(i);

                DirectInkStrokeData data;
                data.isMarker = isMarkerBatch;
                step = "DrawingAttributes";
                auto attrs = stroke.DrawingAttributes();
                const auto c = attrs.Color();
                data.color = QColor(c.R, c.G, c.B, c.A);

                step = "GetInkPoints";
                auto inkPoints = stroke.GetInkPoints();
                const uint32_t ptCount = inkPoints ? inkPoints.Size() : 0u;
                if (ptCount == 0) continue;

                data.points.reserve(static_cast<int>(ptCount));
                const uint64_t lastTsUs = inkPoints.GetAt(ptCount - 1).Timestamp();
                for (uint32_t j = 0; j < ptCount; ++j) {
                    const auto ipt = inkPoints.GetAt(j);
                    const auto pos = ipt.Position();
                    DirectInkSample sample;
                    // Convert visual-local physical pixels -> viewport-local DIPs,
                    // adding back any edge-strip inset (e.g. left ActionBarContainer).
                    sample.viewportPosDips = QPointF(pos.X * invScale, pos.Y * invScale) + insetF;
                    sample.pressure = static_cast<qreal>(ipt.Pressure());
                    const uint64_t tsUs = ipt.Timestamp();
                    if (tsUs > 0ULL && lastTsUs >= tsUs) {
                        const qint64 deltaMs = static_cast<qint64>((lastTsUs - tsUs) / 1000ULL);
                        sample.timestampMs = nowMs - deltaMs;
                    } else {
                        sample.timestampMs = nowMs;
                    }
                    data.points.append(sample);
                }

                if (!data.points.isEmpty()) {
                    extracted.append(std::move(data));
                }
            }
        } catch (const winrt::hresult_error& e) {
            qWarning() << "[DirectInk] BeginDry/extract failed at step" << step << ":"
                       << formatHr(e.code())
                       << QString::fromWCharArray(e.message().c_str());
            if (beganDry) {
                finishDryOnInkThread();
            } else {
                m_dryInProgress.store(false, std::memory_order_release);
            }
            return;
        }

        setInFlight(false);

        QPointer<QObject> ownerGuard;
        DirectInkBridge::DryStrokesCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_ownerMutex);
            ownerGuard = m_owner;
            cb = m_dryCallback;
        }

        if (!ownerGuard || !cb || extracted.isEmpty()) {
            finishDryOnInkThread();
            return;
        }

        const int dryHoldMs = isMarkerBatch ? 18 : 34;
        auto weakSelf = weak_from_this();
        QMetaObject::invokeMethod(
            ownerGuard.data(),
            [weakSelf, ownerGuard, cb = std::move(cb), strokes = std::move(extracted), dryHoldMs]() {
                if (ownerGuard && cb) {
                    cb(strokes);
                    GdiFlush();
                }
                QTimer::singleShot(dryHoldMs, qApp, [weakSelf]() {
                    if (auto self = weakSelf.lock()) {
                        if (self->m_host) {
                            self->m_host->queueOnInkThread([weakSelf]() {
                                if (auto s = weakSelf.lock()) {
                                    s->finishDryOnInkThread();
                                }
                            });
                        }
                    }
                });
            },
            Qt::QueuedConnection);
    }

    void finishDryOnInkThread() {
        try {
            if (m_synchronizer) {
                m_synchronizer.EndDry();
            }
            if (m_host) {
                m_host->commitDComp();
            }
        } catch (const winrt::hresult_error& e) {
            qWarning() << "[DirectInk] EndDry failed:"
                       << formatHr(e.code())
                       << QString::fromWCharArray(e.message().c_str());
        }

        m_dryInProgress.store(false, std::memory_order_release);

        if (!m_shuttingDown.load(std::memory_order_acquire) &&
            m_moreStrokesPending.exchange(false, std::memory_order_acq_rel)) {
            onStrokesCollectedOnInkThread();
        }
    }

    void shutdownOnInkThread() {
        if (m_presenter) {
            try {
                if (m_strokesCollectedToken) {
                    m_presenter.StrokesCollected(m_strokesCollectedToken);
                    m_strokesCollectedToken = {};
                }
                auto strokeInput = m_presenter.StrokeInput();
                if (m_strokeStartedToken)  { strokeInput.StrokeStarted(m_strokeStartedToken);   m_strokeStartedToken = {}; }
                if (m_strokeEndedToken)    { strokeInput.StrokeEnded(m_strokeEndedToken);       m_strokeEndedToken = {}; }
                if (m_strokeCanceledToken) { strokeInput.StrokeCanceled(m_strokeCanceledToken); m_strokeCanceledToken = {}; }

                auto unprocessed = m_presenter.UnprocessedInput();
                if (m_unprocessedHoveredToken)  { unprocessed.PointerHovered(m_unprocessedHoveredToken);   m_unprocessedHoveredToken = {}; }
                if (m_unprocessedExitedToken)   { unprocessed.PointerExited(m_unprocessedExitedToken);     m_unprocessedExitedToken = {}; }
                if (m_unprocessedPressedToken)  { unprocessed.PointerPressed(m_unprocessedPressedToken);   m_unprocessedPressedToken = {}; }
                if (m_unprocessedMovedToken)    { unprocessed.PointerMoved(m_unprocessedMovedToken);       m_unprocessedMovedToken = {}; }
                if (m_unprocessedReleasedToken) { unprocessed.PointerReleased(m_unprocessedReleasedToken); m_unprocessedReleasedToken = {}; }
                if (m_unprocessedLostToken)     { unprocessed.PointerLost(m_unprocessedLostToken);         m_unprocessedLostToken = {}; }

                m_presenter.InputDeviceTypes(winrt_core::CoreInputDeviceTypes::None);
            } catch (...) {
            }
        }
        if (m_presenterDesktop) {
            m_presenterDesktop->SetCommitRequestHandler(nullptr);
            m_presenterDesktop->SetRootVisual(nullptr, nullptr);
        }

        m_synchronizer = nullptr;
        m_presenter = nullptr;
        m_commitHandler = nullptr;
        m_presenterDesktop = nullptr;
        m_inkReady.store(false, std::memory_order_release);
    }

    void setError(const QString& err) {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = err;
    }

    std::shared_ptr<DirectInkWindowHost> m_host;
    winrt::com_ptr<IDCompositionVisual2> m_inkVisual;

    std::atomic<bool> m_inkReady{false};
    std::atomic<bool> m_shuttingDown{false};
    std::atomic<float> m_activeDpiScale{1.0f};
    std::atomic<bool> m_activeIsMarker{false};
    std::atomic<bool> m_hoverOverlaySuppressed{false};
    std::atomic<int> m_rawCollectedCount{0};
    mutable std::mutex m_errorMutex;
    QString m_lastError;

    // Ink-thread-only COM/WinRT objects and state:
    winrt::com_ptr<IInkPresenterDesktop> m_presenterDesktop;
    winrt::com_ptr<IInkCommitRequestHandler> m_commitHandler;
    winrt_ink::InkPresenter m_presenter{nullptr};
    winrt_ink::InkSynchronizer m_synchronizer{nullptr};
    winrt::event_token m_strokesCollectedToken{};
    winrt::event_token m_strokeStartedToken{};
    winrt::event_token m_strokeEndedToken{};
    winrt::event_token m_strokeCanceledToken{};
    winrt::event_token m_unprocessedHoveredToken{};
    winrt::event_token m_unprocessedExitedToken{};
    winrt::event_token m_unprocessedPressedToken{};
    winrt::event_token m_unprocessedMovedToken{};
    winrt::event_token m_unprocessedReleasedToken{};
    winrt::event_token m_unprocessedLostToken{};

    bool m_configActiveOnInkThread = false;
    bool m_unprocessedContactDown = false;
    bool m_deferredDisablePending = false;
    bool m_tailEraserOverride = false;
    bool m_lastHoverHadModifier = false;
    QPoint m_activeVisualInset;
    QVector<QRect> m_inkThreadHoverExclusions;

    mutable std::mutex m_ownerMutex;
    QPointer<QObject> m_owner;
    DirectInkBridge::DryStrokesCallback m_dryCallback;
    DirectInkBridge::UnprocessedInputCallback m_unprocessedCallback;
    std::atomic<bool>* m_inFlightFlag = nullptr;

    std::mutex m_configMutex;
    SlotConfig m_latestConfig;
    std::atomic<bool> m_configFlushQueued{false};

    std::atomic<bool> m_dryInProgress{false};
    std::atomic<bool> m_moreStrokesPending{false};
};

} // namespace

// ============================================================================
// DirectInkBridge::Impl & public methods
// ============================================================================

struct DirectInkBridge::Impl {
    QPointer<QWidget> viewport;
    QPointer<QWidget> watchedWindow;
    QVector<QPointer<QWidget>> watchedOverlays;
    DryStrokesCallback dryCallback;
    UnprocessedInputCallback unprocessedCallback;

    std::shared_ptr<DirectInkSlot> slot;
    HWND attachedHwnd = nullptr;
    DirectInkState desiredState;
    bool active = false;
    QString pauseReason;
    QPoint lastVisualInset;
    QVector<QRect> lastHoverExclusions;
    bool syncScheduled = false;
    std::atomic<bool> strokeInFlight{false};
    std::atomic<int> committedStrokeCount{0};

    // Cached config to avoid redundant work items on the ink thread.
    bool hasLastSlotConfig = false;
    SlotConfig lastSlotConfig;
};

bool DirectInkBridge::isEnabledByDefaultOrEnv() {
    const QByteArray raw = qgetenv("SPEEDYNOTE_DIRECTINK").trimmed().toLower();
    if (!raw.isEmpty()) {
        if (raw == "0" || raw == "false" || raw == "off" || raw == "no") {
            return false;
        }
        if (raw == "1" || raw == "true" || raw == "on" || raw == "yes") {
            return true;
        }
    }
    QSettings settings(QStringLiteral("SpeedyNote"), QStringLiteral("App"));
    return settings.value(QStringLiteral("stylus/directInkEnabled"), true).toBool();
}

bool DirectInkBridge::isDiagnosticHudEnabled() {
    static const bool s_hud = []() {
        const QByteArray raw = qgetenv("SPEEDYNOTE_DIRECTINK_HUD").trimmed().toLower();
        return (raw == "1" || raw == "true" || raw == "on" || raw == "yes");
    }();
    return s_hud;
}

DirectInkBridge::DirectInkBridge(QWidget* viewport,
                                 DryStrokesCallback onDryStrokes,
                                 UnprocessedInputCallback onUnprocessedInput)
    : QObject(viewport)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->viewport = viewport;
    m_impl->dryCallback = std::move(onDryStrokes);
    m_impl->unprocessedCallback = std::move(onUnprocessedInput);
    if (viewport) {
        viewport->installEventFilter(this);
    }
}

DirectInkBridge::~DirectInkBridge() {
    deactivate();
    if (m_impl->viewport) {
        m_impl->viewport->removeEventFilter(this);
    }
    if (m_impl->watchedWindow) {
        m_impl->watchedWindow->removeEventFilter(this);
    }
    for (const auto& ov : m_impl->watchedOverlays) {
        if (ov) ov->removeEventFilter(this);
    }
    m_impl->watchedOverlays.clear();
    m_impl->slot.reset();
}

void DirectInkBridge::syncState(const DirectInkState& state) {
    m_impl->desiredState = state;

    QWidget* vp = m_impl->viewport.data();
    if (!vp) {
        deactivate();
        return;
    }

    QWidget* topWin = vp->window();
    if (topWin != m_impl->watchedWindow.data()) {
        if (m_impl->watchedWindow) {
            m_impl->watchedWindow->removeEventFilter(this);
        }
        m_impl->watchedWindow = topWin;
        if (topWin) {
            topWin->installEventFilter(this);
        }
    }

    const bool windowEligible =
        topWin &&
        vp->isVisible() &&
        topWin->isVisible() &&
        topWin->isActiveWindow() &&
        QApplication::activePopupWidget() == nullptr &&
        QApplication::activeModalWidget() == nullptr &&
        !vp->size().isEmpty();

    const bool shouldBeActive = state.active && windowEligible;

    if (!shouldBeActive) {
        if (!state.active) {
            m_impl->pauseReason = QStringLiteral("mode/tool");
        } else if (!topWin || !topWin->isActiveWindow()) {
            m_impl->pauseReason = QStringLiteral("inactive-win");
        } else if (QApplication::activePopupWidget() || QApplication::activeModalWidget()) {
            m_impl->pauseReason = QStringLiteral("popup/modal");
        } else {
            m_impl->pauseReason = QStringLiteral("hidden/empty");
        }
        m_impl->active = false;
        m_impl->strokeInFlight.store(false, std::memory_order_release);
        if (m_impl->slot) {
            SlotConfig offCfg;
            offCfg.active = false;
            if (!m_impl->hasLastSlotConfig || m_impl->lastSlotConfig.active) {
                m_impl->lastSlotConfig = offCfg;
                m_impl->hasLastSlotConfig = true;
                m_impl->slot->applyConfig(offCfg);
            }
        }
        return;
    }

    QWindow* winHandle = topWin->windowHandle();
    HWND hwnd = winHandle ? reinterpret_cast<HWND>(winHandle->winId())
                          : reinterpret_cast<HWND>(topWin->winId());
    if (!hwnd) {
        m_impl->active = false;
        return;
    }

    // Rebuild if HWND changed or GPU device was lost (e.g. after sleep/wake).
    const bool needsRebuild = (!m_impl->slot)
                           || (m_impl->attachedHwnd != hwnd)
                           || !m_impl->slot->isDeviceHealthy();
    if (needsRebuild) {
        if (m_impl->slot) {
            m_impl->slot->shutdown();
            m_impl->slot.reset();
        }
        m_impl->hasLastSlotConfig = false;
        m_impl->attachedHwnd = hwnd;
        auto host = DirectInkWindowHost::acquire(hwnd);
        if (!host) {
            m_impl->active = false;
            return;
        }
        m_impl->slot = DirectInkSlot::create(
            std::move(host), this, m_impl->dryCallback, m_impl->unprocessedCallback,
            &m_impl->strokeInFlight);
        if (!m_impl->slot) {
            m_impl->active = false;
            return;
        }
    }

    // Discover floating overlays above this viewport and keep event filters attached
    // so show/hide/move of ActionBarContainer, PdfSearchBar, etc. immediately re-syncs.
    const OverlayLayout ovLayout = computeOverlayLayout(vp, topWin);

    // Sync event filters on overlay widgets (cheap: usually 3-8 widgets).
    QSet<QWidget*> newSet;
    newSet.reserve(ovLayout.watchedOverlays.size());
    for (QWidget* w : ovLayout.watchedOverlays) {
        newSet.insert(w);
    }
    for (const auto& oldPtr : m_impl->watchedOverlays) {
        QWidget* oldW = oldPtr.data();
        if (oldW && !newSet.contains(oldW)) {
            oldW->removeEventFilter(this);
        }
    }
    QSet<QWidget*> oldSet;
    for (const auto& oldPtr : m_impl->watchedOverlays) {
        if (oldPtr) oldSet.insert(oldPtr.data());
    }
    m_impl->watchedOverlays.clear();
    m_impl->watchedOverlays.reserve(ovLayout.watchedOverlays.size());
    for (QWidget* w : ovLayout.watchedOverlays) {
        if (!oldSet.contains(w)) {
            w->installEventFilter(this);
        }
        m_impl->watchedOverlays.append(w);
    }

    m_impl->lastVisualInset = ovLayout.effectiveRect.topLeft();
    m_impl->lastHoverExclusions = ovLayout.hoverExclusions;

    float scale = static_cast<float>(vp->devicePixelRatioF() > 0.0 ? vp->devicePixelRatioF() : 1.0);
    const UINT winDpi = GetDpiForWindow(hwnd);
    if (winDpi >= 96) {
        scale = static_cast<float>(winDpi) / 96.0f;
    }

    const QPoint vpTopLeftInWindow = vp->mapTo(topWin, QPoint(0, 0));
    const QRect visualRectInWindow(
        vpTopLeftInWindow + ovLayout.effectiveRect.topLeft(),
        ovLayout.effectiveRect.size());

    const float tipScale = state.isMarker ? kDirectInkMarkerTipSizeScale
                                          : kDirectInkPenTipSizeScale;
    const float tipSizeDips = static_cast<float>(
        state.penThicknessDoc * state.zoomLevel * tipScale);

    SlotConfig cfg;
    cfg.active = !visualRectInWindow.isEmpty();
    cfg.isMarker = state.isMarker;
    cfg.visualRectInWindow = visualRectInWindow;
    cfg.visualInsetInViewport = ovLayout.effectiveRect.topLeft();
    cfg.dpiScale = scale;
    cfg.penColor = state.penColor;
    cfg.tipSizeDips = tipSizeDips;
    cfg.hoverExclusions = ovLayout.hoverExclusions;

    const bool unchanged = m_impl->hasLastSlotConfig &&
        m_impl->lastSlotConfig.active == cfg.active &&
        m_impl->lastSlotConfig.isMarker == cfg.isMarker &&
        m_impl->lastSlotConfig.visualRectInWindow == cfg.visualRectInWindow &&
        m_impl->lastSlotConfig.visualInsetInViewport == cfg.visualInsetInViewport &&
        std::fabs(m_impl->lastSlotConfig.dpiScale - cfg.dpiScale) < 0.001f &&
        m_impl->lastSlotConfig.penColor == cfg.penColor &&
        std::fabs(m_impl->lastSlotConfig.tipSizeDips - cfg.tipSizeDips) < 0.05f &&
        m_impl->lastSlotConfig.hoverExclusions == cfg.hoverExclusions;

    if (!unchanged) {
        m_impl->lastSlotConfig = cfg;
        m_impl->hasLastSlotConfig = true;
        m_impl->slot->applyConfig(cfg);
    }

    m_impl->pauseReason.clear();
    m_impl->active = cfg.active;
}

void DirectInkBridge::deactivate() {
    m_impl->active = false;
    m_impl->pauseReason = QStringLiteral("deactivated");
    m_impl->strokeInFlight.store(false, std::memory_order_release);
    if (m_impl->slot) {
        SlotConfig offCfg;
        offCfg.active = false;
        m_impl->lastSlotConfig = offCfg;
        m_impl->hasLastSlotConfig = true;
        m_impl->slot->applyConfig(offCfg);
    }
}

bool DirectInkBridge::isActive() const {
    return m_impl->active;
}

bool DirectInkBridge::isStrokeInFlight() const {
    return m_impl->strokeInFlight.load(std::memory_order_acquire);
}

void DirectInkBridge::notifyQtStylusHover(const QPointF& viewportPosDips) {
    if (!m_impl->slot || !m_impl->active) return;

    // Check if the pen is now clear of all remaining floating overlays;
    // if so, immediately resume DirectInk wet-ink interception.
    const QPoint localPt = (viewportPosDips - QPointF(m_impl->lastVisualInset)).toPoint();
    for (const QRect& r : m_impl->lastHoverExclusions) {
        if (r.contains(localPt)) {
            return; // Still hovering over a floating overlay
        }
    }
    m_impl->slot->clearHoverOverlaySuppression();
}

QString DirectInkBridge::statusText() const {
    if (!m_impl->slot) {
        return m_impl->pauseReason.isEmpty()
            ? QStringLiteral("DirectInk: INIT")
            : QStringLiteral("DirectInk: PAUSED (%1)").arg(m_impl->pauseReason);
    }
    const QString err = m_impl->slot->lastError();
    if (!err.isEmpty()) {
        return QStringLiteral("DirectInk: ERR (%1)").arg(err);
    }
    if (!m_impl->slot->isReady()) {
        return QStringLiteral("DirectInk: STARTING...");
    }
    const int committed = m_impl->committedStrokeCount.load(std::memory_order_acquire);
    const int raw = m_impl->slot->rawCollectedCount();
    if (m_impl->active) {
        return QStringLiteral("DirectInk: ON %1 (%2/%3)")
            .arg(m_impl->desiredState.isMarker ? QStringLiteral("[Marker]") : QStringLiteral("[Pen]"))
            .arg(committed)
            .arg(raw);
    }
    return QStringLiteral("DirectInk: PAUSED (%1 | %2/%3)")
        .arg(m_impl->pauseReason.isEmpty() ? QStringLiteral("inactive") : m_impl->pauseReason)
        .arg(committed)
        .arg(raw);
}

int DirectInkBridge::collectedStrokeCount() const {
    return m_impl->committedStrokeCount.load(std::memory_order_acquire);
}

void DirectInkBridge::recordCommittedStrokes(int count) {
    if (count > 0) {
        m_impl->committedStrokeCount.fetch_add(count, std::memory_order_acq_rel);
    }
}

bool DirectInkBridge::eventFilter(QObject* watched, QEvent* event) {
    switch (event->type()) {
    case QEvent::Move:
    case QEvent::Resize:
    case QEvent::Show:
    case QEvent::Hide:
    case QEvent::WindowActivate:
    case QEvent::WindowDeactivate:
    case QEvent::DevicePixelRatioChange:
    case QEvent::ParentChange:
    case QEvent::ChildAdded:
        if (!m_impl->syncScheduled) {
            m_impl->syncScheduled = true;
            QTimer::singleShot(0, this, [this]() {
                m_impl->syncScheduled = false;
                syncState(m_impl->desiredState);
            });
        }
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

#endif // SPEEDYNOTE_HAS_DIRECTINK
