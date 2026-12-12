#pragma once

// Integration checks using the real viewport, QtConcurrent and a generated PDF.
// The worker pool gate makes duplicate/invalidation races deterministic. No
// QtTest or visible window is required; this is NOT a performance test.
#include "DocumentViewport.h"
#include "DarkModeUtils.h"
#include "../pdf/MuPdfProvider.h"
#include "../objects/ImageObject.h"
#include "../objects/TextBoxObject.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPageSize>
#include <QPdfWriter>
#include <QSaveFile>
#include <QSemaphore>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QtConcurrent>
#include <mupdf/fitz.h>

class PdfRenderLifecycleTests {
    struct Checks {
        QJsonArray results;
        QJsonArray diagnostics;
        QString outputBase;
        bool passed = true;
        void check(bool ok, const char* description) {
            passed &= ok;
            results.append(QJsonObject{{"check", description}, {"passed", ok}});
        }
        void compareImages(const QImage& actual, const QImage& expected, const QString& name) {
            const bool equal = actual == expected;
            check(equal, qPrintable(name));
            if (equal) return;
            const QString prefix = outputBase + QStringLiteral("-image-%1").arg(diagnostics.size());
            actual.save(prefix + "-actual.png");
            expected.save(prefix + "-expected.png");
            int changed = 0, maxDelta = 0;
            if (actual.size() == expected.size()) {
                for (int y = 0; y < actual.height(); ++y) for (int x = 0; x < actual.width(); ++x) {
                    const QColor a = actual.pixelColor(x, y), b = expected.pixelColor(x, y);
                    if (a != b) ++changed;
                    maxDelta = qMax(maxDelta, qMax(qAbs(a.red() - b.red()),
                        qMax(qAbs(a.green() - b.green()), qAbs(a.blue() - b.blue()))));
                }
            }
            diagnostics.append(QJsonObject{{"check", name}, {"image_prefix", prefix},
                {"changed_pixels", changed}, {"max_channel_delta", maxDelta}});
        }
    };

    class WorkerGate {
        QThreadPool* pool = QThreadPool::globalInstance();
        int previousCount = pool->maxThreadCount();
        QSemaphore entered, resume;
        QFuture<void> future;
        bool released = false;
    public:
        WorkerGate() {
            pool->waitForDone();
            pool->setMaxThreadCount(1);
            future = QtConcurrent::run([this] { entered.release(); resume.acquire(); });
        }
        bool ready() { return entered.tryAcquire(1, 5000); }
        void release() { if (!released) { released = true; resume.release(); } }
        ~WorkerGate() {
            release();
            future.waitForFinished();
            pool->waitForDone();
            pool->setMaxThreadCount(previousCount);
        }
    };

    template<class Predicate>
    static bool waitUntil(Predicate done) {
        QElapsedTimer timer;
        timer.start();
        while (!done() && timer.elapsed() < 10000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        return done();
    }

    static void prepare(DocumentViewport& view, Document* document) {
        // Existing tests isolate demand lifecycle. Dedicated read-ahead checks
        // below enable speculative work explicitly and exercise its limits.
        view.m_pdfPrefetchEnabled = false;
        view.resize(640, 360);
        view.setAutoLayoutEnabled(false);
        view.setDocument(document);
        view.setDarkMode(false);
        view.setPdfDarkModeEnabled(true);
        // Deliver the existing deferred auto-fit before fixing the test pose.
        QCoreApplication::processEvents();
        view.cancelAndWaitForBackgroundThreads();
        view.invalidatePdfCache();
        view.setZoomLevel(1.0);
        view.setPanOffset(QPointF(0, 0));
        view.m_pdfPreloadTimer->stop();
        view.m_scrollSettleTimer->stop();
        view.m_focusRebuildTimer->stop();
        view.m_scrollActive = false;
    }

    static std::unique_ptr<Document> open(const QString& path, Checks& c) {
        auto document = Document::createForPdf("PDF request tests", path);
        const bool valid = document && document->providerForSource(QString())
            && document->pageCount() == 3;
        c.check(valid, "MuPDF opens the three-page test PDF");
        if (!valid) return nullptr;
        // Two notebook pages reference the same original page. They are both
        // selected by the initial preload batch and must share a single job.
        document->page(1)->pdfPageNumber = document->page(0)->pdfPageNumber;
        document->page(1)->pdfSourceId = document->page(0)->pdfSourceId;
        return document;
    }

    static void wholePages(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        const QString source = document->page(0)->pdfSourceId;
        const qreal dpi = view.effectivePdfDpi();
        const quint64 pageEpoch = view.m_pdfPageGeneration->load();
        WorkerGate gate; // Released before view/document destruction on failure.
        if (!gate.ready()) { c.check(false, "worker gate starts"); return; }
        view.doAsyncPdfPreload();
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.size() == 1 && view.m_pdfPagesInFlight.size() == 1,
                "duplicate notebook pages and repeated preloads submit one page job");
        c.check(view.getCachedPdfPage(source, 0, dpi).isNull(),
                "settled paint defers to the pending job instead of synchronously rasterising");
        c.check(view.isPdfPageInFlight(source, 0, dpi)
                && !view.isPdfPageInFlight(source, 1, dpi)
                && !view.isPdfPageInFlight("another-source", 0, dpi)
                && !view.isPdfPageInFlight(source, 0, dpi * 2),
                "pending identity distinguishes source, original page and DPI");
        view.updatePdfCacheCapacity();
        view.prunePdfTiles();
        c.check(view.m_pdfPageGeneration->load() == pageEpoch,
                "ordinary capacity maintenance and tile pruning preserve page validity");
        gate.release();
        QThreadPool::globalInstance()->waitForDone();
        c.check(view.getCachedPdfPage(source, 0, dpi).isNull(),
                "completed worker awaiting its GUI callback still owns the page");
        c.check(waitUntil([&] { return view.m_activePdfWatchers.isEmpty(); }), "page completion is delivered");
        c.check(!view.lookupCachedPdfPage(source, 0, dpi).isNull(), "valid page survives non-tiled pruning");
        c.check(view.m_pdfPagesInFlight.isEmpty(), "page completion retires its pending identity");
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.isEmpty(), "completed cache prevents resubmission");
    }

    static void invalidation(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        if (tiled) view.setZoomLevel(4.0);
        view.m_pdfPreloadTimer->stop();
        const QString source = document->page(0)->pdfSourceId;
        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "worker gate starts"); return; }
        view.doAsyncPdfPreload();
        if (view.m_activePdfWatchers.size() != 1) {
            c.check(false, "one initial render job exists"); return;
        }
        auto* oldWatcher = view.m_activePdfWatchers.first();
        if (tiled) view.invalidatePdfTileCache();
        else {
            view.setPdfDarkModeEnabled(true);
            view.setDarkMode(true);
        }
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.size() == 1,
                "invalidation keeps the old job's identity until its completion");
        gate.release();
        oldWatcher->waitForFinished();
        // Deliver just this watcher's completion, not the retry timer. This
        // exposes stale-result rejection independently from the replacement.
        QCoreApplication::sendPostedEvents(oldWatcher);
        c.check(view.m_activePdfWatchers.isEmpty(), "obsolete owner is retired");
        c.check(view.m_pdfCache.isEmpty() && view.m_pdfTileCache.isEmpty(),
                "obsolete image is rejected before cache insertion");
        c.check(view.m_pdfPreloadTimer->isActive(), "discard schedules latest demand once");
        c.check(waitUntil([&] {
            return view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive()
                && (tiled ? !view.m_pdfTileCache.isEmpty() : !view.m_pdfCache.isEmpty());
        }), "deferred replacement completes without additional user input");
        c.check(view.m_pdfPagesInFlight.isEmpty() && view.m_pdfTilesInFlight.isEmpty(),
                "late completion cannot remove or strand a replacement identity");
        if (!tiled) {
            const QImage image = view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi()).toImage();
            c.check(!image.isNull() && image.pixelColor(5, 5).lightness() < 128,
                    "replacement uses the new dark theme");
        }
    }

    static void documentSwitchAndShutdown(const QString& path, Checks& c) {
        auto oldDocument = open(path, c);
        auto newDocument = Document::createNew("replacement without PDF");
        if (!oldDocument) return;
        DocumentViewport view;
        prepare(view, oldDocument.get());
        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "worker gate starts"); return; }
        view.doAsyncPdfPreload();
        view.setDocument(newDocument.get());
        oldDocument.reset(); // Workers must use snapshots, never the Document.
        gate.release();
        c.check(waitUntil([&] { return view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive(); }),
                "pending old-document jobs finish after the document is destroyed");
        c.check(view.m_pdfCache.isEmpty() && view.m_pdfTileCache.isEmpty(),
                "old document results never enter the new document cache");

        auto pdfDocument = open(path, c);
        if (!pdfDocument) return;
        prepare(view, pdfDocument.get());
        view.setZoomLevel(4.0);
        view.doAsyncPdfPreload();
        view.cancelAndWaitForBackgroundThreads();
        c.check(view.m_activePdfWatchers.isEmpty() && view.m_pdfPagesInFlight.isEmpty()
                && view.m_pdfTilesInFlight.isEmpty(), "joined shutdown clears all pending identities");
        view.doAsyncPdfPreload();
        c.check(waitUntil([&] { return view.m_activePdfWatchers.isEmpty(); }) && !view.m_pdfTileCache.isEmpty(),
                "a viewport can submit the same tile after joined cancellation");
        view.setDocument(nullptr); // pdfDocument is declared after the viewport.
    }

    static void repaint(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        view.resize(640, 720);
        view.setZoomLevel(.25);
        view.setPanOffset(QPointF(0, 0));
        const QString source = document->page(0)->pdfSourceId;
        QRegion expected;
        for (int i = 0; i < 2; ++i) {
            expected += QRectF((view.pagePosition(i) - view.panOffset()) * view.zoomLevel(),
                               document->page(i)->size * view.zoomLevel()).toAlignedRect().intersected(view.rect());
        }
        const QRegion actual = view.pdfRepaintRegion(source, 0);
        c.check(!actual.isEmpty() && actual == expected,
                "repaint includes both visible occurrences and excludes unrelated pages and margins");
        c.check(view.pdfRepaintRegion(source, 99).isEmpty()
                && view.pdfRepaintRegion("another-source", 0).isEmpty(), "unrelated results cause no repaint");
        const QRegion tileDirty = view.pdfRepaintRegion(source, 0, QRectF(0, 0, 40, 40));
        c.check(!tileDirty.isEmpty() && tileDirty != actual && (tileDirty - actual).isEmpty(),
                "tile completion restricts repaint to its visible region");
        view.m_gesture.activeType = DocumentViewport::ViewportGestureState::Pan;
        view.m_gesture.cachedFrame = QPixmap(8, 8);
        c.check(view.pdfRepaintRegion(source, 0) == expected,
                "pan completion identifies current visible content for snapshot refresh");
        view.m_gesture.activeType = DocumentViewport::ViewportGestureState::Zoom;
        c.check(view.pdfRepaintRegion(source, 0).isEmpty(), "zoom still defers snapshot content changes");
        view.m_gesture.reset();
    }

    static QImage canvasImage(DocumentViewport& view, qreal dpr) {
        QImage image(QSize(qRound(view.width() * dpr), qRound(view.height() * dpr)), QImage::Format_RGB32);
        image.setDevicePixelRatio(dpr);
        QPainter painter(&image);
        view.renderCanvas(painter, view.rect());
        return image;
    }

    static QImage panFrameImage(DocumentViewport& view) {
        QImage image(view.m_gesture.cachedFrame.size(), QImage::Format_RGB32);
        image.setDevicePixelRatio(view.m_gesture.frameDevicePixelRatio);
        image.fill(Qt::yellow); // Detect holes between wrapped parts.
        QPainter painter(&image);
        view.drawPanFrame(painter);
        return image;
    }

    static void livePan(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        view.setAttribute(Qt::WA_DontShowOnScreen);
        view.show(); // Exercise the real visible/enabled entry without showing a window.
        prepare(view, document.get());
        if (tiled) view.setZoomLevel(4.0);
        view.m_pdfPreloadTimer->stop();
        const QString source = document->page(2)->pdfSourceId;
        // Ink and an inserted object must survive PDF result composition.
        VectorStroke stroke;
        stroke.color = Qt::magenta;
        stroke.baseThickness = 8;
        stroke.points = {{QPointF(20, 60), 1.0, 0}, {QPointF(120, 60), 1.0, 0}};
        stroke.updateBoundingBox();
        document->page(2)->layer(0)->addStroke(stroke);
        auto object = std::make_unique<ImageObject>();
        QPixmap swatch(30, 30);
        swatch.fill(Qt::green);
        object->setPixmap(swatch);
        object->position = QPointF(80, 20);
        document->page(2)->addObject(std::move(object));

        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "pan worker gate starts"); return; }
        view.beginPanGesture();
        c.check(view.m_gesture.activeType == DocumentViewport::ViewportGestureState::Pan,
                "live pan starts through the real gesture entry");
        const QPointF target = view.pagePosition(2);
        for (int i = 0; i < 40; ++i) {
            view.updatePanGesture(target + QPointF(0, i / view.zoomLevel()) - view.m_gesture.targetPan);
            view.doAsyncPdfPreload();
        }
        view.updatePanGesture(target - view.m_gesture.targetPan);
        view.m_gestureTimeoutTimer->stop(); // A safety timeout must not masquerade as live progress.
        c.check(view.m_panOffset == target && view.m_scrollActive
                && !view.m_scrollSettleTimer->isActive() && !view.m_focusRebuildTimer->isActive()
                && view.m_activePdfWatchers.size() == 1,
                "held pan follows target demand with one job and no settle housekeeping");
        gate.release();
        c.check(waitUntil([&] {
            // QWidget::render supplies paints even without a native visible window.
            if (view.m_gesture.panFrameRefreshDue) view.grabOpaqueViewport();
            const bool loaded = tiled
                ? !view.lookupCachedPdfTiles(source, 2, view.pdfTileDpi()).isEmpty()
                : !view.lookupCachedPdfPage(source, 2, view.effectivePdfDpi()).isNull();
            return loaded && view.m_activePdfWatchers.isEmpty()
                && !view.m_pdfPreloadTimer->isActive() && !view.m_panFrameTimer->isActive()
                && !view.m_gesture.panFrameRefreshDue && !view.m_gesture.panFrameDirty;
        }), "PDF loads and enters the held snapshot without release or further movement");
        c.check(view.m_gesture.activeType == DocumentViewport::ViewportGestureState::Pan,
                "progress did not end the gesture");
        const QPointF actualPan = view.m_panOffset;
        view.m_panOffset = view.m_gesture.startPan;
        const QImage expected = canvasImage(view, view.m_gesture.frameDevicePixelRatio);
        view.m_panOffset = actualPan;
        c.compareImages(panFrameImage(view), expected,
                QStringLiteral("held snapshot matches normal PDF, ink and object composition"));

        // Refresh-only invalidation works while the finger remains stationary.
        view.setDarkMode(true);
        c.check(view.m_panFrameTimer->isActive() && view.m_gesture.panFrameDirty,
                "stationary theme change schedules a snapshot refresh");
        view.endPanGesture();
        c.check(!view.m_panFrameTimer->isActive() && !view.m_gesture.panFrameRefreshDue,
                "release retires pending snapshot refresh");
        view.beginPanGesture();
        view.updatePanGesture(QPointF(0, 1));
        view.hide();
        c.check(!view.m_panFrameTimer->isActive() && !view.m_gesture.isActive(),
                "hiding cancels a queued pan snapshot update");
        view.show();
        view.beginPanGesture();
        view.updatePanGesture(QPointF(0, 1));
        view.setDocument(nullptr);
        c.check(!view.m_panFrameTimer->isActive() && !view.m_gesture.isActive(),
                "document switch cancels a queued pan snapshot update");
    }

    static void panPixelAlignment(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        // Cache-independent, high-contrast content detects stale exposed pixels.
        for (int i = 0; i < document->pageCount(); ++i) {
            document->page(i)->backgroundType = Page::BackgroundType::Grid;
            document->page(i)->gridSpacing = 19;
        }
        for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) {
            const QPointF origin(10, 10);
            view.m_panOffset = origin;
            view.m_gesture.activeType = DocumentViewport::ViewportGestureState::Pan;
            view.m_gesture.startZoom = view.zoomLevel();
            view.m_gesture.startPan = view.m_gesture.targetPan = origin;
            view.m_gesture.panFrameOrigin = origin;
            view.m_gesture.panFramePixelOffset = QPoint();
            view.m_gesture.frameDevicePixelRatio = dpr;
            view.m_gesture.cachedFrame = QPixmap::fromImage(canvasImage(view, dpr));
            bool aligned = true;
            // Multiple viewport lengths, both directions, and subpixel steps.
            for (int step = 0; step < 80; ++step) {
                const qreal travel = (step < 40 ? step : 79 - step) * 13.37;
                const QPointF target = origin + QPointF(travel * .41, travel);
                view.updatePanGesture(target - view.m_gesture.targetPan);
                view.m_panFrameTimer->stop();
                view.refreshPanFrame();
                const QPointF residual = (target - view.m_gesture.startPan) * (view.zoomLevel() * dpr);
                aligned &= qAbs(residual.x()) <= .500001 && qAbs(residual.y()) <= .500001;
            }
            c.check(aligned && QLineF(view.m_gesture.startPan, origin).length() < .000001,
                    "fractional-DPR round trip preserves origin and bounds subpixel residual");
            c.compareImages(panFrameImage(view),
                    canvasImage(view, dpr), QStringLiteral("scrolled strips match a fresh canvas at DPR %1").arg(dpr));
            view.resetViewportGesture();
        }
        view.setDocument(nullptr);
    }

    static void panLocalDamage(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        // An opaque object models content arriving within an otherwise cached
        // page; compare the entire snapshot, including all untouched pixels.
        document->page(0)->backgroundType = Page::BackgroundType::None;
        auto object = std::make_unique<ImageObject>();
        QPixmap swatch(48, 40);
        swatch.fill(Qt::red);
        object->setPixmap(swatch);
        object->size = QSizeF(48, 40);
        object->position = QPointF(100, 120);
        ImageObject* marker = object.get();
        document->page(0)->addObject(std::move(object));
        for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) {
            const QPointF origin = view.pagePosition(0);
            view.m_panOffset = origin;
            view.m_gesture.activeType = DocumentViewport::ViewportGestureState::Pan;
            view.m_gesture.startZoom = view.zoomLevel();
            view.m_gesture.startPan = view.m_gesture.targetPan = origin;
            view.m_gesture.panFrameOrigin = origin;
            view.m_gesture.frameDevicePixelRatio = dpr;
            view.m_gesture.cachedFrame = QPixmap::fromImage(canvasImage(view, dpr));
            for (const QPointF travel : {QPointF(0, 0), QPointF(7.3, 15.7), QPointF(-3.1, -5.7)}) {
                view.updatePanGesture(origin + travel - view.m_gesture.targetPan);
                // Arrival before the pending movement is painted.
                swatch.fill(travel.isNull() ? Qt::blue : Qt::green);
                marker->setPixmap(swatch);
                const QRectF local(marker->position, marker->size);
                const QRectF changed((local.topLeft() + origin - view.m_panOffset) * view.zoomLevel(),
                                     local.size() * view.zoomLevel());
                view.repaintPdfRegion(QRegion(changed.toAlignedRect()));
                view.m_panFrameTimer->stop();
                c.check(!view.m_gesture.panFrameDirty && !view.m_gesture.panFrameDamage.isEmpty(),
                        "local PDF result schedules bounded snapshot damage");
                const QRect damageBounds = view.m_gesture.panFrameDamage.boundingRect();
                c.check(qint64(damageBounds.width()) * damageBounds.height() * 10
                        < qint64(view.m_gesture.cachedFrame.width()) * view.m_gesture.cachedFrame.height(),
                        "small content arrival dirties less than a tenth of the snapshot");
                view.refreshPanFrame(false);
                c.check(!view.m_gesture.panFrameDamage.isEmpty(), "movement preserves delayed content damage");
                view.refreshPanFrame(true);
                const QPointF demand = view.m_panOffset;
                view.m_panOffset = view.m_gesture.startPan;
                c.compareImages(panFrameImage(view),
                    canvasImage(view, dpr), QStringLiteral("local damage follows pan at DPR %1").arg(dpr));
                view.m_panOffset = demand;
                c.check(view.m_gesture.panFrameDamage.isEmpty(), "refresh consumes local damage");
            }
            view.repaintPdfRegion(QRegion(QRect(90, 110, 80, 60)));
            view.schedulePanFrameRefresh(true);
            view.m_panFrameTimer->stop();
            view.refreshPanFrame(true);
            c.check(!view.m_gesture.panFrameDirty && view.m_gesture.panFrameDamage.isEmpty(),
                    "full invalidation consumes pending local damage");
            view.resetViewportGesture();
            c.check(view.m_gesture.panFrameDamage.isEmpty(), "gesture reset drops local damage");
        }
        view.setDocument(nullptr);
    }

    static void addEdgelessPanContent(Document& document, Document::TileCoord coord) {
        Page* tile = document.getOrCreateTile(coord.first, coord.second);
        VectorStroke stroke;
        stroke.color = QColor(180, 20, 110, 140);
        stroke.baseThickness = 9;
        stroke.points = {{QPointF(20, 60), 1.0, 0}, {QPointF(900, 980), 1.0, 0}};
        stroke.updateBoundingBox();
        tile->layer(0)->addStroke(stroke);
        auto text = std::make_unique<TextBoxObject>();
        text->position = QPointF(900, 900); // Extends into the neighbouring tile.
        text->size = QSizeF(220, 160);
        text->text = QStringLiteral("Edgeless pan\nText and alpha");
        text->backgroundColor = QColor(230, 170, 40, 100);
        text->layerAffinity = 0;
        document.updateMaxObjectExtent(text.get());
        tile->addObject(std::move(text));
        auto image = std::make_unique<ImageObject>();
        QPixmap swatch(32, 32);
        swatch.fill(Qt::green);
        image->setPixmap(swatch);
        image->position = QPointF(80, 80);
        image->size = QSizeF(32, 32);
        tile->addObject(std::move(image));
        document.markTileDirty(coord);
    }

    static void edgelessLivePan(Checks& c) {
        QTemporaryDir temporary;
        auto saved = Document::createNew("Edgeless live pan", Document::Mode::Edgeless);
        saved->defaultBackgroundType = Page::BackgroundType::Grid;
        saved->defaultGridSpacing = 19;
        const Document::TileCoord targetTile{4, 3};
        addEdgelessPanContent(*saved, targetTile);
        const QString bundle = temporary.filePath("pan.snb");
        const bool written = temporary.isValid() && saved->saveBundle(bundle);
        c.check(written, "saves edgeless ink, text and image for cold pan check");
        if (!written) return;
        auto document = Document::loadBundle(bundle);
        c.check(document && document->isLazyLoadEnabled(), "reopens edgeless bundle with lazy loading");
        if (!document) return;
        DocumentViewport view;
        view.setAttribute(Qt::WA_DontShowOnScreen);
        view.show();
        prepare(view, document.get());
        c.check(!document->isTileLoaded(targetTile), "destination tile is cold before the gesture");
        view.beginPanGesture();
        const QPointF target(targetTile.first * Document::EDGELESS_TILE_SIZE,
                             targetTile.second * Document::EDGELESS_TILE_SIZE);
        view.updatePanGesture(target - view.m_gesture.targetPan);
        view.m_gestureTimeoutTimer->stop(); // Never let a timeout imitate live loading.
        c.check(view.m_panOffset == target && view.m_focusCacheSuspended && view.m_scrollActive
                && !view.m_focusRebuildTimer->isActive() && !view.m_scrollSettleTimer->isActive(),
                "edgeless held pan follows demand without focus rebuild or settle housekeeping");
        // Cold edgeless tiles are decoded asynchronously off the GUI thread so
        // panning never blocks stylus input. First paint enqueues the tile; wait
        // for background decode + held pan frame damage composition.
        view.grabOpaqueViewport();
        c.check(waitUntil([&] {
                    if (view.m_gesture.panFrameRefreshDue)
                        view.grabOpaqueViewport();
                    return document->isTileLoaded(targetTile)
                        && view.m_activeEdgelessTileWatchers.isEmpty()
                        && !view.m_gesture.panFrameDirty
                        && view.m_gesture.panFrameDamage.isEmpty();
                })
                && view.m_gesture.activeType == DocumentViewport::ViewportGestureState::Pan,
                "cold edgeless tile loads during paint without releasing the gesture");
        const QImage presented = view.grabOpaqueViewport().toImage();
        const qreal dpr = view.m_gesture.frameDevicePixelRatio;
        c.check(presented.pixelColor(qRound(96 * dpr), qRound(96 * dpr)) == QColor(Qt::green),
                "newly loaded image is visible in the held widget frame");
        c.compareImages(panFrameImage(view), canvasImage(view, dpr),
                QStringLiteral("cold edgeless full-frame replacement matches normal composition"));
        const int knownTiles = document->allKnownTileCoords().size();
        view.updatePanGesture(QPointF(-8000, -8000));
        view.grabOpaqueViewport();
        c.check(document->allKnownTileCoords().size() == knownTiles,
                "panning into empty negative space does not create document tiles");
        view.setDarkMode(true);
        c.check(view.m_panFrameTimer->isActive() && view.m_gesture.panFrameDirty,
                "edgeless stationary content invalidation schedules refresh");
        c.check(waitUntil([&] {
            if (view.m_gesture.panFrameRefreshDue) view.grabOpaqueViewport();
            return !view.m_gesture.panFrameDirty;
        }) && view.m_gesture.activeType == DocumentViewport::ViewportGestureState::Pan,
                "stationary edgeless refresh completes while the finger remains held");
        view.updatePanGesture(target - view.m_gesture.targetPan);
        view.grabOpaqueViewport();
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(96, 96), QPointF(96, 96),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        // Conversion is the shared pre-hit-test transition used by drawing.
        view.mouseToPointerEvent(&press, PointerEvent::Press);
        c.check(!view.m_gesture.isActive() && view.m_panOffset == target
                && !view.m_panFrameTimer->isActive(),
                "pointer press commits edgeless pan before drawing hit testing");
        c.check(waitUntil([&] { return !view.m_focusCacheSuspended && !view.m_scrollActive; }),
                "edgeless release restores settled rendering");
        view.beginPanGesture();
        view.updatePanGesture(QPointF(10, 10));
        view.hide();
        c.check(!view.m_gesture.isActive() && !view.m_panFrameTimer->isActive(),
                "hiding cancels edgeless snapshot refresh");
        view.show();
        view.beginPanGesture();
        view.updatePanGesture(QPointF(10, 10));
        view.setDocument(nullptr);
        c.check(!view.m_gesture.isActive() && !view.m_panFrameTimer->isActive(),
                "document switch cancels edgeless snapshot refresh");
    }

#ifdef SPEEDYNOTE_PDF_BENCHMARK
    static void panCircularStorage(const QString& path, Checks& c, bool edgeless = false) {
        struct LinearSink final : PdfBenchmark::PaintSink {
            void pdfDraw(const QRectF&, qreal) override {}
            void panFrameBegin(const QPoint&, const QRegion&, qreal) override {}
            void panFrameEnd() override {}
            bool linearPanFrame() const override { return true; }
        } linearSink;
        auto document = edgeless
            ? Document::createNew("Edgeless circular pan", Document::Mode::Edgeless) : open(path, c);
        if (!document) return;
        if (edgeless) {
            document->defaultBackgroundType = Page::BackgroundType::Grid;
            document->defaultGridSpacing = 19;
            addEdgelessPanContent(*document, {0, 0});
            addEdgelessPanContent(*document, {-1, -1});
        }
        for (int i = 0; !edgeless && i < document->pageCount(); ++i) {
            document->page(i)->backgroundType = Page::BackgroundType::Grid;
            document->page(i)->gridSpacing = 19;
        }
        auto object = std::make_unique<TextBoxObject>();
        object->position = QPointF(70, 100);
        object->size = QSizeF(480, 180);
        object->text = QStringLiteral("Wrapped snapshot: text, alpha and borders\n0123456789");
        object->backgroundColor = QColor(230, 170, 40, 100);
        if (!edgeless) document->page(0)->addObject(std::move(object));
        VectorStroke stroke;
        stroke.color = QColor(180, 20, 110, 140);
        stroke.baseThickness = 9;
        stroke.points = {{QPointF(40, 120), 1.0, 0}, {QPointF(530, 260), 1.0, 0}};
        stroke.updateBoundingBox();
        if (!edgeless) document->page(0)->layer(0)->addStroke(stroke);

        DocumentViewport circular, linear;
        prepare(circular, document.get());
        prepare(linear, document.get());
        linear.m_pdfBenchmarkSink = &linearSink;
        const QVector<qreal> zooms = edgeless ? QVector<qreal>{1.0, 6.0} : QVector<qreal>{1.0};
        for (qreal zoom : zooms) for (bool dark : {false, true}) for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) {
            for (auto* view : {&circular, &linear}) {
                view->resize(643, 361); // Fractional DPR produces non-integral logical frame edges.
                view->setZoomLevel(zoom);
                view->setDarkMode(dark);
                view->m_panOffset = edgeless ? QPointF(850, 850) : view->pagePosition(0) + QPointF(10, 10);
                view->m_scrollActive = true;
                view->m_focusCacheSuspended = true;
                if (edgeless && zoom == 6.0) {
                    c.check(view->chooseRenderTier(QSizeF(Document::EDGELESS_TILE_SIZE,
                            Document::EDGELESS_TILE_SIZE), view->visibleRect(), nullptr)
                                == VectorLayer::RenderTier::Direct,
                            "high-zoom edgeless pan uses direct strokes instead of rebuilding focus caches");
                }
                const QPixmap frame = QPixmap::fromImage(canvasImage(*view, dpr));
                auto& gesture = view->m_gesture;
                gesture.activeType = DocumentViewport::ViewportGestureState::Pan;
                gesture.startZoom = view->zoomLevel();
                gesture.startPan = gesture.targetPan = gesture.panFrameOrigin = view->m_panOffset;
                gesture.frameDevicePixelRatio = dpr;
                gesture.cachedFrame = frame;
            }
            const QPointF origin = circular.m_panOffset;
            const QSize originalSize = circular.m_gesture.cachedFrame.size();
            int step = 0;
            // Both axes wrap, cross a page gap, reverse, move more than a frame,
            // and return. The linear path is an independent pixel arrangement.
            for (const QPointF travel : {QPointF(.1, .2), QPointF(7.3, 15.7), QPointF(200.1, 90.3),
                    QPointF(-19.7, -11.3), QPointF(300, 270), QPointF(630.1, 359.7),
                    QPointF(645, 364), QPointF(400, 1100),
                    edgeless ? QPointF(-1700, -1800) : QPointF(-700, -800),
                    QPointF(95.3, 150.7), QPointF(4.7, 8.3), QPointF(0, 0)}) {
                for (auto* view : {&circular, &linear}) {
                    view->updatePanGesture(origin + travel - view->m_gesture.targetPan);
                    view->m_gestureTimeoutTimer->stop();
                    view->m_panFrameTimer->stop();
                    if (step == 3 || step == 9) {
                        // Damage spans the storage seam and is delayed across another move.
                        view->repaintPdfRegion(QRegion(QRect(0, 0, 500, 200)));
                        view->refreshPanFrame(false);
                    }
                    if (step == 6) view->schedulePanFrameRefresh(true);
                    view->m_panFrameTimer->stop();
                    view->refreshPanFrame(true);
                }
                c.compareImages(panFrameImage(circular), panFrameImage(linear),
                    QStringLiteral("circular vs linear pan: edgeless %1 zoom %2 DPR %3 dark %4 step %5")
                        .arg(edgeless).arg(zoom).arg(dpr).arg(dark).arg(step));
                c.check(circular.m_gesture.cachedFrame.size() == originalSize,
                        "circular snapshot retains exactly the original pixel dimensions");
                if (edgeless && step == 8) {
                    const QPointF demand = circular.m_panOffset;
                    circular.m_panOffset = circular.m_gesture.startPan;
                    c.compareImages(panFrameImage(circular), canvasImage(circular, dpr),
                        QStringLiteral("negative edgeless full replacement: zoom %1 DPR %2 dark %3")
                            .arg(zoom).arg(dpr).arg(dark));
                    circular.m_panOffset = demand;
                }
                ++step;
            }
            for (auto* view : {&circular, &linear}) {
                view->resetViewportGesture();
                c.check(view->m_gesture.panFrameStorageOrigin.isNull(), "reset clears circular storage origin");
            }
        }
        linear.m_pdfBenchmarkSink = nullptr;
        circular.setDocument(nullptr);
        linear.setDocument(nullptr);
    }
#endif

    static void tileOverdraw(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        view.setZoomLevel(4.0);
#ifdef SPEEDYNOTE_PDF_BENCHMARK
        struct DrawCounter : PdfBenchmark::PaintSink {
            int draws = 0;
            void pdfDraw(const QRectF&, qreal) override { ++draws; }
            void panFrameBegin(const QPoint&, const QRegion&, qreal) override {}
            void panFrameEnd() override {}
        } counter;
        view.m_pdfBenchmarkSink = &counter;
#endif
        Page* page = document->page(0);
        const QRectF pageRect(QPointF(), page->size);
        view.m_panOffset = view.pagePosition(0) + QPointF(40, 40);
        const QRectF region(20, 20, 220, 180);
        for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) for (int variant : {0, 1, 2, 3}) {
            view.m_pdfTileCache.clear();
            for (int i = 0; i < 2; ++i) {
                PdfTileEntry entry;
                entry.sourceId = page->pdfSourceId; entry.pageIndex = page->pdfPageNumber;
                entry.dpi = view.pdfTileDpi(); entry.regionUnits = region;
                if (i && variant == 1) entry.regionUnits.setWidth(50); // Partial overlap.
                QImage pixels(1760, 1440, i && variant == 2
                    ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32);
                pixels.fill(i ? QColor(20, 80, 220, variant == 2 ? 100 : 255) : QColor(Qt::red));
                entry.pixmap = QPixmap::fromImage(std::move(pixels));
                view.m_pdfTileCache.append(entry);
            }
            const QSize size(qRound(view.width() * dpr), qRound(view.height() * dpr));
            QImage expected(size, QImage::Format_RGB32), actual(size, QImage::Format_RGB32);
            expected.setDevicePixelRatio(dpr); actual.setDevicePixelRatio(dpr);
            expected.fill(Qt::white); actual.fill(Qt::white);
            auto configure = [&](QPainter& painter) {
                if (variant == 3) painter.setOpacity(.5);
                painter.setClipRect(QRect(10, 10, 400, 200));
                painter.translate((view.pagePosition(0) - view.m_panOffset) * view.zoomLevel());
                painter.scale(view.zoomLevel(), view.zoomLevel());
            };
            {
                QPainter painter(&expected); configure(painter);
                for (const auto& tile : view.m_pdfTileCache)
                    painter.drawPixmap(tile.regionUnits, tile.pixmap, QRectF(tile.pixmap.rect()));
            }
            {
                QPainter painter(&actual); configure(painter);
#ifdef SPEEDYNOTE_PDF_BENCHMARK
                counter.draws = 0;
#endif
                view.drawCachedPdfTiles(painter, page, 0, pageRect);
            }
#ifdef SPEEDYNOTE_PDF_BENCHMARK
            c.check(counter.draws == (variant == 0 ? 1 : 2),
                    "skip fully obscured blits but retain partial, transparent and reduced-opacity layers");
#endif
            c.compareImages(actual, expected, QStringLiteral("opaque/partial/transparent tile overdraw %1 DPR %2")
                .arg(variant).arg(dpr));
        }
#ifdef SPEEDYNOTE_PDF_BENCHMARK
        view.m_pdfBenchmarkSink = nullptr;
#endif
        view.setDocument(nullptr);
    }

    // Independent old allocate-and-copy path checks both pixels and ownership.
    static QImage copiedRaster(MuPdfProvider& provider, int index, qreal dpi, const QRectF& region) {
        fz_context* ctx = provider.m_ctx;
        fz_page* page = nullptr;
        fz_pixmap* pixmap = nullptr;
        fz_device* device = nullptr;
        QImage result;
        fz_var(page); fz_var(pixmap); fz_var(device);
        fz_try(ctx) {
            page = fz_load_page(ctx, provider.m_doc, index);
            const fz_rect bounds = fz_bound_page(ctx, page);
            fz_rect clip = bounds;
            const float scale = float(dpi / 72.0);
            fz_matrix ctm = fz_scale(scale, scale);
            if (!region.isEmpty()) {
                clip = fz_intersect_rect(bounds, fz_make_rect(bounds.x0 + float(region.x()),
                    bounds.y0 + float(region.y()), bounds.x0 + float(region.right()), bounds.y0 + float(region.bottom())));
                ctm.e -= clip.x0 * scale; ctm.f -= clip.y0 * scale;
            }
            const fz_irect bbox = fz_round_rect(fz_transform_rect(clip, ctm));
            pixmap = fz_new_pixmap_with_bbox(ctx, fz_device_bgr(ctx), bbox, nullptr, 1);
            fz_clear_pixmap_with_value(ctx, pixmap, 255);
            device = fz_new_draw_device(ctx, ctm, pixmap);
            fz_run_page(ctx, page, device, fz_identity, nullptr);
            fz_close_device(ctx, device);
            result = QImage(bbox.x1 - bbox.x0, bbox.y1 - bbox.y0, QImage::Format_ARGB32);
            if (result.isNull()) fz_throw(ctx, FZ_ERROR_GENERIC, "Reference image allocation failed");
            const auto* samples = fz_pixmap_samples(ctx, pixmap);
            const int stride = fz_pixmap_stride(ctx, pixmap);
            for (int y = 0; y < result.height(); ++y) {
                auto* row = reinterpret_cast<QRgb*>(result.scanLine(y));
                for (int x = 0; x < result.width(); ++x) {
                    const auto* px = samples + y * stride + x * 4;
                    row[x] = qRgba(px[2], px[1], px[0], px[3]);
                }
            }
        }
        fz_always(ctx) {
            fz_drop_device(ctx, device); fz_drop_pixmap(ctx, pixmap); fz_drop_page(ctx, page);
        }
        fz_catch(ctx) { return {}; }
        return result;
    }

    static void rasterOwnership(const QString& path, Checks& c) {
        MuPdfProvider reference(path);
        for (int page = 0; page < 3; ++page) for (qreal dpi : {72.0, 144.0, 384.0}) {
            const QRectF region = dpi == 384 ? QRectF(7.25, 12.5, 90.5, 110.25) : QRectF();
            const QImage expected = copiedRaster(reference, page, dpi, region);
            QImage actual;
            {
                MuPdfProvider provider(path);
                actual = region.isEmpty() ? provider.renderPageToImage(page, dpi)
                                         : provider.renderPageRegionToImage(page, dpi, region);
                provider.trimStore();
            }
            c.check(!expected.isNull() && !actual.isNull() && !actual.hasAlphaChannel(),
                    "raster result is opaque and survives provider destruction");
            c.compareImages(actual.convertToFormat(QImage::Format_ARGB32), expected,
                    QStringLiteral("owned raster matches legacy copy page %1 DPI %2").arg(page).arg(dpi));
            const QImage shared = actual;
            QImage darkReference = expected.copy();
            DarkModeUtils::invertImageLightness(actual);
            DarkModeUtils::invertImageLightness(darkReference);
            c.compareImages(actual.convertToFormat(QImage::Format_ARGB32), darkReference,
                    QStringLiteral("opaque dark pixels match ARGB32 page %1 DPI %2").arg(page).arg(dpi));
            c.compareImages(shared.convertToFormat(QImage::Format_ARGB32), expected,
                    QStringLiteral("dark conversion detaches shared raster page %1 DPI %2").arg(page).arg(dpi));
        }
    }

    static void textClipPreservation(Checks& c) {
        // Compare the exact same text transform. Windows glyph subpixel phase
        // can round differently after changing translation, even at a nominal
        // integer physical displacement; that is not a dirty-clip violation.
        // The grid round trip above independently checks accumulated movement.
        for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) for (int version : {0, 1}) {
            TextBoxObject text;
            text.text = QStringLiteral("**Pan clip:** overlapping translucent text");
            text.textLayoutVersion = version;
            text.fontSize = 16;
            text.position = QPointF(20.3, 24.7);
            text.size = QSizeF(250, 100);
            text.fontColor = QColor(30, 50, 150, 120);
            text.backgroundColor = QColor(180, 210, 240, 100);
            QImage expected(QSize(qRound(320 * dpr), qRound(180 * dpr)), QImage::Format_RGB32);
            expected.setDevicePixelRatio(dpr);
            expected.fill(Qt::white);
            {
                QPainter painter(&expected);
                painter.setRenderHint(QPainter::Antialiasing, true);
                text.render(painter, 1.0);
            }
            QImage actual = expected.copy();
            const QRegion strips = QRegion(QRect(0, 0, 61, actual.height()))
                + QRegion(QRect(0, 91, actual.width(), 17));
            {
                QPainter painter(&actual);
                painter.scale(1 / dpr, 1 / dpr);
                painter.setClipRegion(strips);
                painter.fillRect(actual.rect(), Qt::white);
                painter.scale(dpr, dpr);
                painter.setRenderHint(QPainter::Antialiasing, true);
                text.render(painter, 1.0);
            }
            c.compareImages(actual, expected,
                QStringLiteral("transparent text preserves exact dirty clip: DPR %1 layout %2").arg(dpr).arg(version));
        }
    }

    static void latestDemand(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        if (tiled) view.setZoomLevel(4.0);
        view.m_pdfPreloadTimer->stop();
        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "worker gate starts"); return; }
        const QString source = document->page(0)->pdfSourceId;
        if (!tiled) {
            c.check(view.getCachedPdfPage(source, 0, view.effectivePdfDpi()).isNull()
                    && view.m_pdfPreloadTimer->isActive() && view.m_activePdfWatchers.isEmpty(),
                    "first settled cache miss schedules work without synchronously rendering");
        }
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.size() == 1, "one render is admitted per viewport");
        const auto oldDemand = view.m_pdfRenderObsolete;
        const QPointF target = view.pagePosition(2);
        for (int i = 0; i < 40; ++i) {
            view.setPanOffset(target + QPointF(0, i));
            view.doAsyncPdfPreload();
        }
        view.setPanOffset(target);
        view.m_scrollSettleTimer->stop(); // Keep scrolling active throughout completion.
        c.check(view.m_scrollActive && view.m_activePdfWatchers.size() == 1
                && oldDemand && oldDemand->load(),
                "rapid scroll keeps one job and marks the off-screen queued request obsolete");
        gate.release();
        c.check(waitUntil([&] {
            return view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive()
                && (tiled ? !view.lookupCachedPdfTiles(source, 2, view.pdfTileDpi()).isEmpty()
                          : !view.lookupCachedPdfPage(source, 2, view.effectivePdfDpi()).isNull());
        }), "latest visible content loads while scrolling is still active");
        c.check(view.m_scrollActive && view.m_pdfReservedPixels == 0,
                "progress does not depend on scroll settle and releases pixel reservations");
        c.check(tiled ? view.lookupCachedPdfTiles(source, 0, view.pdfTileDpi()).isEmpty()
                      : view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi()).isNull(),
                "obsolete queued content is not inserted into cache");
    }

    static void cacheRetention(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        // Source order 2, 0, 1 differs from notebook order. With stale page-1
        // entries, distance-from-new-result eviction alternates 2 and 0 forever.
        document->page(0)->pdfPageNumber = 2;
        document->page(1)->pdfPageNumber = 0;
        document->page(2)->pdfPageNumber = 1;
        DocumentViewport view;
        prepare(view, document.get());
        if (tiled) {
            view.setZoomLevel(4.0);
            view.setPanOffset(view.pagePosition(1) - QPointF(0, 45));
            view.m_scrollSettleTimer->stop();
            c.check(view.visiblePages().size() == 2, "tile retention test spans two reordered pages");
        } else {
            view.setPanOffset(view.pagePosition(1) - QPointF(0, 45));
            view.m_scrollSettleTimer->stop();
            c.check(view.visiblePages().size() == 2, "page retention test spans two reordered pages");
        }
        view.updatePdfCacheCapacity();
        view.m_pdfPreloadTimer->stop();
        const QString source = document->page(0)->pdfSourceId;
        QPixmap marker(1, 1);
        marker.fill(Qt::white);
        const int capacity = tiled ? view.m_pdfTileCacheCapacity : view.m_pdfCacheCapacity;
        for (int i = 0; i < capacity; ++i) {
            if (tiled) {
                PdfTileEntry entry;
                entry.sourceId = QStringLiteral("previous-source-%1").arg(i);
                entry.pageIndex = 1;
                entry.dpi = view.pdfTileDpi();
                entry.regionUnits = QRectF(QPointF(0, 0), document->page(0)->size);
                entry.pixmap = marker;
                view.m_pdfTileCache.append(entry);
            } else {
                PdfCacheEntry entry;
                entry.sourceId = QStringLiteral("previous-source-%1").arg(i);
                entry.pageIndex = 1;
                entry.dpi = view.effectivePdfDpi();
                entry.pixmap = marker;
                view.m_pdfCache.append(entry);
            }
        }
        view.doAsyncPdfPreload();
        c.check(waitUntil([&] {
            const bool bothCached = tiled
                ? !view.lookupCachedPdfTiles(source, 2, view.pdfTileDpi()).isEmpty()
                    && !view.lookupCachedPdfTiles(source, 0, view.pdfTileDpi()).isEmpty()
                : !view.lookupCachedPdfPage(source, 2, view.effectivePdfDpi()).isNull()
                    && !view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi()).isNull();
            return bothCached && view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive();
        }), "reordered pages retain current demand and finish without repeated eviction");
        if (tiled) {
            view.cancelAndWaitForBackgroundThreads();
            view.m_pdfTileCache.clear();
            view.m_pdfTileCacheCapacity = 1;
            PdfTileEntry entry;
            entry.sourceId = source;
            entry.pageIndex = 2;
            entry.dpi = view.pdfTileDpi();
            entry.regionUnits = QRectF(QPointF(0, 0), document->page(0)->size);
            entry.pixmap = marker;
            view.insertPdfTile(entry);
            view.doAsyncPdfTilePreload();
            c.check(view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive()
                    && view.m_pdfTileCache.size() == 1 && view.m_pdfTileCache.first().pageIndex == 2,
                    "exhausted tile cache does not replace visible coverage in a render loop");
        }
    }

    static void panBeforeTimer(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        // Exact screen-resolution markers isolate presentation from resampling
        // a tiny bitmap over a fractional A4 rectangle. Page edges align at all
        // tested 100/125/150/200 percent display scales.
        for (int i = 0; i < document->pageCount(); ++i)
            document->setPageSize(i, QSizeF(800, 1120));
        DocumentViewport view;
        view.setAttribute(Qt::WA_DontShowOnScreen);
        view.show();
        prepare(view, document.get());
        for (bool dark : {false, true}) {
            view.setDarkMode(dark);
            view.m_pdfPreloadTimer->stop();
            for (int i = 0; i < document->pageCount(); ++i) {
                PdfCacheEntry entry;
                entry.sourceId = document->page(i)->pdfSourceId;
                entry.pageIndex = document->page(i)->pdfPageNumber;
                entry.dpi = view.effectivePdfDpi();
                const qreal scale = view.zoomLevel() * view.devicePixelRatioF();
                entry.pixmap = QPixmap(qRound(800 * scale), qRound(1120 * scale));
                entry.pixmap.fill(view.paperColorForPage(document->page(i)));
                QPainter marks(&entry.pixmap);
                for (int y = 8; y < 1120; y += 16)
                    marks.fillRect(QRect(qRound(8 * scale), qRound(y * scale),
                        qRound(600 * scale), qRound(4 * scale)), dark ? Qt::white : Qt::black);
                marks.end();
                view.m_pdfCache.append(entry);
            }
            // Start near a page boundary, then cross it in both directions.
            view.setPanOffset(view.pagePosition(1) - QPointF(0, view.height() * .7));
            view.beginPanGesture();
            const QPointF origin = view.m_gesture.targetPan;
            for (qreal travel : {24.5, 80.0, 220.5, 91.0, 12.5, -40.0, 0.0}) {
                view.updatePanGesture(origin + QPointF(0, travel) - view.m_gesture.targetPan);
                view.m_panFrameTimer->stop();
                view.m_gesture.panFrameRefreshDue = false;
                // Force a content update to remain pending: only the exposed
                // strips may be repainted before the timer in this paint.
                view.m_gesture.panFrameDirty = true;
                const QImage actual = view.grabOpaqueViewport().toImage().convertToFormat(QImage::Format_RGB32);
                const QPointF actualPan = view.m_panOffset;
                view.m_panOffset = view.m_gesture.startPan;
                const QImage expected = canvasImage(view, view.devicePixelRatioF());
                view.m_panOffset = actualPan;
                c.compareImages(actual, expected, QStringLiteral("pre-timer pan paper, gap and cached PDF (%1, %2)")
                    .arg(dark).arg(travel));
                c.check(view.m_gesture.panFrameDirty && !view.m_gesture.panFrameRefreshDue,
                        "exposed-strip presentation does not consume a deferred full content refresh");
            }
            view.endPanGesture();
            view.m_pdfPreloadTimer->stop();
        }
        view.setDocument(nullptr);
    }

    static void readAhead(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        document->page(1)->pdfPageNumber = 1;
        DocumentViewport view;
        prepare(view, document.get());
        view.resize(800, 640);
        view.setZoomLevel(tiled ? 4.0 : 1.0);
        view.setPanOffset(view.pagePosition(tiled ? 0 : 1));
        view.m_scrollSettleTimer->stop();
        view.m_pdfPrefetchEnabled = true;
        view.m_pdfReadDirection = QPoint(0, 1);
        const QString source = document->page(0)->pdfSourceId;
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.size() == 1 && !view.m_pdfRenderSpeculative,
                "visible PDF work precedes read-ahead");
        c.check(waitUntil([&] {
            return view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive();
        }), "read-ahead finishes without polling or scroll settle");
        if (tiled) {
            const QRectF forward = view.pdfPrefetchRect().translated(-view.pagePosition(0));
            c.check(view.missingPdfRegions(document->page(0), forward).isEmpty(),
                    "high zoom prepares the next screen at the current DPI");
            const int entries = view.m_pdfTileCache.size();
            const QPointF origin = view.panOffset();
            bool reused = true;
            for (qreal y : {8.0, 16.0, 8.0, 0.0, 16.0, 24.0, 8.0}) {
                view.setPanOffset(origin + QPointF(0, y));
                view.doAsyncPdfPreload();
                reused &= view.m_activePdfWatchers.isEmpty() && view.m_pdfTileCache.size() == entries;
            }
            c.check(reused, "small down-up-down reading reuses the prepared regions");
        } else {
            c.check(!view.lookupCachedPdfPage(source, 1, view.effectivePdfDpi()).isNull()
                    && !view.lookupCachedPdfPage(source, 2, view.effectivePdfDpi()).isNull()
                    && view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi()).isNull(),
                    "ordinary scrolling prepares exactly one forward page");
            view.setPanOffset(view.pagePosition(2));
            view.doAsyncPdfPreload();
            view.setPanOffset(view.pagePosition(1));
            // Suppress new backward speculation to isolate return-cache reuse.
            view.m_pdfPrefetchEnabled = false;
            view.doAsyncPdfPreload();
            c.check(view.m_activePdfWatchers.isEmpty()
                    && !view.lookupCachedPdfPage(source, 1, view.effectivePdfDpi()).isNull(),
                    "returning to the previous page reuses its cached image");
        }
        view.m_pointerActive = true;
        c.check(!view.canPrefetchPdf(), "pen contact suppresses new speculative PDF work");
        view.m_pointerActive = false;
        view.setDocument(nullptr);
    }

    static void prefetchCancellation(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        document->page(1)->pdfPageNumber = 1;
        DocumentViewport view;
        prepare(view, document.get());
        view.setPanOffset(view.pagePosition(1));
        view.m_scrollSettleTimer->stop();
        view.m_pdfPrefetchEnabled = true;
        PdfCacheEntry current;
        current.sourceId = document->page(1)->pdfSourceId;
        current.pageIndex = 1; current.dpi = view.effectivePdfDpi();
        current.pixmap = QPixmap(1, 1); current.pixmap.fill(Qt::white);
        view.m_pdfCache.append(current);
        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "prefetch cancellation worker gate starts"); return; }
        view.doAsyncPdfPreload();
        const auto obsolete = view.m_pdfRenderObsolete;
        c.check(view.m_activePdfWatchers.size() == 1 && view.m_pdfRenderSpeculative
                && view.m_pdfRenderPageIndex == 2,
                "one queued forward page is admitted after visible coverage");
        view.setPanOffset(view.pagePosition(1) + QPointF(0, 5));
        c.check(obsolete && !obsolete->load(), "small continuing movement preserves forward prefetch");
        view.setPanOffset(view.pagePosition(1) - QPointF(0, 64));
        view.m_scrollSettleTimer->stop();
        c.check(obsolete && obsolete->load(), "reversal cancels queued content outside the new horizon");
        gate.release();
        c.check(waitUntil([&] {
            return view.m_activePdfWatchers.isEmpty() && !view.m_pdfPreloadTimer->isActive();
        }), "visible return demand progresses after obsolete prefetch");
        c.check(view.lookupCachedPdfPage(current.sourceId, 2, current.dpi).isNull(),
                "cancelled queued prefetch is not rendered into the cache");
        view.setDocument(nullptr);
    }

    static void readAheadRetention(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        document->page(1)->pdfPageNumber = 1;
        DocumentViewport view;
        prepare(view, document.get());
        view.setPanOffset(view.pagePosition(1));
        view.m_pdfPreloadTimer->stop();
        view.m_scrollSettleTimer->stop();
        const QString source = document->page(0)->pdfSourceId;
        QPixmap marker(8, 8);
        marker.fill(Qt::white);
        for (int page : {0, 2, 1}) {
            PdfCacheEntry entry;
            entry.sourceId = source; entry.pageIndex = page;
            entry.dpi = view.effectivePdfDpi(); entry.pixmap = marker;
            view.m_pdfCache.append(entry);
        }
        view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi(), true);
        c.check(view.pdfPageCacheEvictionIndex() == 1,
                "recently viewed earlier insertion outlives unused newer prefetch");
        view.m_pdfCacheCapacity = 3;
        c.check(!view.makePdfPageCacheRoom(256, true, false) && view.m_pdfCache.size() == 3,
                "prefetch cannot evict current and adjacent return content");
        c.check(!view.makePdfPageCacheRoom(DocumentViewport::kPdfPageBudgetBytes + 1, true, true)
                && view.m_pdfCache.size() == 3,
                "over-budget admission leaves existing cache untouched");

        view.setZoomLevel(4.0);
        view.setPanOffset(view.pagePosition(1) + QPointF(0, 50));
        view.m_pdfPreloadTimer->stop();
        const QPointF origin = view.pagePosition(1);
        const QRectF visible = view.visibleRect().translated(-origin)
            .intersected(QRectF(QPointF(), document->page(1)->size));
        const qreal half = visible.height() / 2;
        for (int i = 0; i < 2; ++i) {
            PdfTileEntry entry;
            entry.sourceId = source; entry.pageIndex = 1; entry.dpi = view.pdfTileDpi();
            entry.regionUnits = QRectF(visible.x(), visible.y() + half * i, visible.width(), half);
            entry.pixmap = marker;
            view.m_pdfTileCache.append(entry);
        }
        c.check(!visible.isEmpty() && view.missingPdfRegions(document->page(1), visible).isEmpty(),
                "two partial regions jointly satisfy the visible request");
        c.check(view.protectedPdfTiles(false).size() == 2,
                "eviction preserves both contributors to visible coverage");
        view.doAsyncPdfTilePreload();
        c.check(view.m_activePdfWatchers.isEmpty(), "combined cache coverage does not trigger another render");
        view.m_pdfTileCacheCapacity = 2;
        c.check(!view.makePdfTileCacheRoom(256, true, true) && view.m_pdfTileCache.size() == 2,
                "read-ahead declines when all region slots serve visible content");
        PdfTileEntry replacement = view.m_pdfTileCache.first();
        replacement.regionUnits = visible;
        view.m_pdfTileCacheCapacity = 1;
        view.insertPdfTile(replacement);
        c.check(view.m_pdfTileCache.size() == 1
                && view.missingPdfRegions(document->page(1), visible).isEmpty(),
                "a complete visible result can atomically replace partial contributors");
        view.setDocument(nullptr);
    }

    static void regionReuse(const QString& path, Checks& c) {
        MuPdfProvider direct(path), cached(path, true);
        for (int page : {0, 0, 1, 2, 0}) {
            for (qreal dpi : {72.0, 144.0, 384.0}) {
                for (const QRectF& region : {QRectF(0, 0, 120, 100), QRectF(20.25, 30.5, 200, 150)}) {
                    const QImage expected = direct.renderPageRegionToImage(page, dpi, region);
                    const QImage actual = cached.renderPageRegionToImage(page, dpi, region);
                    c.check(!actual.isNull() && actual == expected, "cached region pixels match direct rendering");
                    c.check(cached.cachedRegionPage() == page, "one display list tracks the requested source page");
                    c.check(cached.imageRegions(page, dpi) == direct.imageRegions(page, dpi),
                            "display-list image masks match direct page masks");
                    cached.trimStore();
                    c.check(cached.cachedRegionPage() == page, "small display list survives store trimming");
                }
            }
        }
        cached.clearRegionCache();
        cached.m_regionCacheLimit = 1; // Existing context already exceeds this.
        const QRectF region(0, 0, 120, 100);
        const QImage expected = direct.renderPageRegionToImage(0, 144, region);
        for (int n = 0; n < 2; ++n) {
            const QImage actual = cached.renderPageRegionToImage(0, 144, region);
            c.check(!actual.isNull() && actual == expected && cached.cachedRegionPage() < 0,
                    "cache budget rejection preserves the direct render path");
        }
        cached.m_regionCacheLimit = 32u * 1024u * 1024u;
        cached.renderPageRegionToImage(1, 72, region);
        c.check(cached.cachedRegionPage() == 1, "another page can cache after rejection");
        cached.renderPageToImage(0, 72);
        c.check(cached.cachedRegionPage() < 0, "whole-page mode releases the region list");
    }

    static bool writeGeometryPdf(const QString& path) {
        // QPdfWriter normalizes page geometry. Explicit PDF boxes/rotation
        // exercise MuPDF's transformed page space and fractional clip edges.
        const QByteArray content = "0.2 0.6 0.8 rg -50 -30 400 530 re f\n"
            "1 0 0 RG 3.5 w -40 -20 m 330 470 l S\n"
            "0 1 0 RG 0.4 w 20 400 m 100 80 250 350 300 20 c S\n";
        QVector<QByteArray> objects{
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Count 3 /Kids [4 0 R 5 0 R 6 0 R] >>",
            QByteArray("<< /Length ") + QByteArray::number(qint64(content.size())) + ">>\nstream\n"
                + content + "endstream"};
        for (int rotation : {0, 90, 270}) {
            objects.append(QByteArray("<< /Type /Page /Parent 2 0 R /MediaBox [-50 -30 350 500] "
                "/CropBox [-25 -15 310 450] /Rotate ") + QByteArray::number(rotation)
                + " /Resources << >> /Contents 3 0 R >>");
        }
        QByteArray bytes("%PDF-1.4\n");
        QByteArray table("0000000000 65535 f \n");
        for (int i = 0; i < objects.size(); ++i) {
            table += QByteArray::number(qint64(bytes.size())).rightJustified(10, '0') + " 00000 n \n";
            bytes += QByteArray::number(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
        }
        const auto xref = bytes.size();
        bytes += "xref\n0 7\n" + table + "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n"
            + QByteArray::number(qint64(xref)) + "\n%%EOF\n";
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
    }

    static void completedResultReuse(const QString& path, Checks& c, bool tiled) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        if (tiled) view.setZoomLevel(4.0);
        const QPointF origin = view.panOffset();
        view.doAsyncPdfPreload();
        if (view.m_activePdfWatchers.size() != 1) { c.check(false, "completed reuse job admitted"); return; }
        auto* watcher = view.m_activePdfWatchers.first();
        watcher->waitForFinished(); // Leave the GUI callback undelivered.
        view.setPanOffset(view.pagePosition(2));
        view.m_scrollSettleTimer->stop();
        QCoreApplication::sendPostedEvents(watcher);
        const QString source = document->page(0)->pdfSourceId;
        c.check(tiled ? !view.lookupCachedPdfTiles(source, 0, view.pdfTileDpi()).isEmpty()
                      : !view.lookupCachedPdfPage(source, 0, view.effectivePdfDpi()).isNull(),
                "completed valid content survives moving off-screen before its callback");
        view.setPanOffset(origin);
        view.m_scrollSettleTimer->stop();
        view.doAsyncPdfPreload();
        c.check(view.m_activePdfWatchers.isEmpty(), "return to completed content needs no second render");
    }

    static void workerDarkMode(const QString& path, Checks& c, bool tiled, bool skipImages) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport view;
        prepare(view, document.get());
        view.setPdfDarkModeEnabled(true);
        view.setDarkMode(true);
        view.setSkipImageMasking(skipImages);
        if (tiled) view.setZoomLevel(4.0);
        view.doAsyncPdfPreload();
        if (view.m_activePdfWatchers.size() != 1) { c.check(false, "dark worker job admitted"); return; }
        auto* watcher = view.m_activePdfWatchers.first();
        watcher->waitForFinished();
        const QImage actual = watcher->result();
        MuPdfProvider reference(path);
        const qreal dpi = tiled ? view.pdfTileDpi() : view.effectivePdfDpi();
        QRectF region;
        if (tiled) {
            const auto tile = view.pdfTileRegionForPage(document->page(0), 0);
            region = QRectF(tile.xPt, tile.yPt, tile.wPt, tile.hPt);
        }
        QImage expected = tiled ? reference.renderPageRegionToImage(0, dpi, region)
                                : reference.renderPageToImage(0, dpi);
        auto masks = reference.imageRegions(0, dpi);
        if (tiled) {
            QVector<QRect> clipped;
            for (const QRect& mask : masks) {
                const QRect part = mask.translated(-qRound(region.x() * dpi / 72.0),
                    -qRound(region.y() * dpi / 72.0)).intersected(expected.rect());
                if (!part.isEmpty()) clipped.append(part);
            }
            masks = clipped;
        }
        c.check(!masks.isEmpty(), "dark worker sample contains a raster image");
        if (skipImages) masks.clear();
        DarkModeUtils::invertImageLightness(expected, masks);
        c.check(!actual.isNull() && actual == expected,
                "worker returns final dark pixels respecting the image-mask setting before GUI callback");
        // A completed image waiting for delivery is still stale after a theme
        // change, even though moving off-screen alone now allows its reuse.
        view.setDarkMode(false);
        QCoreApplication::sendPostedEvents(watcher);
        c.check(view.m_pdfCache.isEmpty() && view.m_pdfTileCache.isEmpty(),
                "theme change rejects a completed dark image before cache insertion");
        view.cancelAndWaitForBackgroundThreads();
    }

    static void sharedAdmission(const QString& path, Checks& c) {
        auto document = open(path, c);
        if (!document) return;
        DocumentViewport a, b, d;
        for (auto* view : {&a, &b, &d}) prepare(*view, document.get());
        WorkerGate gate;
        if (!gate.ready()) { c.check(false, "worker gate starts"); return; }
        for (auto* view : {&a, &b, &d}) view->doAsyncPdfPreload();
        const int admitted = a.m_activePdfWatchers.size() + b.m_activePdfWatchers.size()
            + d.m_activePdfWatchers.size();
        c.check(admitted > 0 && admitted <= 2 && d.m_activePdfWatchers.isEmpty(),
                "multiple viewports share the process-wide admission bound");
        // Remove a waiter, then re-register it; a dead queue head must not
        // strand later viewports, and repeated demand must not duplicate it.
        // Withdraw the waiting demand directly; a document reset also schedules
        // auto-fit, which changes the pose and needs a paint on a visible UI.
        // Document switching is covered separately above.
        d.withdrawPdfRenderDemand();
        d.doAsyncPdfPreload();
        gate.release();
        const bool progressed = waitUntil([&] {
            for (auto* view : {&a, &b, &d}) {
                if ((view->m_pdfCache.isEmpty() && view->m_pdfTileCache.isEmpty())
                    || !view->m_activePdfWatchers.isEmpty()
                    || view->m_pdfPreloadTimer->isActive()) return false;
            }
            return true;
        });
        c.check(progressed, "all waiting viewports progress without polling or more user input");
        if (!progressed) {
            for (auto* view : {&a, &b, &d}) {
                c.diagnostics.append(QJsonObject{{"check", "shared admission"}, {"zoom", view->m_zoomLevel},
                    {"dpr", view->devicePixelRatioF()}, {"whole", view->m_pdfCache.size()},
                    {"tiles", view->m_pdfTileCache.size()}, {"pending", view->m_activePdfWatchers.size()},
                    {"failed_requests", view->m_failedPdfRequests.size()}, {"visible_pages", view->visiblePages().size()}});
            }
        }
        c.check(a.m_pdfReservedPixels == 0 && b.m_pdfReservedPixels == 0 && d.m_pdfReservedPixels == 0,
                "shared admission releases all reservations");
    }

public:
    static int run(const QString& reportPath) {
        if (reportPath.isEmpty() || QFileInfo::exists(reportPath)) return 2;
        QTemporaryDir temporary;
        if (!temporary.isValid()) return 2;
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temporary.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, temporary.path());
        Checks c;
        c.outputBase = QFileInfo(reportPath).absoluteFilePath();
        const QString pdfPath = temporary.filePath("pages.pdf");
        {
            QPdfWriter writer(pdfPath);
            writer.setResolution(96);
            writer.setPageSize(QPageSize(QPageSize::A4));
            QPainter painter(&writer);
            for (int page = 0; page < 3; ++page) {
                if (page) c.check(writer.newPage(), "PDF writer creates another page");
                painter.fillRect(0, 0, writer.width(), writer.height(), Qt::white);
                painter.drawText(QPoint(30, 50), QStringLiteral("PDF lifecycle page %1").arg(page));
                QImage photo(32, 32, QImage::Format_RGB32);
                photo.fill(QColor(90, 120, 150));
                painter.drawImage(QRect(10, 10, 64, 48), photo);
                painter.save();
                painter.setOpacity(0.4);
                painter.fillRect(QRect(95, 75, 65, 40), Qt::red);
                painter.restore();
            }
            c.check(painter.end(), "PDF painter finishes");
        }
        wholePages(pdfPath, c);
        invalidation(pdfPath, c, false);
        invalidation(pdfPath, c, true);
        documentSwitchAndShutdown(pdfPath, c);
        repaint(pdfPath, c);
        livePan(pdfPath, c, false);
        livePan(pdfPath, c, true);
        panPixelAlignment(pdfPath, c);
        panBeforeTimer(pdfPath, c);
        panLocalDamage(pdfPath, c);
#ifdef SPEEDYNOTE_PDF_BENCHMARK
        panCircularStorage(pdfPath, c);
        panCircularStorage(pdfPath, c, true);
#endif
        edgelessLivePan(c);
        tileOverdraw(pdfPath, c);
        rasterOwnership(pdfPath, c);
        textClipPreservation(c);
        latestDemand(pdfPath, c, false);
        latestDemand(pdfPath, c, true);
        cacheRetention(pdfPath, c, false);
        cacheRetention(pdfPath, c, true);
        readAhead(pdfPath, c, false);
        readAhead(pdfPath, c, true);
        prefetchCancellation(pdfPath, c);
        readAheadRetention(pdfPath, c);
        regionReuse(pdfPath, c);
        const QString geometryPath = temporary.filePath("geometry.pdf");
        const bool geometryWritten = writeGeometryPdf(geometryPath);
        c.check(geometryWritten, "writes rotated/cropped PDF for region comparisons");
        if (geometryWritten) {
            regionReuse(geometryPath, c);
            rasterOwnership(geometryPath, c);
        }
        completedResultReuse(pdfPath, c, false);
        completedResultReuse(pdfPath, c, true);
        workerDarkMode(pdfPath, c, false, false);
        workerDarkMode(pdfPath, c, true, false);
        workerDarkMode(pdfPath, c, false, true);
        workerDarkMode(pdfPath, c, true, true);
        sharedAdmission(pdfPath, c);
        QSaveFile report(reportPath);
        if (!report.open(QIODevice::WriteOnly)) return 2;
        const QByteArray bytes = QJsonDocument(QJsonObject{{"passed", c.passed}, {"checks", c.results},
            {"diagnostics", c.diagnostics}}).toJson();
        if (report.write(bytes) != bytes.size() || !report.commit()) return 2;
        return c.passed ? 0 : 1;
    }
};
