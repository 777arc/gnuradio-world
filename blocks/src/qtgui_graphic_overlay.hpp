#pragma once

// Browser rebuild of gr-qtgui's QT GUI Graphic Overlay Sample Source
// (`qtgui_graphicoverlay`, gnuradio/gr-qtgui/python/qtgui/graphicoverlay.py),
// the demo feeder for QT GUI Graphic Item's `overlay` port. Python-only
// upstream: a sync_block whose thread publishes the overlay list.
//
// The list arrives already converted by the factory: overlayList is a
// `py_literal` parameter, so wasm_registry::py_literal_pmt() builds exactly
// what upstream's pmt.to_pmt() would (a dict -> PMT dict, a list -> PMT
// vector). Each message is cons(item, PMT_NIL), as upstream publishes it.
//
// Timing follows upstream: wait 0.5 s after start, then for a list with a
// positive delay publish one item per delay, round and round while Repeat is
// set; anything else is published once, whole.
//
// One deliberate difference: a list with a positive delay and Repeat *off* is
// sent once, item by item. Upstream's loop is `while repeat and not stop`, so
// that combination sends nothing at all -- which no reading of "If List
// Repeat" asks for.

#include <gnuradio/block.h>
#include <gnuradio/io_signature.h>
#include <pmt/pmt.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

class QtguiGraphicOverlayWasm : public gr::block
{
public:
    using sptr = std::shared_ptr<QtguiGraphicOverlayWasm>;

    static sptr make(const pmt::pmt_t& overlay, double list_delay, bool repeat)
    {
        return gnuradio::make_block_sptr<QtguiGraphicOverlayWasm>(
            overlay, list_delay, repeat);
    }

    QtguiGraphicOverlayWasm(const pmt::pmt_t& overlay, double list_delay, bool repeat)
        : gr::block("qtgui_graphicoverlay",
                    gr::io_signature::make(0, 0, 0),
                    gr::io_signature::make(0, 0, 0)),
          d_overlay(overlay),
          d_delay(list_delay),
          d_repeat(repeat),
          d_port(pmt::mp("overlay"))
    {
        // A PMT dict is an association list (so an empty one is PMT_NIL); a
        // Python list became a PMT vector.
        if (!pmt::is_vector(d_overlay) && !pmt::is_dict(d_overlay))
            throw std::runtime_error(
                "The specified input is not valid. Please specify either a "
                "dictionary item with the following keys: "
                "'filename','x','y'[,'scalefactor'] or a list of dictionary items.");
        message_port_register_out(d_port);
    }

    ~QtguiGraphicOverlayWasm() override { halt(); }

    bool start() override
    {
        halt();
        {
            std::lock_guard<std::mutex> lock(d_mutex);
            d_stopping = false;
        }
        d_thread = std::thread([this] { run(); });
        return gr::block::start();
    }

    bool stop() override
    {
        halt();
        return gr::block::stop();
    }

private:
    void halt()
    {
        {
            std::lock_guard<std::mutex> lock(d_mutex);
            d_stopping = true;
        }
        d_wake.notify_all();
        if (d_thread.joinable())
            d_thread.join();
    }

    // Sleeps for `seconds`; false if stop() arrived meanwhile.
    bool wait(double seconds)
    {
        std::unique_lock<std::mutex> lock(d_mutex);
        return !d_wake.wait_for(lock,
                                std::chrono::duration<double>(seconds),
                                [this] { return d_stopping; });
    }

    void publish(const pmt::pmt_t& item)
    {
        message_port_pub(d_port, pmt::cons(item, pmt::PMT_NIL));
    }

    void run()
    {
        if (!wait(0.5))
            return;
        if (pmt::is_vector(d_overlay) && d_delay > 0.0) {
            do {
                for (std::size_t i = 0; i < pmt::length(d_overlay); ++i) {
                    publish(pmt::vector_ref(d_overlay, i));
                    if (!wait(d_delay))
                        return;
                }
            } while (d_repeat && pmt::length(d_overlay) > 0);
        } else {
            publish(d_overlay);
        }
    }

    const pmt::pmt_t d_overlay;
    const double d_delay;
    const bool d_repeat;
    const pmt::pmt_t d_port;

    std::mutex d_mutex;
    std::condition_variable d_wake;
    bool d_stopping = false;
    std::thread d_thread;
};
