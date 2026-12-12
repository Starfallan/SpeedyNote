// ============================================================================
// MuPdfProvider - MuPDF implementation of PdfProvider
// ============================================================================

#include "MuPdfProvider.h"
#include "PdfCacheAllocator.h"
#ifdef SPEEDYNOTE_PDF_BENCHMARK
#include "../benchmarks/PdfBenchmarkSupport.h"
#endif

#include "MuPdfLocks.h"

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include <QDebug>
#include <QFile>
#include <QMutexLocker>
#include <utility>

// CJK detection shared with PdfSearchEngine / DocumentViewport / OCR engines
// so the "one PdfTextBox per CJK glyph" rule below stays consistent with the
// space-joining heuristics used elsewhere.
#include "../ocr/OcrTextBlock.h"

// ============================================================================
// Construction / Destruction
// ============================================================================

static constexpr size_t SN_MUPDF_STORE_MAX = 32 << 20; // 32 MiB

struct MuPdfProvider::RegionCache {
    PdfCacheAllocator allocator;
    fz_display_list* list = nullptr;
    int pageIndex = -1;
    int rejectedPage = -1;
};

MuPdfProvider::MuPdfProvider(const QString& pdfPath, bool cacheRegions)
    : m_path(pdfPath)
{
    // Create MuPDF context. BUG-Q003: the shared lock handlers are mandatory —
    // MuPDF's OpenJPEG/HarfBuzz/FreeType globals are only safe when every
    // context in the process serialises through the same mutexes.
    if (cacheRegions) m_regionCache = std::make_unique<RegionCache>();
    fz_alloc_context allocator = {m_regionCache ? &m_regionCache->allocator : nullptr,
        PdfCacheAllocator::allocate, PdfCacheAllocator::reallocate, PdfCacheAllocator::release};
    m_ctx = fz_new_context(m_regionCache ? &allocator : nullptr, snMuPdfLocks(), SN_MUPDF_STORE_MAX);
    if (!m_ctx) {
        qWarning() << "MuPdfProvider: Failed to create MuPDF context";
        return;
    }
    
    // Register document handlers (PDF, XPS, etc.)
    fz_try(m_ctx) {
        fz_register_document_handlers(m_ctx);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Failed to register document handlers";
        fz_drop_context(m_ctx);
        m_ctx = nullptr;
        return;
    }
    
    // Open the document
    QByteArray pathUtf8 = pdfPath.toUtf8();
    fz_try(m_ctx) {
        m_doc = fz_open_document(m_ctx, pathUtf8.constData());
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Failed to open" << pdfPath 
                   << "-" << fz_caught_message(m_ctx);
        // FIX: Drop context to prevent memory leak when document fails to open
        fz_drop_context(m_ctx);
        m_ctx = nullptr;
        return;
    }
    
    // Cache page count
    fz_try(m_ctx) {
        m_pageCount = fz_count_pages(m_ctx, m_doc);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Failed to get page count";
        m_pageCount = 0;
    }
    #ifdef SPEEDYNOTE_DEBUG
    qDebug() << "MuPdfProvider: Loaded" << pdfPath << "with" << m_pageCount << "pages";
    #endif
}

MuPdfProvider::~MuPdfProvider()
{
    clearRegionCache();
    if (m_doc) {
        fz_drop_document(m_ctx, m_doc);
        m_doc = nullptr;
    }
    if (m_ctx) {
        fz_drop_context(m_ctx);
        m_ctx = nullptr;
    }
}

// ============================================================================
// Document Info
// ============================================================================

bool MuPdfProvider::isValid() const
{
    return m_ctx != nullptr && m_doc != nullptr && m_pageCount > 0;
}

bool MuPdfProvider::isLocked() const
{
    if (!m_doc) return false;
    
    // Check if document needs password
    int needs = fz_needs_password(m_ctx, m_doc);
    return needs != 0;
}

int MuPdfProvider::pageCount() const
{
    return m_pageCount;
}

QString MuPdfProvider::title() const
{
    return getMetadata("info:Title");
}

QString MuPdfProvider::author() const
{
    return getMetadata("info:Author");
}

QString MuPdfProvider::subject() const
{
    return getMetadata("info:Subject");
}

QString MuPdfProvider::filePath() const
{
    return m_path;
}

QString MuPdfProvider::getMetadata(const char* key) const
{
    if (!isValid()) return QString();
    
    char buf[256] = {0};
    fz_try(m_ctx) {
        fz_lookup_metadata(m_ctx, m_doc, key, buf, sizeof(buf));
    }
    fz_catch(m_ctx) {
        return QString();
    }
    
    return QString::fromUtf8(buf);
}

// ============================================================================
// Outline (Table of Contents)
// ============================================================================

bool MuPdfProvider::hasOutline() const
{
    if (!isValid()) return false;
    
    fz_outline* ol = nullptr;
    fz_try(m_ctx) {
        ol = fz_load_outline(m_ctx, m_doc);
    }
    fz_catch(m_ctx) {
        return false;
    }
    
    bool has = (ol != nullptr);
    if (ol) {
        fz_drop_outline(m_ctx, ol);
    }
    return has;
}

QVector<PdfOutlineItem> MuPdfProvider::outline() const
{
    if (!isValid()) return {};
    
    fz_outline* ol = nullptr;
    fz_try(m_ctx) {
        ol = fz_load_outline(m_ctx, m_doc);
    }
    fz_catch(m_ctx) {
        return {};
    }
    
    QVector<PdfOutlineItem> result = convertOutline(ol);
    
    if (ol) {
        fz_drop_outline(m_ctx, ol);
    }
    
    return result;
}

QVector<PdfOutlineItem> MuPdfProvider::convertOutline(fz_outline* ol) const
{
    QVector<PdfOutlineItem> items;
    
    while (ol) {
        PdfOutlineItem item;
        QString rawTitle = QString::fromUtf8(ol->title ? ol->title : "");
        QString cleaned;
        cleaned.reserve(rawTitle.size());
        for (const QChar ch : rawTitle) {
            if (ch.isPrint() && ch != QChar(0xFFFD)) {
                cleaned.append(ch);
            }
        }
        item.title = cleaned.trimmed();
        item.isOpen = ol->is_open;
        
        // Get destination page
        if (ol->page.page >= 0) {
            item.targetPage = ol->page.page;
        } else {
            item.targetPage = -1;
        }
        
        // Convert children recursively
        if (ol->down) {
            item.children = convertOutline(ol->down);
        }
        
        items.append(item);
        ol = ol->next;
    }
    
    return items;
}

// ============================================================================
// Page Info
// ============================================================================

QSizeF MuPdfProvider::pageSize(int pageIndex) const
{
    QMutexLocker locker(&m_mutex);
    
    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return QSizeF();
    }

    if (pdf_document* pdf = pdf_specifics(m_ctx, m_doc)) {
        QSizeF fastSize;
        bool ok = false;
        fz_try(m_ctx) {
            pdf_obj* pageObj = pdf_lookup_page_obj(m_ctx, pdf, pageIndex);
            if (pageObj) {
                pdf_obj* mediaObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(MediaBox));
                if (mediaObj) {
                    fz_rect box = fz_normalize_rect(pdf_to_rect(m_ctx, mediaObj));
                    pdf_obj* cropObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(CropBox));
                    if (cropObj) {
                        fz_rect crop = fz_normalize_rect(pdf_to_rect(m_ctx, cropObj));
                        fz_rect clipped = fz_intersect_rect(box, crop);
                        if (!fz_is_empty_rect(clipped)) {
                            box = clipped;
                        }
                    }
                    float w = box.x1 - box.x0;
                    float h = box.y1 - box.y0;
                    if (w > 0.0f && h > 0.0f) {
                        pdf_obj* userUnitObj = pdf_dict_gets(m_ctx, pageObj, "UserUnit");
                        if (userUnitObj) {
                            const float userUnit = pdf_to_real(m_ctx, userUnitObj);
                            if (userUnit > 0.0f) {
                                w *= userUnit;
                                h *= userUnit;
                            }
                        }
                        pdf_obj* rotObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(Rotate));
                        if (rotObj) {
                            const int rot = ((pdf_to_int(m_ctx, rotObj) % 360) + 360) % 360;
                            if (rot == 90 || rot == 270) {
                                std::swap(w, h);
                            }
                        }
                        fastSize = QSizeF(w, h);
                        ok = true;
                    }
                }
            }
        }
        fz_catch(m_ctx) {
            ok = false;
        }
        if (ok) {
            return fastSize;
        }
    }
    
    fz_rect bounds = fz_empty_rect;
    fz_try(m_ctx) {
        fz_page* page = fz_load_page(m_ctx, m_doc, pageIndex);
        bounds = fz_bound_page(m_ctx, page);
        fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx) {
        return QSizeF();
    }
    
    return QSizeF(bounds.x1 - bounds.x0, bounds.y1 - bounds.y0);
}

QVector<QSizeF> MuPdfProvider::allPageSizes() const
{
    QMutexLocker locker(&m_mutex);
    QVector<QSizeF> sizes;
    if (!isValid() || m_pageCount <= 0) {
        return sizes;
    }

    sizes.resize(m_pageCount);
    pdf_document* pdf = pdf_specifics(m_ctx, m_doc);

    for (int i = 0; i < m_pageCount; ++i) {
        bool ok = false;
        if (pdf) {
            fz_try(m_ctx) {
                pdf_obj* pageObj = pdf_lookup_page_obj(m_ctx, pdf, i);
                if (pageObj) {
                    pdf_obj* mediaObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(MediaBox));
                    if (mediaObj) {
                        fz_rect box = fz_normalize_rect(pdf_to_rect(m_ctx, mediaObj));
                        pdf_obj* cropObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(CropBox));
                        if (cropObj) {
                            fz_rect crop = fz_normalize_rect(pdf_to_rect(m_ctx, cropObj));
                            fz_rect clipped = fz_intersect_rect(box, crop);
                            if (!fz_is_empty_rect(clipped)) {
                                box = clipped;
                            }
                        }
                        float w = box.x1 - box.x0;
                        float h = box.y1 - box.y0;
                        if (w > 0.0f && h > 0.0f) {
                            pdf_obj* userUnitObj = pdf_dict_gets(m_ctx, pageObj, "UserUnit");
                            if (userUnitObj) {
                                const float userUnit = pdf_to_real(m_ctx, userUnitObj);
                                if (userUnit > 0.0f) {
                                    w *= userUnit;
                                    h *= userUnit;
                                }
                            }
                            pdf_obj* rotObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(Rotate));
                            if (rotObj) {
                                const int rot = ((pdf_to_int(m_ctx, rotObj) % 360) + 360) % 360;
                                if (rot == 90 || rot == 270) {
                                    std::swap(w, h);
                                }
                            }
                            sizes[i] = QSizeF(w, h);
                            ok = true;
                        }
                    }
                }
            }
            fz_catch(m_ctx) {
                ok = false;
            }
        }

        if (!ok) {
            fz_rect bounds = fz_empty_rect;
            fz_try(m_ctx) {
                fz_page* page = fz_load_page(m_ctx, m_doc, i);
                bounds = fz_bound_page(m_ctx, page);
                fz_drop_page(m_ctx, page);
            }
            fz_catch(m_ctx) {
                bounds = fz_empty_rect;
            }
            if (!fz_is_empty_rect(bounds)) {
                sizes[i] = QSizeF(bounds.x1 - bounds.x0, bounds.y1 - bounds.y0);
            }
        }
    }

    return sizes;
}

// ============================================================================
// Rendering
// ============================================================================

namespace {

/**
 * @brief The pixel/axis budget for a single rasterisation.
 *
 * Guards the raster backend against pathological page or region geometries.
 * It is applied to whatever is being rasterised -- a whole page in the
 * non-tiled path, one visible region in the tiled path -- so the tiled path can
 * afford a much higher DPI without ever approaching this ceiling.
 */
constexpr int    kMaxRasterAxis   = 30000;              // raster-backend safe
constexpr qint64 kMaxRasterPixels = 64LL * 1024 * 1024; // ~64 MP (~256 MB BGRA)

bool rasterWithinBudget(int width, int height)
{
    if (width <= 0 || height <= 0)
        return false;
    if (width > kMaxRasterAxis || height > kMaxRasterAxis)
        return false;
    return qint64(width) * qint64(height) <= kMaxRasterPixels;
}

/**
 * @brief Let MuPDF rasterise into storage owned by the returned QImage.
 *
 * Allocates @p out and throws (via fz_throw) on failure, so it must be called
 * inside an fz_try block -- it cannot return a value early without skipping the
 * enclosing fz_always cleanup.
 */
fz_pixmap* pixmapForQImage(fz_context* ctx, fz_irect bbox, QImage& out)
{
    const int width = bbox.x1 - bbox.x0;
    const int height = bbox.y1 - bbox.y0;
    // Page backgrounds are cleared to opaque white below. Source transparency
    // is composited onto it by MuPDF, so Qt need not scan/convert alpha again.
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    out = QImage(width, height, QImage::Format_RGB32);
    fz_colorspace* colorspace = fz_device_bgr(ctx);
#else
    out = QImage(width, height, QImage::Format_RGBX8888);
    fz_colorspace* colorspace = fz_device_rgb(ctx);
#endif
    if (out.isNull() || out.bytesPerLine() != qint64(width) * 4) {
        fz_throw(ctx, FZ_ERROR_GENERIC, "Failed to allocate QImage");
    }
    // The supplied-data API borrows the pixels; fz_drop_pixmap never frees
    // them. Keep out unique and untouched until the device and pixmap have
    // been dropped in fz_always, including on rendering failure. QImage then
    // owns the result independently of the provider/context/worker lifetime.
    return fz_new_pixmap_with_bbox_and_data(ctx, colorspace, bbox, nullptr, 1, out.bits());
}

} // namespace

int MuPdfProvider::cachedRegionPage() const
{
    return m_regionCache ? m_regionCache->pageIndex : -1;
}

void MuPdfProvider::clearRegionCache() const
{
    if (!m_regionCache) return;
    if (m_regionCache->list) fz_drop_display_list(m_ctx, m_regionCache->list);
    m_regionCache->list = nullptr;
    m_regionCache->pageIndex = -1;
}

bool MuPdfProvider::prepareRegionCache(fz_page* page, int pageIndex) const
{
    if (!m_regionCache) return false;
    if (m_regionCache->list && m_regionCache->pageIndex == pageIndex) return true;
    clearRegionCache();
    if (m_regionCache->rejectedPage == pageIndex) return false;
    m_regionCache->rejectedPage = pageIndex;
    if (m_regionCache->allocator.bytes() >= m_regionCacheLimit) return false;
    fz_display_list* list = nullptr;
    fz_device* device = nullptr;
    fz_var(list);
    fz_var(device);
    m_regionCache->allocator.limit(m_regionCacheLimit);
    fz_try(m_ctx) {
        list = fz_new_display_list(m_ctx, fz_bound_page(m_ctx, page));
        device = fz_new_list_device(m_ctx, list);
        fz_cookie cookie = {};
        fz_run_page(m_ctx, page, device, fz_identity, &cookie);
        fz_close_device(m_ctx, device);
        // Some interpreters recover from allocation errors. Never cache a
        // partial list, even if fz_run_page returned without throwing.
        if (!m_regionCache->allocator.rejected() && !cookie.errors && !cookie.incomplete) {
            m_regionCache->list = list;
            list = nullptr;
            m_regionCache->pageIndex = pageIndex;
            m_regionCache->rejectedPage = -1;
        }
    }
    fz_always(m_ctx) {
        m_regionCache->allocator.unlimit();
        fz_drop_device(m_ctx, device);
        fz_drop_display_list(m_ctx, list);
    }
    fz_catch(m_ctx) {
        // A failed/budget-exceeding recording must not blank a renderable page.
        // Consecutive requests for this page skip another recording attempt.
    }
    return m_regionCache->list != nullptr;
}

QImage MuPdfProvider::renderPageToImage(int pageIndex, qreal dpi) const
{
#ifdef SPEEDYNOTE_PDF_BENCHMARK
    PdfBenchmark::RasterSample benchmarkSample(false);
#endif
    // Thread safety: MuPDF context is not thread-safe, so we need to serialize access
    // This is especially important on Android where main thread sync renders can
    // overlap with background async renders (BUG-A006)
    QMutexLocker locker(&m_mutex);
    clearRegionCache(); // Whole-page requests do not need a region display list.
    
    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return QImage();
    }
    
    // Additional safety check for context
    if (!m_ctx || !m_doc) {
        qWarning() << "MuPdfProvider: Context or document is null";
        return QImage();
    }
    
    // Scale factor: PDF points are 72 dpi
    float scale = dpi / 72.0f;
    
    fz_page* page = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    QImage result;
    fz_var(page);
    fz_var(pix);
    fz_var(dev);
    
    fz_try(m_ctx) {
        // Load page
        page = fz_load_page(m_ctx, m_doc, pageIndex);
        if (!page) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to load page %d", pageIndex);
        }
        
        // Create transformation matrix
        fz_matrix ctm = fz_scale(scale, scale);
        
        // Get page bounds at this scale
        fz_rect bounds = fz_bound_page(m_ctx, page);
        fz_irect bbox = fz_round_rect(fz_transform_rect(bounds, ctm));
        
        // Bounds guard. Render DPI is already capped upstream (effectivePdfDpi()
        // caps at 300 DPI), so a full-page render is inherently memory-bounded by
        // the page's physical size. We only reject degenerate bounds and
        // genuinely pathological (poster-sized) pages here. The previous per-axis
        // 10000 px limit wrongly blanked tall/narrow pages (e.g. 2112 x 10328) at
        // >120% zoom; we keep full resolution so clarity is preserved.
        const int imgWidth  = bbox.x1 - bbox.x0;
        const int imgHeight = bbox.y1 - bbox.y0;
        if (!rasterWithinBudget(imgWidth, imgHeight)) {
            qWarning() << "MuPdfProvider: Invalid page bounds" << imgWidth << "x" << imgHeight;
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Invalid page bounds");
        }
        
        pix = pixmapForQImage(m_ctx, bbox, result);
        if (!pix) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to create pixmap");
        }
        fz_clear_pixmap_with_value(m_ctx, pix, 255); // White background
        
        // Render page to pixmap
        dev = fz_new_draw_device(m_ctx, ctm, pix);
        if (!dev) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to create draw device");
        }
        fz_run_page(m_ctx, page, dev, fz_identity, nullptr);
        fz_close_device(m_ctx, dev);
        fz_drop_device(m_ctx, dev);
        dev = nullptr;
        
    }
    fz_always(m_ctx) {
        // Drop the device here too: a throw from fz_run_page() used to leak it.
        if (dev) fz_drop_device(m_ctx, dev);
        if (pix) fz_drop_pixmap(m_ctx, pix);
        if (page) fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Render failed for page" << pageIndex 
                   << "-" << fz_caught_message(m_ctx);
        return QImage();
    }
    
#ifdef SPEEDYNOTE_PDF_BENCHMARK
    benchmarkSample.result(result);
#endif
    return result;
}

QImage MuPdfProvider::renderPageRegionToImage(int pageIndex, qreal dpi,
                                              const QRectF& clipRegionPt) const
{
#ifdef SPEEDYNOTE_PDF_BENCHMARK
    PdfBenchmark::RasterSample benchmarkSample(true);
#endif
    // Same serialisation rules as the whole-page render: one MuPDF context is
    // not thread-safe, and tiles are rendered on worker threads while the main
    // thread may render synchronously.
    QMutexLocker locker(&m_mutex);

    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return QImage();
    }
    if (clipRegionPt.width() <= 0.0 || clipRegionPt.height() <= 0.0) {
        return QImage();
    }
    if (!m_ctx || !m_doc) {
        qWarning() << "MuPdfProvider: Context or document is null";
        return QImage();
    }

    const float scale = static_cast<float>(dpi / 72.0);

    fz_page* page = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    QImage result;
    fz_var(page);
    fz_var(pix);
    fz_var(dev);

    fz_try(m_ctx) {
        page = fz_load_page(m_ctx, m_doc, pageIndex);
        if (!page) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to load page %d", pageIndex);
        }

        // fz_bound_page() returns the page rectangle in MuPDF page space, which
        // is Y-down; our clip is relative to that rectangle's top-left corner.
        const fz_rect bounds = fz_bound_page(m_ctx, page);
        fz_rect clip = fz_make_rect(
            bounds.x0 + static_cast<float>(clipRegionPt.x()),
            bounds.y0 + static_cast<float>(clipRegionPt.y()),
            bounds.x0 + static_cast<float>(clipRegionPt.x() + clipRegionPt.width()),
            bounds.y0 + static_cast<float>(clipRegionPt.y() + clipRegionPt.height()));
        clip = fz_intersect_rect(clip, bounds);
        if (fz_is_empty_rect(clip)) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Clip region is empty or outside the page");
        }

        // Scale first, then shift the requested region's top-left corner onto
        // the origin -- so the pixmap only ever holds that region.
        fz_matrix ctm = fz_scale(scale, scale);
        ctm.e -= clip.x0 * scale;
        ctm.f -= clip.y0 * scale;

        const fz_irect bbox = fz_round_rect(fz_transform_rect(clip, ctm));
        const int imgWidth  = bbox.x1 - bbox.x0;
        const int imgHeight = bbox.y1 - bbox.y0;
        // The budget applies to this region instead of the whole page, which is
        // exactly why the tiled path can render far above the whole-page DPI cap.
        if (!rasterWithinBudget(imgWidth, imgHeight)) {
            qWarning() << "MuPdfProvider: Region too large" << imgWidth << "x" << imgHeight
                       << "at" << dpi << "DPI";
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Region exceeds the raster budget");
        }

        const bool cached = prepareRegionCache(page, pageIndex);

        pix = pixmapForQImage(m_ctx, bbox, result);
        if (!pix) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to create pixmap");
        }
        fz_clear_pixmap_with_value(m_ctx, pix, 255); // White background

        dev = fz_new_draw_device(m_ctx, ctm, pix);
        if (!dev) {
            fz_throw(m_ctx, FZ_ERROR_GENERIC, "Failed to create draw device");
        }
        if (cached) {
            // Replay uses identity; therefore scissor is in original page
            // coordinates too. The draw device applies ctm exactly once.
            const float margin = 1.0f / scale;
            const fz_rect scissor = fz_make_rect(clip.x0 - margin, clip.y0 - margin,
                                                clip.x1 + margin, clip.y1 + margin);
            fz_run_display_list(m_ctx, m_regionCache->list, dev, fz_identity, scissor, nullptr);
        } else {
            fz_run_page(m_ctx, page, dev, fz_identity, nullptr);
        }
        fz_close_device(m_ctx, dev);
        fz_drop_device(m_ctx, dev);
        dev = nullptr;

    }
    fz_always(m_ctx) {
        if (dev) fz_drop_device(m_ctx, dev);
        if (pix) fz_drop_pixmap(m_ctx, pix);
        if (page) fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Region render failed for page" << pageIndex
                   << "at" << dpi << "DPI -" << fz_caught_message(m_ctx);
        return QImage();
    }

#ifdef SPEEDYNOTE_PDF_BENCHMARK
    benchmarkSample.result(result);
#endif
    return result;
}

// ============================================================================
// Store Management
// ============================================================================

void MuPdfProvider::trimStore() const
{
    trimStoreToPercent(0u);
}

void MuPdfProvider::trimStoreToPercent(unsigned int percent) const
{
    QMutexLocker locker(&m_mutex);
    if (m_ctx) {
        fz_shrink_store(m_ctx, percent > 100u ? 100u : percent);
        if (m_regionCache && m_regionCache->list
            && m_regionCache->allocator.bytes() > m_regionCacheLimit) {
            m_regionCache->rejectedPage = m_regionCache->pageIndex;
            clearRegionCache();
        }
    }
}

// ============================================================================
// Image Region Detection (for dark-mode inversion masking)
// ============================================================================

// Minimal fz_device that records bounding boxes of raster images in PDF points.
// All other callbacks (text, paths, shading) are left as defaults (no-ops).

struct ImageCollector {
    fz_device super;            // must be first member
    QVector<MuPdfProvider::ImageRectPt>* rects;
};

static void img_collect_fill_image(fz_context*, fz_device* dev_,
    fz_image*, fz_matrix ctm, float, fz_color_params)
{
    auto* dev = reinterpret_cast<ImageCollector*>(dev_);
    const fz_rect r = fz_transform_rect(fz_unit_rect, ctm);
    dev->rects->append({r.x0, r.y0, r.x1, r.y1});
}

static void img_collect_fill_image_mask(fz_context*, fz_device* dev_,
    fz_image*, fz_matrix ctm, fz_colorspace*, const float*, float, fz_color_params)
{
    auto* dev = reinterpret_cast<ImageCollector*>(dev_);
    const fz_rect r = fz_transform_rect(fz_unit_rect, ctm);
    dev->rects->append({r.x0, r.y0, r.x1, r.y1});
}

QVector<QRect> MuPdfProvider::imageRegions(int pageIndex, qreal dpi) const
{
    QMutexLocker locker(&m_mutex);
    QVector<QRect> result;

    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount)
        return result;

    const float scale = static_cast<float>(dpi / 72.0);
    auto scaleCached = [&result, scale](const QVector<ImageRectPt>& ptRects) {
        result.reserve(ptRects.size());
        for (const ImageRectPt& pt : ptRects) {
            const float x0 = pt.x0 * scale;
            const float y0 = pt.y0 * scale;
            const float x1 = pt.x1 * scale;
            const float y1 = pt.y1 * scale;
            result.append(QRect(
                static_cast<int>(x0), static_cast<int>(y0),
                static_cast<int>(x1 - x0 + 0.5f),
                static_cast<int>(y1 - y0 + 0.5f)));
        }
    };

    auto cachedIt = m_imageRegionsCache.constFind(pageIndex);
    if (cachedIt != m_imageRegionsCache.constEnd()) {
        scaleCached(cachedIt.value());
        return result;
    }

    QVector<ImageRectPt> collectedPt;
    fz_page* page = nullptr;

    // fz_new_derived_device macro internally references a bare 'ctx' variable
    fz_context* ctx = m_ctx;

    fz_device* dev = nullptr;
    bool succeeded = false;

    fz_var(page);
    fz_var(dev);

    fz_try(ctx) {
        const bool cached = m_regionCache && m_regionCache->list
            && m_regionCache->pageIndex == pageIndex;
        if (!cached) page = fz_load_page(ctx, m_doc, pageIndex);

        // Create a lightweight device that only records image positions in PDF points
        ImageCollector* collector =
            fz_new_derived_device(ctx, ImageCollector);
        collector->super.fill_image      = img_collect_fill_image;
        collector->super.fill_image_mask = img_collect_fill_image_mask;
        collector->rects = &collectedPt;

        dev = &collector->super;
        if (cached)
            fz_run_display_list(ctx, m_regionCache->list, dev, fz_identity, fz_infinite_rect, nullptr);
        else
            fz_run_page(ctx, page, dev, fz_identity, nullptr);
        fz_close_device(ctx, dev);
        succeeded = true;
    }
    fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (page) fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        qWarning() << "MuPdfProvider: imageRegions failed for page" << pageIndex
                   << "-" << fz_caught_message(ctx);
        collectedPt.clear();
        succeeded = false;
    }

    if (succeeded) {
        if (static_cast<int>(m_imageRegionsOrder.size()) >= kMaxCachedImageRegionPages) {
            m_imageRegionsCache.remove(m_imageRegionsOrder.front());
            m_imageRegionsOrder.pop_front();
        }
        m_imageRegionsCache.insert(pageIndex, collectedPt);
        m_imageRegionsOrder.push_back(pageIndex);
        scaleCached(collectedPt);
    }

    return result;
}

// ============================================================================
// Text Selection
// ============================================================================

QVector<PdfTextBox> MuPdfProvider::textBoxes(int pageIndex) const
{
    QMutexLocker locker(&m_mutex);
    
    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return {};
    }
    
    QVector<PdfTextBox> boxes;
    fz_page* page = nullptr;
    fz_stext_page* textPage = nullptr;
    
    fz_try(m_ctx) {
        page = fz_load_page(m_ctx, m_doc, pageIndex);
        
        // Extract text with positions
        fz_stext_options opts = {0};
        textPage = fz_new_stext_page_from_page(m_ctx, page, &opts);
        
        // Iterate through text blocks.
        //
        // Emission invariant (consumers rely on this):
        //   One PdfTextBox == one whitespace-delimited Latin token
        //                  OR one CJK glyph.
        //   box.charBoundingBoxes.size() == box.text.length() in both cases.
        //
        // Why per-CJK-char boxes: CJK scripts have no spaces, so the old
        // "flush on whitespace" loop emitted one giant box per visual line,
        // which collapsed text selection (DocumentViewport::findCharacterAtPoint,
        // updateSelectedTextAndRects_Pdf) and search highlights
        // (PdfSearchEngine::searchPage match-rect union) down to line granularity.
        // Splitting each CJK glyph into its own box restores character precision
        // without affecting Latin word semantics (double-click word, triple-click
        // line still work). PdfSearchEngine's synthetic-space insertion is
        // CJK-aware so multi-char CJK searches still match across the split.
        for (fz_stext_block* block = textPage->first_block; block; block = block->next) {
            if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
            
            for (fz_stext_line* line = block->u.t.first_line; line; line = line->next) {
                // In-progress Latin word state. CJK glyphs are emitted
                // inline (one box per glyph) and don't touch these.
                QString word;
                QRectF wordRect;
                QVector<QRectF> wordChars;
                
                auto flushWord = [&]() {
                    if (word.isEmpty()) return;
                    PdfTextBox box;
                    box.text = word;
                    box.boundingBox = wordRect;
                    box.charBoundingBoxes = wordChars;
                    boxes.append(box);
                    word.clear();
                    wordRect = QRectF();
                    wordChars.clear();
                };
                
                for (fz_stext_char* ch = line->first_char; ch; ch = ch->next) {
                    // Get character rectangle
                    fz_rect r = fz_rect_from_quad(ch->quad);
                    QRectF charRect(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
                    
                    QChar qch(ch->c);
                    if (qch.isSpace()) {
                        flushWord();
                    } else if (isCjkLikeChar(qch)) {
                        // Flush any pending Latin word first so the per-glyph
                        // CJK box appears in reading order.
                        flushWord();
                        PdfTextBox cjkBox;
                        cjkBox.text = QString(qch);
                        cjkBox.boundingBox = charRect;
                        cjkBox.charBoundingBoxes = { charRect };
                        boxes.append(cjkBox);
                    } else {
                        word += qch;
                        wordChars.append(charRect);
                        if (wordRect.isNull()) {
                            wordRect = charRect;
                        } else {
                            wordRect = wordRect.united(charRect);
                        }
                    }
                }
                
                // Save trailing Latin word in line (CJK already emitted inline)
                flushWord();
            }
        }
    }
    fz_always(m_ctx) {
        if (textPage) fz_drop_stext_page(m_ctx, textPage);
        if (page) fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Text extraction failed for page" << pageIndex;
        return {};
    }
    
    return boxes;
}

// ============================================================================
// Links
// ============================================================================

QVector<PdfLink> MuPdfProvider::links(int pageIndex) const
{
    QMutexLocker locker(&m_mutex);
    
    if (!isValid() || pageIndex < 0 || pageIndex >= m_pageCount) {
        return {};
    }
    
    QVector<PdfLink> result;
    fz_page* page = nullptr;
    fz_link* links = nullptr;
    
    fz_try(m_ctx) {
        page = fz_load_page(m_ctx, m_doc, pageIndex);
        links = fz_load_links(m_ctx, page);
        
        // Get page bounds for normalization
        fz_rect pageBounds = fz_bound_page(m_ctx, page);
        qreal pageWidth = pageBounds.x1 - pageBounds.x0;
        qreal pageHeight = pageBounds.y1 - pageBounds.y0;
        
        for (fz_link* link = links; link; link = link->next) {
            PdfLink pdfLink;
            
            // Normalize link area to 0-1 range
            pdfLink.area = QRectF(
                (link->rect.x0 - pageBounds.x0) / pageWidth,
                (link->rect.y0 - pageBounds.y0) / pageHeight,
                (link->rect.x1 - link->rect.x0) / pageWidth,
                (link->rect.y1 - link->rect.y0) / pageHeight
            );
            
            // Parse URI
            if (link->uri) {
                QString uri = QString::fromUtf8(link->uri);
                
                if (uri.startsWith("http://") || uri.startsWith("https://") ||
                    uri.startsWith("mailto:") || uri.startsWith("file://")) {
                    // External link
                    pdfLink.type = PdfLinkType::Uri;
                    pdfLink.uri = uri;
                } else if (uri.startsWith("#")) {
                    // Internal link - MuPDF uses "#<page_number>" format (1-based)
                    // or "#<named_destination>"
                    QString fragment = uri.mid(1);
                    bool ok = false;
                    int pageNum = fragment.toInt(&ok);
                    if (ok && pageNum > 0) {
                        // Direct page number link (1-based, convert to 0-based)
                        pdfLink.type = PdfLinkType::Goto;
                        pdfLink.targetPage = pageNum - 1;
                    } else {
                        // Named destination - try to resolve
                        float xp, yp;
                        fz_location loc = fz_resolve_link(m_ctx, m_doc, link->uri, &xp, &yp);
                        if (loc.page >= 0) {
                            pdfLink.type = PdfLinkType::Goto;
                            pdfLink.targetPage = loc.page;
                        }
                    }
                } else {
                    // Other format - try to resolve as destination name
                    float xp, yp;
                    fz_location loc = fz_resolve_link(m_ctx, m_doc, link->uri, &xp, &yp);
                    if (loc.page >= 0) {
                        pdfLink.type = PdfLinkType::Goto;
                        pdfLink.targetPage = loc.page;
                    }
                }
            }
            
            if (pdfLink.type != PdfLinkType::None) {
                result.append(pdfLink);
            }
        }
    }
    fz_always(m_ctx) {
        if (links) fz_drop_link(m_ctx, links);
        if (page) fz_drop_page(m_ctx, page);
    }
    fz_catch(m_ctx) {
        qWarning() << "MuPdfProvider: Link extraction failed for page" << pageIndex;
        return {};
    }
    
    return result;
}

