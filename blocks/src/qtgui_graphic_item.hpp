#pragma once

// Browser rebuild of gr-qtgui's QT GUI Graphic Item (`qtgui_graphicitem`,
// gnuradio/gr-qtgui/python/qtgui/graphicitem.py). Upstream it is a Python
// `gr.sync_block` that is also a `QLabel`, so it has no C++ path at all.
//
// Same ids, parameters and message contract as upstream:
//   - `filename`: a pair whose cdr is a path swaps the picture;
//   - `overlay`: a pair whose car is a dict, or a vector of dicts, each
//     {filename, x, y[, scalefactor]} -- added or moved by filename, removed
//     by x = y = -1, painted over the picture in the order they first arrived.
//
// What a browser changes:
//   - There is no filesystem, so a "file" is a URL (same-origin, or served
//     with permissive CORS) or, for the `file` parameter only, a picture the
//     editor bound with Properties > Browse. Decoding is the browser's, through
//     the same helpers gr-paint's Image File Source uses (`__grLoadImageRGBA` in
//     runner.html) -- so PNG, JPEG, GIF, WebP, BMP and SVG all work.
//   - A decode is asynchronous. Everything here runs on the GUI thread: the
//     constructor starts the job, a QTimer polls it without blocking and builds
//     the QImage once it is done. Message handlers run on GR threads and only
//     queue, exactly as rds_panel.hpp does.
//   - Each overlay file is fetched once and cached; upstream re-reads it from
//     disk on every repaint.
//   - A picture that arrives on `filename` replaces the *original* too, so the
//     scaling rules apply to it. Upstream replaces only the displayed pixmap,
//     so the new picture is unscaled and the next resize brings the original
//     picture back -- a defect, not a behaviour anyone builds on.
//
// The class declares no signals or slots, so it needs no moc pass.

#include <gnuradio/block.h>
#include <gnuradio/io_signature.h>
#include <pmt/pmt.h>

#include <emscripten/em_asm.h>
#include <emscripten/threading.h>

#include <QImage>
#include <QLabel>
#include <QPainter>
#include <QPixmap>
#include <QResizeEvent>
#include <QSize>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// One browser image decode, started and finished on the GUI (browser main)
// thread. The JavaScript side writes its outcome into `control` and keeps the
// RGBA pixels until take() copies them into a QImage.
class BrowserImageJob
{
public:
    enum State { LOADING = 0, READY = 1, FAILED = 2 };

    // 4096 x 4096 is far beyond any widget tile; refusing more keeps a stray
    // multi-gigapixel URL from exhausting the WASM heap.
    static constexpr int MAX_PIXELS = 4096 * 4096;

    explicit BrowserImageJob(const std::string& url) : d_shared(new Shared)
    {
        d_id = MAIN_THREAD_EM_ASM_INT(
            {
                try {
                    return window.__grLoadImageRGBA(
                        UTF8ToString($0), wasmMemory, $1, $2, $3, $4);
                } catch (error) {
                    console.error("Graphic Item image load failed:", error);
                    return 0;
                }
            },
            url.c_str(),
            &d_shared->control,
            d_shared->error,
            static_cast<int>(sizeof d_shared->error),
            MAX_PIXELS);
        if (!d_id) {
            const char message[] = "could not start the browser image decoder";
            std::copy(message, message + sizeof message - 1, d_shared->error);
            d_shared->control.error_length = sizeof message - 1;
            d_shared->control.state = FAILED;
        }
    }

    ~BrowserImageJob()
    {
        if (!d_id) {
            delete d_shared;
            return;
        }
        // The JS job may still be decoding and would write into `control` when
        // it finishes; releasing it first is what stops that. On the main
        // thread the release is synchronous and the memory can go. Anywhere
        // else (a teardown off the GUI thread) waiting on the main thread could
        // deadlock, so release asynchronously and leave the few hundred bytes
        // the job may still write into behind on purpose.
        if (emscripten_is_main_runtime_thread()) {
            MAIN_THREAD_EM_ASM({ window.__grReleaseImageSource($0); }, d_id);
            delete d_shared;
        } else {
            MAIN_THREAD_ASYNC_EM_ASM({ window.__grReleaseImageSource($0); }, d_id);
        }
    }

    BrowserImageJob(const BrowserImageJob&) = delete;
    BrowserImageJob& operator=(const BrowserImageJob&) = delete;

    int state() const { return __atomic_load_n(&d_shared->control.state, __ATOMIC_ACQUIRE); }

    std::string error() const
    {
        const int length = std::clamp<int>(
            __atomic_load_n(&d_shared->control.error_length, __ATOMIC_ACQUIRE),
            0, static_cast<int>(sizeof d_shared->error) - 1);
        return length ? std::string(d_shared->error, d_shared->error + length)
                      : std::string("the image could not be decoded");
    }

    // Once state() is READY: the pixels, handed over exactly once.
    QImage take()
    {
        const int width = __atomic_load_n(&d_shared->control.width, __ATOMIC_ACQUIRE);
        const int height = __atomic_load_n(&d_shared->control.height, __ATOMIC_ACQUIRE);
        if (width <= 0 || height <= 0 || !d_id)
            return {};
        // RGBA8888 rows are width * 4 bytes, always 32-bit aligned, so the
        // image's buffer is one contiguous run of exactly the decoded bytes.
        QImage image(width, height, QImage::Format_RGBA8888);
        const int copied = MAIN_THREAD_EM_ASM_INT(
            { return window.__grTakeImageSource($0, wasmMemory, $1, $2) ? 1 : 0; },
            d_id,
            image.bits(),
            width * height * 4);
        d_id = 0;  // the job is gone on the JS side either way
        return copied ? image : QImage();
    }

private:
    // Layout shared with __grLoadImageRGBA: four int32 words, then the error.
    struct Control {
        std::int32_t state = LOADING;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t error_length = 0;
    };
    struct Shared {
        Control control;
        char error[256] = {};
    };
    Shared* d_shared;
    int d_id = 0;
};

// QLabel with a resize hook: upstream overrides resizeEvent() to rescale.
class GraphicItemLabel : public QLabel
{
public:
    std::function<void()> on_resize;

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        if (on_resize)
            on_resize();
    }
};

class QtguiGraphicItemWasm : public gr::block
{
public:
    using sptr = std::shared_ptr<QtguiGraphicItemWasm>;

    static sptr make(const std::string& file,
                     bool scale_image,
                     bool fixed_size,
                     int width,
                     int height)
    {
        return gnuradio::make_block_sptr<QtguiGraphicItemWasm>(
            file, scale_image, fixed_size, width, height);
    }

    QtguiGraphicItemWasm(const std::string& file,
                         bool scale_image,
                         bool fixed_size,
                         int width,
                         int height)
        : gr::block("qtgui_graphicitem",
                    gr::io_signature::make(0, 0, 0),
                    gr::io_signature::make(0, 0, 0)),
          d_scale_image(scale_image),
          d_fixed_size(fixed_size),
          d_width(width),
          d_height(height),
          d_widget(new GraphicItemLabel)
    {
        if (file.empty())
            throw std::runtime_error(
                "QT GUI Graphic Item needs an image: choose one with Properties > "
                "Browse, or type a URL (for example /example_images/gnuradio_logo.png)");

        d_widget->setMinimumSize(1, 1);
        d_widget->on_resize = [this] {
            rescale();
            update_graphic();
        };
        begin_picture(file);

        // Parented to the widget, so it lives and dies on the GUI thread.
        auto* timer = new QTimer(d_widget);
        QObject::connect(timer, &QTimer::timeout, d_widget, [this] { tick(); });
        timer->start(50);

        message_port_register_in(pmt::mp("filename"));
        set_msg_handler(pmt::mp("filename"),
                        [this](const pmt::pmt_t& msg) { handle_filename(msg); });
        message_port_register_in(pmt::mp("overlay"));
        set_msg_handler(pmt::mp("overlay"),
                        [this](const pmt::pmt_t& msg) { handle_overlay(msg); });
    }

    QWidget* qwidget() const { return d_widget; }

private:
    struct Overlay {
        std::string filename;
        int x = 0;
        int y = 0;
        bool has_scale = false;
        double scale = 1.0;
    };
    struct CachedImage {
        std::unique_ptr<BrowserImageJob> job;  // non-null while loading
        QPixmap pixmap;
        bool failed = false;
    };

    // --- GR threads: queue only -------------------------------------------

    void handle_filename(const pmt::pmt_t& msg)
    {
        // Upstream reads pmt.to_python(cdr(msg)) and wants a str. A bare
        // symbol is accepted as well; it cannot mean anything else.
        const pmt::pmt_t value = pmt::is_pair(msg) ? pmt::cdr(msg) : msg;
        if (!pmt::is_symbol(value)) {
            d_logger->error("filename message must carry a string, got {}",
                            pmt::write_string(value));
            return;
        }
        std::lock_guard<std::mutex> lock(d_mutex);
        d_pending_picture = pmt::symbol_to_string(value);
        d_has_pending_picture = true;
    }

    void handle_overlay(const pmt::pmt_t& msg)
    {
        static const char* const kShape =
            "Please pass in a dictionary or list of dictionaries in the car portion "
            "of the message. Each dictionary should have the following keys: "
            "filename,x,y. Use x=y=-1 to remove an overlay item.";
        // Upstream wraps the whole handler the same way: a malformed message is
        // logged, never allowed to take the flowgraph down.
        try {
            queue_overlays(msg);
        } catch (const std::exception& error) {
            d_logger->error("Error with overlay message conversion: {}. {}",
                            error.what(), kShape);
        }
    }

    void queue_overlays(const pmt::pmt_t& msg)
    {
        const pmt::pmt_t item = pmt::is_pair(msg) ? pmt::car(msg) : msg;
        if (pmt::is_null(item))
            throw std::runtime_error("the message contains None in its car");
        // A PMT dict is an association list, so is_dict() is true of any pair:
        // test for the vector first.
        std::vector<pmt::pmt_t> entries;
        if (pmt::is_vector(item)) {
            for (std::size_t i = 0; i < pmt::length(item); ++i)
                entries.push_back(pmt::vector_ref(item, i));
        } else if (pmt::is_dict(item)) {
            entries.push_back(item);
        } else {
            throw std::runtime_error("Overlay message type is not correct");
        }

        std::vector<Overlay> parsed;
        for (const pmt::pmt_t& entry : entries) {
            if (pmt::is_null(entry) || !pmt::is_dict(entry))
                continue;  // upstream skips a non-dict element without a word
            const pmt::pmt_t filename =
                pmt::dict_ref(entry, pmt::mp("filename"), pmt::PMT_NIL);
            if (!pmt::is_symbol(filename)) {
                d_logger->error("Dictionary item did not contain the 'filename' key. "
                                "Received {}", pmt::write_string(entry));
                continue;
            }
            const pmt::pmt_t x = pmt::dict_ref(entry, pmt::mp("x"), pmt::PMT_NIL);
            const pmt::pmt_t y = pmt::dict_ref(entry, pmt::mp("y"), pmt::PMT_NIL);
            if (!pmt::is_number(x) || !pmt::is_number(y)) {
                d_logger->error("The dictionary for filename {} did not contain "
                                "numeric 'x' and 'y' keys. Received {}",
                                pmt::symbol_to_string(filename),
                                pmt::write_string(entry));
                continue;
            }
            Overlay overlay;
            overlay.filename = pmt::symbol_to_string(filename);
            overlay.x = static_cast<int>(std::lround(pmt::to_double(x)));
            overlay.y = static_cast<int>(std::lround(pmt::to_double(y)));
            const pmt::pmt_t scale =
                pmt::dict_ref(entry, pmt::mp("scalefactor"), pmt::PMT_NIL);
            if (pmt::is_number(scale)) {
                overlay.has_scale = true;
                overlay.scale = pmt::to_double(scale);
            }
            parsed.push_back(std::move(overlay));
        }
        std::lock_guard<std::mutex> lock(d_mutex);
        for (Overlay& overlay : parsed)
            d_pending_overlays.push_back(std::move(overlay));
    }

    // --- GUI thread --------------------------------------------------------

    void begin_picture(const std::string& file)
    {
        d_picture_name = file;
        d_picture_job = std::make_unique<BrowserImageJob>(file);
    }

    void tick()
    {
        std::string picture;
        bool has_picture = false;
        std::vector<Overlay> overlays;
        {
            std::lock_guard<std::mutex> lock(d_mutex);
            if (d_has_pending_picture) {
                picture = std::move(d_pending_picture);
                has_picture = true;
                d_has_pending_picture = false;
            }
            overlays.swap(d_pending_overlays);
        }

        bool dirty = false;
        if (has_picture)
            begin_picture(picture);  // a newer request supersedes one in flight

        for (Overlay& request : overlays) {
            auto existing = std::find_if(d_overlays.begin(), d_overlays.end(),
                                         [&](const Overlay& overlay) {
                                             return overlay.filename == request.filename;
                                         });
            if (request.x == -1 && request.y == -1) {
                if (existing != d_overlays.end()) {
                    d_overlays.erase(existing);
                    dirty = true;
                }
                continue;
            }
            CachedImage& cached = d_images[request.filename];
            if (cached.failed)
                continue;  // said so once, when it failed
            if (cached.pixmap.isNull() && !cached.job)
                cached.job = std::make_unique<BrowserImageJob>(request.filename);
            // Python dicts keep their first insertion position on update, and
            // upstream paints in that order.
            if (existing != d_overlays.end())
                *existing = std::move(request);
            else
                d_overlays.push_back(std::move(request));
            dirty = true;
        }

        if (d_picture_job) {
            const int state = d_picture_job->state();
            if (state == BrowserImageJob::READY) {
                const QImage image = d_picture_job->take();
                if (image.isNull()) {
                    d_logger->error("ERROR: Unable to load {}: the decoded image was lost",
                                    d_picture_name);
                } else {
                    d_original = QPixmap::fromImage(image);
                    announce(d_picture_name, image.size());
                    rescale();
                    dirty = true;
                }
                d_picture_job.reset();
            } else if (state == BrowserImageJob::FAILED) {
                d_logger->error("ERROR: Unable to load {}: {}",
                                d_picture_name, d_picture_job->error());
                d_picture_job.reset();
            }
        }

        for (auto& [name, cached] : d_images) {
            if (!cached.job)
                continue;
            const int state = cached.job->state();
            if (state == BrowserImageJob::READY) {
                const QImage image = cached.job->take();
                cached.job.reset();
                if (image.isNull()) {
                    cached.failed = true;
                } else {
                    cached.pixmap = QPixmap::fromImage(image);
                    announce(name, image.size());
                }
                dirty = true;
            } else if (state == BrowserImageJob::FAILED) {
                d_logger->error("Unable to load overlay file {}: {}",
                                name, cached.job->error());
                cached.job.reset();
                cached.failed = true;
                dirty = true;
            }
            if (cached.failed) {
                const std::string failed_name = name;
                d_overlays.erase(std::remove_if(d_overlays.begin(), d_overlays.end(),
                                                [&](const Overlay& overlay) {
                                                    return overlay.filename == failed_name;
                                                }),
                                 d_overlays.end());
            }
        }

        if (dirty)
            update_graphic();
    }

    // Upstream's resizeEvent(): scale to the widget, or to the fixed size, or
    // leave the picture at its own size.
    void rescale()
    {
        if (d_original.isNull())
            return;
        if (d_scale_image) {
            const int w = d_widget->width();
            const int h = d_widget->height();
            if (w > 0 && h > 0)
                d_pixmap = d_original.scaled(w, h, Qt::KeepAspectRatio);
        } else if (d_fixed_size && d_width > 0 && d_height > 0) {
            d_pixmap = d_original.scaled(d_width, d_height, Qt::KeepAspectRatio);
        } else {
            d_pixmap = d_original;
        }
    }

    // Upstream's updateGraphic().
    void update_graphic()
    {
        if (d_pixmap.isNull())
            return;
        bool any = false;
        for (const Overlay& overlay : d_overlays) {
            auto cached = d_images.find(overlay.filename);
            if (cached != d_images.end() && !cached->second.pixmap.isNull()) {
                any = true;
                break;
            }
        }
        if (!any) {
            d_widget->setPixmap(d_pixmap);
            return;
        }
        QPixmap composed = d_pixmap.copy(d_pixmap.rect());
        QPainter painter(&composed);
        for (const Overlay& overlay : d_overlays) {
            auto cached = d_images.find(overlay.filename);
            if (cached == d_images.end() || cached->second.pixmap.isNull())
                continue;  // still loading
            QPixmap image = cached->second.pixmap;
            if (overlay.has_scale)
                image = image.scaled(static_cast<int>(image.width() * overlay.scale),
                                     static_cast<int>(image.height() * overlay.scale),
                                     Qt::KeepAspectRatio);
            painter.drawPixmap(overlay.x, overlay.y, image);
        }
        painter.end();
        d_widget->setPixmap(composed);
    }

    // One line per file the first time it arrives, to the editor's console
    // pane (runner.html forwards stdout). Upstream says nothing; here a URL
    // that silently resolved to the wrong picture is otherwise invisible.
    void announce(const std::string& name, const QSize& size)
    {
        if (!d_announced.insert(name).second)
            return;
        std::printf("qtgui_graphicitem: loaded %s (%dx%d px)\n",
                    name.c_str(), size.width(), size.height());
        std::fflush(stdout);
    }

    const bool d_scale_image;
    const bool d_fixed_size;
    const int d_width;
    const int d_height;
    GraphicItemLabel* d_widget;

    // GR threads -> GUI thread.
    std::mutex d_mutex;
    std::string d_pending_picture;
    bool d_has_pending_picture = false;
    std::vector<Overlay> d_pending_overlays;

    // GUI thread only.
    std::string d_picture_name;
    std::unique_ptr<BrowserImageJob> d_picture_job;
    QPixmap d_original;
    QPixmap d_pixmap;
    std::vector<Overlay> d_overlays;
    std::map<std::string, CachedImage> d_images;
    std::set<std::string> d_announced;
};
