// GNU Radio flowgraph runner (WASM). Parses a native .grc flowgraph (grc_yaml),
// lowers it to a runnable block/connection list (grc_lower: drops disabled
// blocks, hops bypassed ones, inlines plain variables), builds blocks via the
// registry, connects them, runs the GR scheduler, and shows any GUI sink widgets
// on the Qt canvas. Entry point gr_run_json(const char*) takes .grc text.
#include "registry.hpp"
#include "grc_yaml.hpp"
#include "grc_lower.hpp"
#include "live_expr.hpp"
#include "gui_layout.hpp"
#include "js_block.hpp"
#include "plot_data.hpp"
#include "flat_flowgraph.h"
#include "schedulers.hpp"
#include <gnuradio/blocks/probe_signal.h>
#include <gnuradio/top_block.h>
#include <gnuradio/block.h>
#include <gnuradio/hier_block2.h>
#include <gnuradio/logger.h>
#include <gnuradio/prefs.h>
#include <QApplication>
#include <QLabel>
#include <QPointer>
#include <QFontInfo>
#include <QScreen>
#include <QSize>
#include <QWidget>
#include <QEvent>
#include <QGridLayout>
#include <QVBoxLayout>
#include <QTimer>
#include <spdlog/sinks/base_sink.h>
#include <emscripten.h>
#include <emscripten/heap.h>
#include <emscripten/wget.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <vector>

static gr::top_block_sptr g_tb;
// The flattened graph and the scheduler running it. The runner does what
// top_block_impl::start() does rather than calling it, because that path hides
// the scheduler choice behind a process-wide cached factory -- see
// runner/src/schedulers.hpp. Consequences: top_block::start/stop/wait/run are
// never used, every lifecycle call goes to g_sched, and g_ffg has to outlive it
// (it owns the flat graph the scheduler holds a reference to).
static gr::flat_flowgraph_sptr g_ffg;
static gr::scheduler_sptr g_sched;
// The plugin g_sched was made from, kept for its thread_estimate() and for
// diagnostics. Never null once a run has been prepared.
static const runner_sched::plugin* g_plugin = nullptr;
// runner.html?rounds=<n>, the deterministic scheduler's run length. Read here
// rather than inside the scheduler because a URL is the runner's business, and
// because no budget suits every graph -- see kDeterministicRoundsDefault.
static void apply_rounds_override() {
    const int rounds = EM_ASM_INT({
        try {
            var raw = new URLSearchParams(location.search).get('rounds');
            var n = raw === null ? 0 : parseInt(raw, 10);
            return Number.isFinite(n) && n > 0 ? n : 0;
        } catch (error) { return 0; }
    });
    if (rounds > 0) runner_sched::deterministic_rounds() = rounds;
}

// runner.html?scheduler=<name>, which overrides the flowgraph's own Options
// value. A property of the frame rather than of the run: the smoke suite and
// scripts/run.mjs hand a .grc straight to runner.html and have nowhere else to
// say which scheduler to use. runner.html reads the same query to size the
// prewarmed worker pool. Resolved on first use, on the browser main thread.
static const std::string& scheduler_override() {
    static const std::string value = [] {
        char* raw = reinterpret_cast<char*>(EM_ASM_PTR({
            try {
                var requested = new URLSearchParams(location.search).get('scheduler');
                return requested ? stringToNewUTF8(requested) : 0;
            } catch (error) { return 0; }
        }));
        if (!raw) return std::string();
        std::string requested(raw);
        free(raw);
        return requested;
    }();
    return value;
}
// The top-level flowgraph window. Its own layout is fixed: an error banner (when
// there is one) above g_gui_area, which is the part a flowgraph arranges.
static QWidget* g_container = nullptr;
// Every GUI widget this run built lives in here, in the layout the flowgraph's
// GUI Layout block asked for. Kept separate from g_container so the layout
// object can be swapped per run -- and per live Arrange drag -- without the
// banner or the window's own geometry being caught up in it.
static QWidget* g_gui_area = nullptr;
static unsigned int g_run_generation = 0;
static std::string g_pending_success_message;
// Scheduler failures arrive asynchronously from worker threads. Keep the
// delayed startup verdict from replacing a failure with RUNNER_PASS.
static bool g_runtime_failed = false;

// This run's widgets, in flowgraph order, for the layout pass and for re-laying
// out on the fly when the editor sends a new spec. QPointer because run_now()
// deleteLater()s the previous run's widgets: a stale entry nulls itself rather
// than dangling.
struct PlacedWidget {
    std::string name;              // block ID, which is what a tile is keyed by
    std::string id;                // GRC block id, for the editor's palette
    QPointer<QWidget> widget;
    // Where it actually ended up, which is not always what the spec asked for:
    // a widget the spec says nothing about is given a row of its own.
    gui_layout::Tile tile;
};
static std::vector<PlacedWidget> g_widgets;
constexpr int kMinGridRowHeight = 8;

// A grid tile's dimensions come from the GUI Layout block, not from the size
// hint of whichever widget happens to occupy it. QGridLayout normally feeds a
// QWidgetItem's preferred and minimum sizes into its track calculation before
// distributing the remaining space by stretch factor. Different widgets then
// make nominally equal columns unequal (a Range's slider is especially good at
// this), so use a neutral item at this one outer layout boundary. The widget's
// own child layout still renders normally inside the rectangle it receives.
class TileWidgetItem final : public QWidgetItem {
public:
    explicit TileWidgetItem(QWidget* widget) : QWidgetItem(widget) {}

    QSize sizeHint() const override { return QSize(0, 0); }
    QSize minimumSize() const override { return QSize(0, 0); }
    QSize maximumSize() const override {
        return QSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    }
    // Track stretch is declared uniformly on the grid itself. Marking a
    // spanning item expansive makes QGridLayout feed that span back into its
    // multi-cell distribution and biases those tracks all over again.
    Qt::Orientations expandingDirections() const override { return {}; }
    bool isEmpty() const override { return false; }
    bool hasHeightForWidth() const override { return false; }
};

// QGridLayout is useful for ownership, invalidation and normal QWidget layout
// propagation, but its multi-cell solver does not promise equal physical track
// sizes: it may redistribute a spanning item's constraints across only that
// span. GUI Layout does promise a proportional grid, so correct the item
// rectangles after Qt's normal layout pass using the stored tile coordinates.
class ProportionalGridLayout final : public QGridLayout {
public:
    ProportionalGridLayout(QWidget* parent, int columns)
        : QGridLayout(parent), d_columns(std::max(1, columns)) {}

    void addTile(QWidget* widget, const gui_layout::Tile& tile) {
        // A tile is the outer widget's size contract. TileWidgetItem keeps the
        // widget's hints out of QGridLayout's track calculation, but
        // QWidget::setGeometry() separately clamps the final rectangle to an
        // explicit minimumSize(). Plot wrappers commonly carry a desktop-sized
        // minimum (fosphor is 640x560), which otherwise makes a narrow tile
        // spill across its neighbours even though the tracks themselves are
        // correct. Child layouts retain their own constraints and render as
        // well as the assigned rectangle permits.
        widget->setMinimumSize(0, 0);
        addChildWidget(widget);
        auto* item = new TileWidgetItem(widget);
        QGridLayout::addItem(item, tile.row, tile.col, tile.h, tile.w);
        d_tiles.push_back({ item, tile });
    }

    void setGeometry(const QRect& rect) override {
        QGridLayout::setGeometry(rect);
        if (d_tiles.empty())
            return;

        int left = 0, top = 0, right = 0, bottom = 0;
        getContentsMargins(&left, &top, &right, &bottom);
        const int gap = std::max(0, spacing());
        int rows = 0;
        for (const Entry& entry : d_tiles)
            rows = std::max(rows, entry.tile.row + entry.tile.h);
        const int horizontal = std::max(
            0, rect.width() - left - right - (d_columns - 1) * gap);
        const int vertical = std::max(
            rows * kMinGridRowHeight,
            rect.height() - top - bottom - std::max(0, rows - 1) * gap);

        // edge(k) is the leading edge of track k. Subtract one trailing gap
        // from the exclusive edge so a tile contains only its internal gaps.
        const auto edge = [gap](int k, int space, int tracks) {
            return (k * space) / tracks + k * gap;
        };
        for (const Entry& entry : d_tiles) {
            const auto& tile = entry.tile;
            const int x = rect.x() + left + edge(tile.col, horizontal, d_columns);
            const int y = rect.y() + top + edge(tile.row, vertical, rows);
            const int x2 = rect.x() + left +
                           edge(tile.col + tile.w, horizontal, d_columns) - gap;
            const int y2 = rect.y() + top + edge(tile.row + tile.h, vertical, rows) - gap;
            entry.item->setGeometry(
                QRect(x, y, std::max(0, x2 - x), std::max(0, y2 - y)));
        }
    }

private:
    struct Entry {
        QLayoutItem* item;
        gui_layout::Tile tile;
    };
    int d_columns;
    std::vector<Entry> d_tiles;
};

struct VariableControl {
    double value;
    BuiltBlock built;
};

// Variable controls (Range/Chooser/Button, Function Probe) are built once up front so their
// value is resolvable regardless of graph order. (Definition in grc_lower.hpp.)
using grc_lower::is_variable_control;

// GRC's implicit minoutbuf/maxoutbuf parameters are item counts, not bytes.
// Its generated Python applies only positive values, after construction and
// before the graph is connected. Do the same here so GNU Radio's normal buffer
// allocator sees the requests when top_block::start() flattens the graph.
static long positive_output_buffer_limit(const nlohmann::json& params,
                                         const char* key)
{
    auto it = params.find(key);
    if (it == params.end())
        return 0;

    long value = 0;
    if (it->is_number_integer()) {
        value = it->get<long>();
    } else if (it->is_number_float()) {
        const double number = it->get<double>();
        if (!std::isfinite(number) || std::trunc(number) != number ||
            number > static_cast<double>(std::numeric_limits<long>::max()) ||
            number < static_cast<double>(std::numeric_limits<long>::min()))
            throw std::runtime_error(std::string(key) + " must be an integer");
        value = static_cast<long>(number);
    } else if (it->is_string()) {
        const std::string text = it->get<std::string>();
        std::size_t used = 0;
        try {
            value = std::stol(text, &used);
        } catch (const std::exception&) {
            throw std::runtime_error(std::string(key) + " must be an integer");
        }
        if (used != text.size())
            throw std::runtime_error(std::string(key) + " must be an integer");
    } else {
        throw std::runtime_error(std::string(key) + " must be an integer");
    }
    return value > 0 ? value : 0;
}

static void apply_output_buffer_limits(const gr::basic_block_sptr& basic,
                                       const nlohmann::json& params)
{
    if (!basic)
        return;
    const long minimum = positive_output_buffer_limit(params, "minoutbuf");
    const long maximum = positive_output_buffer_limit(params, "maxoutbuf");
    if (minimum == 0 && maximum == 0)
        return;

    if (auto block = std::dynamic_pointer_cast<gr::block>(basic)) {
        if (minimum > 0)
            block->set_min_output_buffer(minimum);
        if (maximum > 0)
            block->set_max_output_buffer(maximum);
        return;
    }
    if (auto hierarchy = std::dynamic_pointer_cast<gr::hier_block2>(basic)) {
        if (minimum > std::numeric_limits<int>::max() ||
            maximum > std::numeric_limits<int>::max())
            throw std::runtime_error("hierarchical output buffer limit is too large");
        if (minimum > 0)
            hierarchy->set_min_output_buffer(static_cast<int>(minimum));
        if (maximum > 0)
            hierarchy->set_max_output_buffer(static_cast<int>(maximum));
    }
}

static bool is_runtime_object(const std::string& id)
{
    return id == "variable_constellation" ||
           id == "variable_constellation_rect" ||
           // gr-fec's coder definitions: GRC variables holding a coder object
           // (or a list of them) for an FEC block to name.
           id == "variable_cc_decoder_def" ||
           id == "variable_cc_encoder_def" ||
           id == "variable_ccsds_encoder_def" ||
           id == "variable_dummy_decoder_def" ||
           id == "variable_dummy_encoder_def" ||
           id == "variable_repetition_decoder_def" ||
           id == "variable_repetition_encoder_def" ||
           id == "variable_tag_object" ||
           // Files the window's grid spec; see gui_layout.hpp.
           id == "wasm_gui_layout";
}

static nlohmann::json resolve_variables(
    const nlohmann::json& params,
    const std::map<std::string, VariableControl>& variables)
{
    nlohmann::json resolved = params;
    for (auto& item : resolved.items()) {
        if (!item.value().is_string())
            continue;
        const std::string expression = item.value().get<std::string>();
        auto variable = variables.find(expression);
        if (variable != variables.end())
            item.value() = variable->second.value;
        if (!live_expr::is_program(expression))
            continue;
        std::map<std::string, double> starting;
        for (const auto& [name, control] : variables)
            starting[name] = control.value;
        const auto value = live_expr::Program(expression).evaluate(starting);
        if (!value)
            throw std::runtime_error(
                "parameter '" + item.key() + "' has no value to start with: its "
                "expression divides by zero, or is otherwise undefined, at the "
                "starting value of the controls it uses");
        item.value() = *value;
    }
    return resolved;
}

// --- diagnostics: snapshot of the running graph for gr_stats_json() ----------
struct StatBlock {
    std::string name, id;
    gr::block_sptr blk;
    bool has_out = false;  // appears as a source in some connection
    bool has_in = false;   // appears as a sink in some connection
    bool is_ref = false;   // the reference point for the realtime factor
    bool is_widget = false;  // grew a QWidget: a GUI sink, or a QT GUI control
    // Items per second this block moves when the graph is exactly keeping up,
    // read at construction from the block's *own* parameters -- see
    // declared_item_rate(). 0 means it declares no rate, which is what makes it
    // ineligible to be the reference point.
    double item_rate = 0.0;
};
static std::vector<StatBlock> g_stats;
// One polling timer per Function Probe; see build_function_probe().
static std::vector<std::unique_ptr<QTimer>> g_function_probes;
static int g_scheduler_workers = 0;
// Blocks whose hardware has not finished coming up. A USRP opens its device
// lazily on the first work() call -- the only place it safely can, see
// usrp_b2xx_source.cpp -- and that takes seconds on a warm B2xx and minutes on
// one that still needs its FPGA image. The startup verdict waits for this to
// reach zero rather than firing on a fixed timer and calling a device that has
// not opened yet a success.
//
// Seeded from the lowered graph in run_now(), before the scheduler starts, and
// decremented by gr_hardware_init_end(). Seeding it up front is what tells "not
// started" from "finished": a block reports itself only once its work() runs, so
// a counter that begins at zero reads as ready while the block's thread is still
// waiting for its first slice -- which on a graph of 20 threads is easily longer
// than the verdict timer. Written from block threads, read on the main thread.
static std::atomic<int> g_hardware_pending{0};
// Of those, how many are inside their open right now. Only the heartbeat's
// wording and the timeout message depend on it.
static std::atomic<int> g_hardware_initializing{0};
// Threads UHD creates outside the scheduler; set when the flowgraph is lowered,
// see usrp_aux_threads(). Kept distinct from g_scheduler_workers because they are
// not DSP threads and must not be reported as such.
static int g_usrp_aux_threads = 0;
// Expected item rate at the reference block -- the realtime factor's
// denominator. Deliberately *not* a graph-wide maximum sample rate: the
// numerator is measured at one block, so the denominator has to come from that
// same block or a decimated/vector-port graph reads as far behind while it is
// keeping up perfectly.
static double g_ref_item_rate = 0.0;
static std::chrono::steady_clock::time_point g_run_start;

// Show an error inside the flowgraph window. Without this a failure is invisible:
// the #result div lives under Qt's canvas, and a graph that dies during
// construction just leaves an empty window (no sink widget was ever added). The
// banner is reused, and run_now() hides it, so a later successful run starts
// clean. Main thread only.
//
// It sits in g_container's own fixed layout, above the arranged area, rather
// than in the arrangement: a flowgraph that failed to build has no widgets and
// therefore no grid to put a banner in, and a run that replaces the grid must
// not take the reason the last one failed with it.
static QPointer<QLabel> g_error_banner;
static void show_error_in_window(const QString& title, const std::string& msg) {
    auto* outer = g_container ? qobject_cast<QVBoxLayout*>(g_container->layout()) : nullptr;
    if (!outer)
        return;
    if (!g_error_banner) {
        g_error_banner = new QLabel(g_container);
        g_error_banner->setWordWrap(true);
        g_error_banner->setAlignment(Qt::AlignCenter);
        g_error_banner->setTextInteractionFlags(Qt::TextSelectableByMouse);
        g_error_banner->setStyleSheet(QStringLiteral(
            "color:#b00020; background:#fff3f3; border:1px solid #f0c0c0;"
            "padding:12px; font-size:14px;"));
        outer->insertWidget(0, g_error_banner);
    }
    g_error_banner->setText(title + QStringLiteral("\n\n") + QString::fromStdString(msg));
    g_error_banner->show();
}

// Tell the editor which widgets this run actually built and where they ended up,
// so its designer can offer them as tiles and its Arrange overlay can draw
// handles over them. Sent as one JSON string because EM_ASM splits its macro
// arguments on top-level commas, which rules out building the object in JS.
static void post_widgets_to_editor(const std::string& payload) {
    EM_ASM({
        var text = UTF8ToString($0);
        try { window.__grGuiLayout = JSON.parse(text); }
        catch (_) { window.__grGuiLayout = null; }
        // Browser-native sinks (the Spectrum Analyzer, fosphor's WebGPU path)
        // float their display over an empty QWidget placeholder and need its
        // rectangle. This report already carries every widget's, so they read
        // it from here instead of each polling its own widget on a timer.
        var listeners = globalThis.__grGuiLayoutListeners;
        if (listeners)
            for (var i = 0; i < listeners.length; ++i) {
                try { listeners[i](window.__grGuiLayout); }
                catch (e) { console.error('GUI layout listener failed: ' + e); }
            }
        if (window.parent && window.parent !== window) {
            var m = {};
            m.type = 'gr-widgets';
            m.payload = text;
            window.__grPostToEditor(m);
        }
    }, payload.c_str());
}

// Lay this run's widgets out in g_gui_area, replacing whatever arrangement was
// there. Called once per run and again for every live Arrange edit, so it has to
// be idempotent: it builds a fresh layout object each time rather than mutating
// one, which is also the only way to change a QGridLayout's spans.
static void apply_gui_layout() {
    if (!g_gui_area)
        return;
    // Detach the widgets before the layout that holds them is destroyed; they
    // belong to this run, not to the arrangement, and are re-added below.
    if (auto* previous = g_gui_area->layout()) {
        QLayoutItem* item;
        while ((item = previous->takeAt(0)) != nullptr)
            delete item;
        delete previous;
    }
    const gui_layout::Spec& spec = gui_layout::runtime_spec();
    if (!spec.present) {
        // No GUI Layout block: the full-width vertical stack every flowgraph got
        // before this existed, which is what an older .grc still deserves.
        auto* column = new QVBoxLayout(g_gui_area);
        int row = 0;
        for (auto& placed : g_widgets) {
            if (!placed.widget)
                continue;
            column->addWidget(placed.widget);
            placed.widget->show();
            placed.tile = { 0, row++, gui_layout::kDefaultColumns, 1 };
        }
        return;
    }

    constexpr int kGridMargin = 4;
    constexpr int kGridSpacing = 4;
    auto* grid = new ProportionalGridLayout(g_gui_area, spec.columns);
    grid->setContentsMargins(kGridMargin, kGridMargin, kGridMargin, kGridMargin);
    grid->setSpacing(kGridSpacing);
    // Every column and row stretches equally, which is what makes a tile's w and
    // h proportional rather than absolute: the window's width is shared between
    // `columns` columns, so a 6-wide tile is half of any window.
    for (int c = 0; c < spec.columns; ++c)
        grid->setColumnStretch(c, 1);

    int next_row = gui_layout::rows_used(spec);
    int last_row = 0;
    for (auto& placed : g_widgets) {
        if (!placed.widget)
            continue;
        auto found = spec.tiles.find(placed.name);
        // A widget with no tile of its own -- a sink added since the flowgraph
        // was last arranged -- goes full width under everything that has one, so
        // it is never invisible. The editor gives it a real tile on the next
        // edit; until then this is where it appears, and where the Arrange
        // overlay draws its handle.
        const int rows = is_variable_control(placed.id) ? gui_layout::kControlRows
                         : gui_layout::is_progress_widget(placed.id)
                             ? gui_layout::kProgressRows
                             : gui_layout::kSinkRows;
        placed.tile = found != spec.tiles.end()
            ? found->second
            : gui_layout::Tile{ 0, next_row, spec.columns, rows };
        if (found == spec.tiles.end())
            next_row += rows;
        grid->addTile(placed.widget, placed.tile);
        placed.widget->show();
        last_row = std::max(last_row, placed.tile.row + placed.tile.h);
    }
    // Columns already scale down with the window (equal stretch above), so a
    // narrow tab shrinks every tile's width for free. Rows don't: a fixed
    // per-row minimum is exactly what makes an arrangement taller than the
    // window clip at the bottom instead of shrinking to fit, which is normally
    // fine (there's a scrollable tab behind it) but is the wrong call for a
    // window too small to scroll at all -- an embedded flowgraph a few rows of
    // widgets and a hundred-odd pixels tall. Scale row_height down so the whole
    // arrangement fits vertically instead, floored so a widget never collapses
    // to nothing.
    int row_height = spec.row_height;
    if (last_row > 0) {
        // Margins and inter-row spacing consume part of the area too. Leaving
        // them out makes the requested minima impossible to satisfy, and Qt's
        // emergency shrink pass then gives nominally equal rows unequal sizes.
        const int available = g_gui_area->height() - 2 * kGridMargin -
                              std::max(0, last_row - 1) * kGridSpacing;
        if (available > 0 && available < last_row * row_height)
            row_height = std::max(kMinGridRowHeight, available / last_row);
    }
    for (int r = 0; r < last_row; ++r) {
        grid->setRowStretch(r, 1);
        grid->setRowMinimumHeight(r, row_height);
    }
    grid->activate();
    // Shrink the whole arrangement's text along with its rows: a QwtPlot reads
    // its axis tick-label font from the widget's own font() (DisplayPlot.cc),
    // and every widget below g_gui_area that never called setFont() itself
    // inherits whatever is set here -- so one setFont() on the shared parent is
    // enough to shrink labels, buttons and plot axes together, with no per-sink
    // code. Scaled from the same base font every time (never from the last
    // scaled result), so repeated calls at a since-grown size recover it.
    static const QFont kBaseFont = g_gui_area->font();
    QFont font = kBaseFont;
    if (row_height < spec.row_height) {
        const double scale = double(row_height) / double(spec.row_height);
        const double base_pt =
            kBaseFont.pointSizeF() > 0 ? kBaseFont.pointSizeF() : QFontInfo(kBaseFont).pointSizeF();
        font.setPointSizeF(std::max(6.0, base_pt * scale));
    }
    g_gui_area->setFont(font);
}

// What the editor needs to draw handles over the live widgets: the tiles as
// placed, and the on-screen rectangle the grid occupies inside the iframe. Qt's
// global coordinates are relative to the browser-backed QScreen, which is the
// container div filling the runner page, so they are the iframe's own CSS
// pixels and the editor can position an overlay with them directly.
//
// Sent only when something changes, from the same timer that publishes
// diagnostics: the rectangle moves whenever the window is dragged, resized or
// maximized, and none of those is an event this file otherwise hears about.
static std::string g_last_layout_payload;
static void publish_gui_layout(bool force) {
    if (!g_gui_area)
        return;
    const gui_layout::Spec& spec = gui_layout::runtime_spec();
    const QPoint origin = g_gui_area->mapToGlobal(QPoint(0, 0));
    nlohmann::json payload;
    payload["columns"] = spec.present ? spec.columns : gui_layout::kDefaultColumns;
    payload["rowHeight"] = spec.present ? spec.row_height : gui_layout::kDefaultRowHeight;
    payload["arranged"] = spec.present;
    payload["rect"] = { { "x", origin.x() }, { "y", origin.y() },
                        { "width", g_gui_area->width() },
                        { "height", g_gui_area->height() } };
    nlohmann::json widgets = nlohmann::json::array();
    for (const auto& placed : g_widgets) {
        if (!placed.widget)
            continue;
        // Two geometries, because two consumers want different things. The tile
        // is what the Arrange overlay drags; the pixel rectangle is where this
        // widget actually is on the Qt canvas, which is what a screenshot has to
        // crop to. Same coordinate system as `rect` above -- Qt's global
        // coordinates are this iframe's own CSS pixels.
        const QPoint at = placed.widget->mapToGlobal(QPoint(0, 0));
        widgets.push_back({ { "name", placed.name }, { "id", placed.id },
                            { "col", placed.tile.col }, { "row", placed.tile.row },
                            { "w", placed.tile.w }, { "h", placed.tile.h },
                            { "visible", placed.widget->isVisible() },
                            { "rect", { { "x", at.x() }, { "y", at.y() },
                                        { "width", placed.widget->width() },
                                        { "height", placed.widget->height() } } } });
    }
    payload["widgets"] = std::move(widgets);
    std::string text = payload.dump();
    if (!force && text == g_last_layout_payload)
        return;
    g_last_layout_payload = std::move(text);
    post_widgets_to_editor(g_last_layout_payload);
}

// Publish geometry when it actually changes, rather than waiting for the next
// stats tick. The 3 Hz sweep below remains as the backstop -- it is what catches
// a change no Qt event reports -- but an overlay that has to sit exactly on top
// of a plot should not be a third of a second behind a resize.
//
// Coalesced onto the next event-loop turn on purpose: apply_gui_layout() moves
// every widget in one pass and a window resize moves them all again, so
// publishing per event would serialize the whole payload once per widget for a
// single visible change.
static bool g_publish_scheduled = false;
static void schedule_publish_gui_layout() {
    if (g_publish_scheduled)
        return;
    g_publish_scheduled = true;
    QTimer::singleShot(0, [] {
        g_publish_scheduled = false;
        publish_gui_layout(false);
    });
}

// Watches a placed widget and the area holding them. Qt sends Move only when a
// widget's position changes *relative to its parent*, so watching the widgets
// alone is not enough: show_error_in_window() inserts a banner above g_gui_area
// and shifts every widget down without one of them hearing about it.
//
// No Q_OBJECT and no moc pass: eventFilter() is a virtual, not a slot.
class GeometryWatcher : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        switch (event->type()) {
        case QEvent::Move:
        case QEvent::Resize:
        case QEvent::Show:
        case QEvent::Hide:
            schedule_publish_gui_layout();
            break;
        default:
            break;
        }
        return QObject::eventFilter(watched, event);
    }
};
static GeometryWatcher* geometry_watcher() {
    static GeometryWatcher* watcher = new GeometryWatcher();
    return watcher;
}

// Re-arrange a running flowgraph from a spec the editor just edited, without
// restarting it: the Arrange overlay drags a live plot around and the plot keeps
// plotting. Called from runner.html when the parent frame posts a new spec.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_apply_gui_layout(const char* tiles_json,
                                                         int columns,
                                                         int row_height) {
    if (!tiles_json)
        return;
    gui_layout::runtime_spec() = gui_layout::parse(tiles_json, columns, row_height);
    apply_gui_layout();
    // The tiles changed, so the editor's own overlay geometry is stale; it will
    // not hear about it from the change it just made.
    publish_gui_layout(true);
}

// The numbers behind the plots, for whoever asked -- the debug panel, a test, or
// the editor's assistant reading a spectrum rather than looking at one. See
// plot_data.hpp for the shape and for why Qwt's public dictionary is enough.
//
// The result is published onto a global instead of returned as a pointer, for
// the reason publish_stats() gives: Qt's WASM build does not reliably hand out
// ccall/cwrap/UTF8ToString on the module, and the raw exports plus a global are
// the path that always works. The caller reads window.__grplots straight after.
//
// Called from the browser main thread, which is the Qt main thread here -- the
// same thread the sinks repaint on, so this never reads a half-drawn curve.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_read_plot_data(const char* only,
                                                       int max_points) {
    std::vector<plot_data::Target> targets;
    for (const auto& placed : g_widgets) {
        if (placed.widget)
            targets.push_back({ placed.name, placed.id, placed.widget.data() });
    }
    const std::string json =
        plot_data::to_json(targets, only ? std::string(only) : std::string(), max_points);
    EM_ASM({ if (typeof window !== 'undefined') window.__grplots = UTF8ToString($0); },
           json.c_str());
}

// Ask the flowgraph to finish, so a block with something to finish gets to.
//
// SigMF Sink is why this exists. Pressing Stop in the editor unloads this frame,
// and unloading it kills the writer worker with the tail of the recording still
// in shared memory -- or, where the browser has no File System Access API and the
// recording is buffered rather than streamed, with the whole of it. The editor
// asks for this first, for a flowgraph that needs it, and waits for the
// acknowledgement runner.html posts back.
//
// **This signals and returns; it must not join.** The browser main thread calls
// it, and every block's stop() runs on that block's own scheduler thread -- where
// BrowserFileSink's makes a proxied MAIN_THREAD_EM_ASM call to reach its writer.
// Blocking here (scheduler::wait(), the way run_now() tears down for a re-run)
// deadlocks outright: the block waits for the main thread to run its JS, and the
// main thread waits for the block to exit. What runner.html waits for instead is
// the writers reporting their files closed, which is the only part of a shutdown
// that unloading the frame would actually lose.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_shutdown_flowgraph() {
    if (!g_sched)
        return;
    g_function_probes.clear();
    try {
        g_sched->stop();
    } catch (...) {
        // Nothing useful is left to do about a block that throws on the way
        // down, and the caller is about to discard this frame regardless.
    }
}

// Mirror a message to the editor (parent frame), which logs it next to the Run
// that produced it.
static void post_error_to_editor(const std::string& msg) {
    EM_ASM({
        if (window.parent && window.parent !== window) {
            var m = {};
            m.type = 'gr-error';
            m.message = UTF8ToString($0);
            window.__grPostToEditor(m);
        }
    }, msg.c_str());
}

// Informational runner messages use their own event rather than stdout so they
// appear promptly and individually in the editor console. Keep console.log as
// well so direct runner pages and the browser smoke suite can inspect them.
static void post_info_to_editor(const std::string& msg) {
    EM_ASM({
        var text = UTF8ToString($0);
        console.log(text);
        if (window.parent && window.parent !== window) {
            var m = {};
            m.type = 'gr-info';
            m.message = text;
            window.__grPostToEditor(m);
        }
    }, msg.c_str());
}

// GNU Radio logs scheduler/block failures — notably the exception
// thread_body_wrapper catches when a block's work() throws — through spdlog. In
// this build its default backend has NO sinks: gr::logging reads the sink from
// the "log_file" pref, which is empty because there is no config file in the
// browser, so every message is dropped.
//
// Both halves of the logger have to reach the user, and they are not the same
// kind of event:
//
//   * error and above is a failure. It gets the in-window banner and the
//     editor's `gr-error` channel, the same places a failed run goes.
//   * everything below is a block reporting on itself — Message Debug's `log`
//     port, Print Header, a filter announcing its taps. Natively that goes to
//     the console; here it goes to *stdout*, because runner.html already hooks
//     Emscripten's print, batches the lines and caps the volume before handing
//     them to the editor's console pane. A Message Debug on a fast frame source
//     emits thousands of lines a second, so reusing that batching matters —
//     posting each record straight to the parent frame would drown it.
static void report(bool ok, const std::string& msg);

class BrowserLogSink : public spdlog::sinks::base_sink<std::mutex> {
protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        const std::string text(msg.payload.begin(), msg.payload.end());
        // Emscripten has no thread-naming API. GNU Radio logs the unavailable
        // cosmetic operation as an error once per scheduler thread even though
        // the threads and flowgraph continue normally.
        if (text.find("set_thread_name(gr_thread_t, string) not implemented") !=
            std::string::npos)
            return;

        if (msg.level < spdlog::level::err) {
            // Tagged the way GNU Radio's own console sink tags it, so a log line
            // is distinguishable from a block's plain stdout in the same pane.
            const auto level = spdlog::level::to_string_view(msg.level);
            const std::string name(msg.logger_name.begin(), msg.logger_name.end());
            std::printf("%.*s: %s%s%s\n",
                        static_cast<int>(level.size()), level.data(),
                        name.c_str(), name.empty() ? "" : " - ", text.c_str());
            return;
        }

        // Sinks run on GR's per-block threads; widgets and the DOM are main-thread
        // only, so hop across via the Qt event loop.
        QMetaObject::invokeMethod(
            qApp,
            [text] {
                report(false, text);
            },
            Qt::QueuedConnection);
    }
    void flush_() override {}
};

static void report(bool ok, const std::string& msg) {
    if (!ok) g_runtime_failed = true;
    // marshalled to the browser main thread by Qt/emscripten as needed
    EM_ASM({
        var d = document.getElementById('result') ||
            document.body.appendChild(Object.assign(document.createElement('div'), {id:'result'}));
        d.setAttribute('data-status', $0 ? 'pass' : 'fail');
        d.textContent = ($0 ? 'RESULT: RUNNER_PASS ' : 'RESULT: RUNNER_FAIL ') + UTF8ToString($1);
    }, ok ? 1 : 0, msg.c_str());
    if (!ok) {
        show_error_in_window(QStringLiteral("Flowgraph error"), msg);
        post_error_to_editor(msg);  // lands in the editor's log
    }
}

// Must round exactly as poolTierForBlockCount() in runner.html does: that one
// sizes the prewarmed pool from a guess, this one tops it up once the flattened
// graph gives the real thread count, so a coarser rule here would re-inflate the
// pool and undo the finer one there. Multiples of 8 — see runner.html for why
// the slack is worth the ~50-100 ms per prewarmed worker.
static int worker_tier_for(int required_workers) {
    const int rounded = ((std::max(0, required_workers) + 7) / 8) * 8;
    return std::min(256, std::max(8, rounded));
}

// The startup verdict. Normally this is one 2.5 s timer: long enough for a graph
// to fail loudly, short enough not to feel slow. A flowgraph holding hardware that
// is still initialising re-arms it instead, so "the graph started" is not reported
// as success while a radio is still loading firmware.
//
// Bounded, because a device that never comes up must not leave the run hanging
// for ever; and noisy about it, because several minutes of silence on a first-ever
// FPGA load is indistinguishable from a hang.
static constexpr int kStartupPollMs = 500;
static constexpr int kHardwareInitTimeoutMs = 300000;  // 5 minutes

// What the heartbeat says while it waits. A block that knows which stage it is in
// replaces this through gr_hardware_init_note() -- "loading firmware image" reads
// better than "still initialising hardware" through a 40 s wait -- and silences
// the heartbeat entirely with an empty string, for a stage short enough that a
// progress line is just noise.
static std::mutex g_hardware_note_mutex;
static std::string g_hardware_note;
static void schedule_startup_verdict(const std::string& msg,
                                     unsigned int generation,
                                     int waited_ms) {
    QTimer::singleShot(waited_ms ? kStartupPollMs : 2500,
                       [msg, generation, waited_ms] {
        if (generation != g_run_generation || g_runtime_failed)
            return;
        const int elapsed = waited_ms + (waited_ms ? kStartupPollMs : 2500);
        if (g_hardware_pending.load() == 0) {
            report(true, msg);
            return;
        }
        if (elapsed >= kHardwareInitTimeoutMs) {
            const std::string secs = std::to_string(kHardwareInitTimeoutMs / 1000);
            // A block that never got to open its device is a scheduler that never
            // ran it, not a slow device; say which.
            report(false, g_hardware_initializing.load() > 0
                              ? "hardware did not finish initialising within " +
                                    secs + "s; see the messages above"
                              : "a hardware block was never scheduled within " +
                                    secs + "s; see the messages above");
            return;
        }
        // Roughly every 10 s, so a long load looks alive.
        if (elapsed % 10000 < kStartupPollMs) {
            std::string note;
            {
                std::lock_guard<std::mutex> lock(g_hardware_note_mutex);
                note = g_hardware_note;
            }
            if (!note.empty())
                emscripten_out((note + " (" + std::to_string(elapsed / 1000) +
                                "s)").c_str());
        }
        schedule_startup_verdict(msg, generation, elapsed);
    });
}

// Called from a block's own thread while it brings hardware up. Exported so a
// side module (the USRP lives in b2xx.wasm) can reach them.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_hardware_init_begin() {
    if (g_hardware_initializing.fetch_add(1) == 0) {
        std::lock_guard<std::mutex> lock(g_hardware_note_mutex);
        g_hardware_note = "still initialising hardware";
    }
}

// A radio's own counters, for a block that reaches hardware from inside wasm
// rather than through a JavaScript worker.
//
// The four WebUSB radios with a reader worker publish theirs to
// `window.__grUsbStats` from runner.html, because the worker is already posting
// messages to the main thread. A USRP has no worker -- libusb does the transfers
// inside the module -- and its counters live on a GNU Radio block thread, which
// cannot touch `window` without proxying and blocking on Qt's event loop. So they
// come here instead and ride out in the stats snapshot, which is built on the
// main thread anyway.
//
// Whatever the block last published, verbatim. Read on the main thread.
static std::mutex g_radio_stats_mutex;
static std::string g_radio_stats;

extern "C" EMSCRIPTEN_KEEPALIVE void gr_radio_stats_publish(const char* json) {
    std::lock_guard<std::mutex> lock(g_radio_stats_mutex);
    g_radio_stats = json ? json : "";
}

// Called from the bringing-up block's thread -- or, for the USRP, from UHD's own
// logging thread -- to say what is being waited on. Empty silences the heartbeat.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_hardware_init_note(const char* text) {
    std::lock_guard<std::mutex> lock(g_hardware_note_mutex);
    g_hardware_note = text ? text : "";
}
// Once per hardware block, whether its open succeeded or not: the block reports
// its own failure, and the verdict is about the graph having *started*. Clamped
// rather than trusted, so a block calling this without a matching seed (one the
// count below does not know about) cannot push the run into a negative that the
// verdict would never see reach zero.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_hardware_init_end() {
    if (g_hardware_initializing.load() > 0)
        g_hardware_initializing.fetch_sub(1);
    if (g_hardware_pending.load() > 0)
        g_hardware_pending.fetch_sub(1);
}

// What top_block_impl::start() does, minus its scheduler choice. Called on the
// browser main thread, from inside run_now()'s try/catch (directly, or through
// the worker preload's completion callback) -- so validate() rejecting a graph
// surfaces as RUNNER_FAIL rather than throwing out of a detached thread.
static void start_prepared_flowgraph(unsigned int generation) {
    if (generation != g_run_generation || !g_tb)
        return;
    g_ffg = g_tb->flatten();
    g_ffg->validate();
    g_ffg->setup_connections();
    // 100000000 is top_block::start()'s own default for max_noutput_items.
    g_sched = g_plugin->make(g_ffg, 100000000, /*catch_exceptions=*/true);
    g_run_start = std::chrono::steady_clock::now();
    for (const auto& probe : g_function_probes)
        probe->start();
    // Where the detached top_block::run() used to be. run() is start() + wait();
    // the wait half still needs a thread of its own, so a graph that finishes by
    // itself is reaped without the main thread ever blocking. This thread is the
    // "+ 1" in the worker sizing below.
    auto sched = g_sched;
    std::thread([sched] { sched->wait(); }).detach();
    const std::string msg = g_pending_success_message;
    schedule_startup_verdict(msg, generation, 0);
}

// Called on the browser main thread after every newly allocated Worker has
// loaded the main WASM module and all currently loaded side modules.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_finish_worker_preload(
    int generation, int succeeded) {
    EM_ASM({ globalThis.__grTierPreloading = false; });
    if (!succeeded) {
        if (static_cast<unsigned int>(generation) == g_run_generation)
            report(false, "worker preload failed");
        return;
    }
    start_prepared_flowgraph(static_cast<unsigned int>(generation));
}

static void preload_workers_then_start(int target, unsigned int generation) {
    EM_ASM({
        var target = $0;
        var generation = $1;
        globalThis.__grPoolTier = target;
        globalThis.__grTierPreloading = true;
        var loads = [];
        try {
            while (PThread.unusedWorkers.length + PThread.runningWorkers.length < target) {
                PThread.allocateUnusedWorker();
                var worker = PThread.unusedWorkers[PThread.unusedWorkers.length - 1];
                loads.push(PThread.loadWasmModuleToWorker(worker));
            }
        } catch (error) {
            console.error('worker preload failed:', error);
            globalThis.__grTierPreloading = false;
            _gr_finish_worker_preload(generation, 0);
            return;
        }
        Promise.all(loads).then(function() {
            globalThis.__grTierPreloading = false;
            _gr_finish_worker_preload(generation, 1);
        }).catch(function(error) {
            console.error('worker preload failed:', error);
            globalThis.__grTierPreloading = false;
            _gr_finish_worker_preload(generation, 0);
        });
    }, target, generation);
}

// A parameter that is meant to be a number but may arrive as anything (a string
// expression a flowgraph handed straight to runner.html never had evaluated, a
// null, an absent key). Returns 0 rather than throwing, which the
// `params.value("samp_rate", 0.0)` this replaced did not: a rate arriving as a
// string took the whole flowgraph down with a json type error, and a
// diagnostic must never be the thing that kills a run.
static double numeric_param(const nlohmann::json& params, const char* key) {
    auto item = params.find(key);
    if (item == params.end() || !item->is_number())
        return 0.0;
    const double value = item->get<double>();
    return std::isfinite(value) ? value : 0.0;
}

// The item rate a block moves when the graph is exactly keeping up, read from
// the block's own parameters. Two conversions matter and both used to be
// missing:
//
//   * a throttle keeps its rate in `samples_per_second`, not `samp_rate` -- so
//     the one block that *defines* a graph's realtime rate was the one whose
//     rate was never read, and a throttle-paced graph reported no factor at all;
//   * the item counters count *items*, and an item on a vector port is `vlen`
//     samples, so a `samp_rate` has to be divided by `vlen` to be comparable.
//
// The throttle is deliberately not divided, and its parameter name is a trap:
// `samples_per_second` is already an *item* rate. throttle_impl::work() sleeps
// until `d_start + d_sample_period * d_total_items`, and `d_total_items` counts
// items -- so a throttle at 48000 with vlen 8 emits 48000 vectors a second,
// which is 384000 samples. Dividing here would have it read as 8x realtime.
//
// 0 means "this block declares no rate", which is how a candidate excludes
// itself from being the reference point.
static double declared_item_rate(const nlohmann::json& params) {
    if (const double paced = numeric_param(params, "samples_per_second"); paced > 0.0)
        return paced;
    const double rate = numeric_param(params, "samp_rate");
    if (rate <= 0.0) return 0.0;
    // GRC spells a vector length `vlen` almost everywhere and `num_items` on
    // Stream to Vector; either way it is how many samples one item carries.
    double vlen = numeric_param(params, "vlen");
    if (vlen <= 0.0) vlen = numeric_param(params, "num_items");
    return vlen > 0.0 ? rate / vlen : rate;
}

// A setter as a live variable may call it. A slider is bounded by its own range,
// but an expression or a probed stream is not, and an exception out of a setter
// would unwind through Qt's event loop and take the whole runtime with it. So a
// value the block cannot use leaves the parameter where it was, and says so once
// rather than at the poll rate.
static std::function<void(double)> guarded_setter(std::function<void(double)> setter,
                                                  const std::string& block,
                                                  const std::string& param) {
    auto reported = std::make_shared<bool>(false);
    return [setter = std::move(setter), reported, block, param](double value) {
        std::string problem;
        if (!std::isfinite(value)) {
            problem = "not a finite number";
        } else {
            try {
                setter(value);
                return;
            } catch (const std::exception& e) {
                problem = std::to_string(value) + ": " + e.what();
            }
        }
        if (*reported)
            return;
        *reported = true;
        post_info_to_editor("warning: " + block + ": " + param +
                            " kept its last value, because the new one was not usable (" +
                            problem + ")");
    };
}

// ---- Function Probe ---------------------------------------------------------
// Natively a Python thread per probe, calling a method of the generated block
// object. Here a timer on the browser main thread, which is where a Range's
// setters already run -- so a setter sees one caller, whichever kind of variable
// moved it. Built in run_now(), started with the scheduler.

// Every poll runs on the main thread and may take a block's setlock, so the rate
// is a cost the page pays. Nothing on screen can show more than this anyway.
static constexpr double kMaxProbeRateHz = 60.0;

static void build_function_probe(
    const std::string& name,
    const nlohmann::json& params,
    std::function<void(double)> publish,
    double initial,
    const std::map<std::string, std::map<std::string, std::function<double()>>>& getters) {
    const auto text = [&params](const char* key) {
        auto item = params.find(key);
        return item != params.end() && item->is_string() ? item->get<std::string>()
                                                         : std::string();
    };
    const std::string target = text("block_id");
    const std::string function = text("function_name");
    const std::string where =
        "block '" + name + "' (variable_function_probe): ";
    auto block = getters.find(target);
    if (block == getters.end())
        throw std::runtime_error(where + "no block with the ID '" + target + "'");
    auto getter = block->second.find(function);
    if (getter == block->second.end())
        throw std::runtime_error(where + "'" + target +
                                 "' has no function '" + function +
                                 "' that returns a number");
    double rate = numeric_param(params, "poll_rate");
    if (rate <= 0.0)
        throw std::runtime_error(where + "poll_rate must be greater than zero");
    if (rate > kMaxProbeRateHz) {
        post_info_to_editor("note: " + name + " polls " +
                            std::to_string(static_cast<int>(kMaxProbeRateHz)) +
                            " times a second, the most the browser allows");
        rate = kMaxProbeRateHz;
    }
    auto timer = std::make_unique<QTimer>();
    timer->setInterval(static_cast<int>(
        std::min(1000.0 / rate, static_cast<double>(std::numeric_limits<int>::max()))));
    auto last = std::make_shared<double>(initial);
    QObject::connect(timer.get(), &QTimer::timeout,
                     [read = getter->second, publish = std::move(publish), last] {
        const double value = read();
        // An unchanged value is not republished, unlike a set_<var>() natively:
        // some setters redesign a filter whether or not anything moved.
        if (value == *last || !std::isfinite(value))
            return;
        *last = value;
        publish(value);
    });
    g_function_probes.push_back(std::move(timer));
}

static int usrp_device_count(const nlohmann::json& j);

static void run_now(const std::string& json_source) {
    try {
        auto j = nlohmann::json::parse(json_source);
        g_runtime_failed = false;
        // The probes hold the old blocks, and would go on polling them.
        g_function_probes.clear();
        // Tear the previous run down in scheduler -> flat graph -> top block
        // order. Unlike gr_shutdown_flowgraph() this one *does* join: it is
        // re-running the graph, so the old blocks have to be finished with their
        // buffers before the new ones take them.
        if (g_sched) { g_sched->stop(); g_sched->wait(); g_sched.reset(); }
        g_ffg.reset();
        g_tb.reset();
        // Which blocks the startup verdict has to hear from, decided here from
        // the graph rather than left for the blocks to announce -- see
        // g_hardware_pending. After the join above, so no old block can still
        // decrement the new run's count.
        g_hardware_pending.store(usrp_device_count(j));
        g_hardware_initializing.store(0);
        {
            std::lock_guard<std::mutex> lock(g_hardware_note_mutex);
            g_hardware_note = g_hardware_pending.load()
                                  ? "waiting for the hardware block's first work() call"
                                  : "";
        }
        // clear previous sink widgets, and the arrangement they were in
        g_widgets.clear();
        if (g_gui_area && g_gui_area->layout()) {
            QLayoutItem* item;
            while ((item = g_gui_area->layout()->takeAt(0)) != nullptr) {
                if (item->widget()) item->widget()->deleteLater();
                delete item;
            }
        }
        // The banner outlives the arrangement now that it sits outside it, so a
        // run that gets further than the last one has to put it away itself.
        if (g_error_banner) g_error_banner->hide();

        // Turn on GR's per-block performance counters (compiled in, off by
        // default). The scheduler reads this pref when it builds each block's
        // executor at start(), so it must be set before run() below.
        gr::prefs::singleton()->set_bool("PerfCounters", "on", true);

        g_tb = gr::make_top_block("wasm_runner");
        clear_runtime_objects();
        std::map<std::string, gr::basic_block_sptr> byname;
        std::map<std::string, VariableControl> variables;
        int nblocks = 0, nsinks = 0;

        // Reset the diagnostics snapshot for this run.
        g_stats.clear();
        g_scheduler_workers = 0;
        g_ref_item_rate = 0.0;

        // Pick the scheduler before anything is constructed: it decides how many
        // Web Workers this run needs, which runner.html has already guessed at
        // and the sizing further down corrects. The URL query wins over the
        // flowgraph's own Options value, so a headless harness can drive either
        // scheduler over an unmodified .grc.
        const std::string requested = !scheduler_override().empty()
            ? scheduler_override()
            : j.value("scheduler", std::string());
        g_plugin = &runner_sched::select(requested);
        if (!requested.empty() && !runner_sched::find(requested))
            post_info_to_editor("scheduler: no such scheduler \"" + requested +
                                "\"; using " + g_plugin->label);
        else if (g_plugin != &runner_sched::default_plugin())
            post_info_to_editor(std::string("scheduler: ") + g_plugin->label);

        // A scheduler that does not give each block a thread cannot survive a
        // block whose work() waits -- the one wait stalls every other block on
        // that thread. Warn rather than refuse: the graph may still be the one
        // the user wants to watch, and which of these actually blocks depends on
        // whether the browser granted the device.
        const auto ids_matching = [&j](bool (*matches)(const std::string&)) {
            std::string names;
            std::set<std::string> hits;
            if (j.contains("blocks"))
                for (const auto& blk : j.at("blocks")) {
                    const std::string id = blk.value("id", std::string());
                    if (matches(id)) hits.insert(id);
                }
            for (const auto& id : hits) names += (names.empty() ? "" : ", ") + id;
            return names;
        };
        if (g_plugin->thread_estimate(2) < 2) {
            const std::string waiting = ids_matching(&runner_sched::blocks_in_work);
            if (!waiting.empty())
                // Advisory, not a failure: post_error_to_editor() would flip the
                // editor's Run button to "Flowgraph failed" for a graph that is
                // running. The info channel also reaches console.log, so a
                // direct runner page and the smoke suite can see it too.
                post_info_to_editor(std::string("scheduler warning: ") + g_plugin->label +
                    " shares one thread across every block, but " + waiting +
                    " waits inside work() -- the whole flowgraph stalls while it does");
        }
        if (g_plugin->deterministic) {
            apply_rounds_override();
            post_info_to_editor("scheduler: deterministic run is " +
                std::to_string(runner_sched::deterministic_rounds()) +
                " rounds of at most 4096 items per block, then the graph stops");
            // The guarantee is "the same flowgraph gives the same run", and
            // these are the blocks that make that false: a throttle produces
            // whatever the wall clock allowed, and anything on the blocking list
            // waits on something outside the graph entirely.
            const std::string timed = ids_matching(&runner_sched::wall_clock_block);
            if (!timed.empty())
                post_info_to_editor("scheduler warning: " + timed +
                    " paces itself by the wall clock, so this run is not reproducible "
                    "-- remove it to compare two runs");
        }

        // Construct controls first so references such as frequency="freq" can
        // be resolved regardless of where the control appears in the graph JSON.
        for (const auto& blk : j.at("blocks")) {
            const std::string id = blk.at("id").get<std::string>();
            if (!is_variable_control(id))
                continue;
            const std::string name = blk.at("name").get<std::string>();
            nlohmann::json params = blk.value("params", nlohmann::json::object());
            params["__name"] = name;
            BuiltBlock built = block_registry().at(id)(params);
            variables.emplace(name, VariableControl{ built.variable_value, std::move(built) });
        }

        // What each live variable holds now, for the expressions over them.
        // Subscribed here, ahead of any parameter, so an expression reading two
        // variables never sees the one that just moved at its old value.
        auto live_values = std::make_shared<std::map<std::string, double>>();
        for (const auto& [name, control] : variables) {
            (*live_values)[name] = control.value;
            if (control.built.subscribe)
                control.built.subscribe([live_values, name = name](double value) {
                    (*live_values)[name] = value;
                });
        }
        // Every block's pollable methods, for the Function Probes below.
        std::map<std::string, std::map<std::string, std::function<double()>>> getters;

        // Typed GRC variables such as constellation objects are not scheduler
        // blocks, but downstream hierarchy factories need their C++ objects.
        // Construct all of them first so references work regardless of file order.
        for (const auto& blk : j.at("blocks")) {
            const std::string id = blk.at("id").get<std::string>();
            if (!is_runtime_object(id))
                continue;
            const std::string name = blk.at("name").get<std::string>();
            nlohmann::json params =
                blk.value("params", nlohmann::json::object());
            params["__name"] = name;
            block_registry().at(id)(params);
        }

        for (const auto& blk : j.at("blocks")) {
            std::string id = blk.at("id").get<std::string>();
            std::string name = blk.at("name").get<std::string>();
            if (is_runtime_object(id)) {
                ++nblocks;
                continue;
            }
            auto it = block_registry().find(id);
            if (it == block_registry().end())
                throw std::runtime_error("unknown block id: " + id);
            nlohmann::json source_params =
                blk.value("params", nlohmann::json::object());
            nlohmann::json params;
            try {
                params = resolve_variables(source_params, variables);
            } catch (const std::exception& e) {
                throw std::runtime_error("block '" + name + "' (" + id + "): " + e.what());
            }
            params["__name"] = name;
            BuiltBlock bb;
            if (is_variable_control(id)) {
                bb = variables.at(name).built;
            } else {
                try {
                    bb = it->second(params);
                } catch (const std::exception& e) {
                    // A factory throws over one parameter of one block, and the
                    // bare message says which parameter at best -- a json
                    // type_error names neither. Whoever reads this line is
                    // looking at a canvas and needs to know where to click.
                    throw std::runtime_error("block '" + name + "' (" + id +
                                             "): " + e.what());
                }
            }
            getters[name] = bb.numeric_getters;
            apply_output_buffer_limits(bb.block, params);
            if (bb.block)
                byname[name] = bb.block;
            ++nblocks;
            // Collected rather than placed: where a widget goes is decided once,
            // below, by the flowgraph's GUI Layout block.
            if (bb.widget) {
                bb.widget->installEventFilter(geometry_watcher());
                g_widgets.push_back({ name, id, bb.widget });
                ++nsinks;
            }

            // Bind parameters whose expression is exactly a Range variable ID.
            // GRC's common `frequency: freq` form now updates the live block.
            for (const auto& source_param : source_params.items()) {
                if (!source_param.value().is_string())
                    continue;
                const std::string variable_name =
                    source_param.value().get<std::string>();
                // Or an expression over several, which the editor compiled: rerun
                // it whenever any of them moves. Only ever written for a
                // parameter that has a setter (see compileLive() in the editor).
                if (live_expr::is_program(variable_name)) {
                    auto setter = bb.numeric_setters.find(source_param.key());
                    if (setter == bb.numeric_setters.end())
                        continue;
                    auto program = std::make_shared<live_expr::Program>(variable_name);
                    auto apply = guarded_setter(setter->second, name, source_param.key());
                    for (const std::string& used : program->names()) {
                        auto control = variables.find(used);
                        if (control == variables.end() || !control->second.built.subscribe)
                            continue;
                        control->second.built.subscribe([program, live_values, apply](double) {
                            apply(program->evaluate(*live_values).value_or(std::nan("")));
                        });
                    }
                    if (is_variable_control(id) && params[source_param.key()].is_number())
                        apply(params[source_param.key()].get<double>());
                    continue;
                }
                auto variable = variables.find(variable_name);
                if (variable == variables.end())
                    continue;
                // The other direction: a block that *drives* the control its
                // parameter names (Message Pair to Var) gets the control's
                // set_value. A control that cannot be set is left unbound,
                // and the block says so when a message arrives.
                auto driver = bb.variable_drivers.find(source_param.key());
                if (driver != bb.variable_drivers.end() &&
                    variable->second.built.set_value)
                    driver->second(variable->second.built.set_value);
                auto setter = bb.numeric_setters.find(source_param.key());
                if (setter == bb.numeric_setters.end())
                    continue;
                // A control that publishes nothing (Msg Push Button, whose value
                // is only ever the message's) has no subscriber list to join.
                if (variable->second.built.subscribe)
                    variable->second.built.subscribe(
                        guarded_setter(setter->second, name, source_param.key()));
                // The controls are built before this loop, from *unresolved*
                // parameters, because that is the only order in which each one's
                // value is available to the others. So one referencing another
                // starts out showing the reference rather than the value: a QT
                // GUI Label reading `freq` says "freq" until the Range moves.
                // Push the resolved value through the same setter to settle it.
                if (is_variable_control(id) && params[source_param.key()].is_number())
                    setter->second(params[source_param.key()].get<double>());
            }

            // Record a stats entry for any block that is a gr::block (all our
            // registry blocks are). has_in/has_out are filled from connections,
            // and the reference point is chosen from these once they are.
            if (auto b = std::dynamic_pointer_cast<gr::block>(bb.block)) {
                StatBlock entry{ name, id, b };
                entry.is_widget = bb.widget != nullptr;
                entry.item_rate = declared_item_rate(params);
                g_stats.push_back(std::move(entry));
            }
        }

        // Every block exists now, so a probe can find the one it names.
        for (const auto& blk : j.at("blocks")) {
            if (blk.at("id").get<std::string>() != "variable_function_probe")
                continue;
            const std::string name = blk.at("name").get<std::string>();
            const VariableControl& variable = variables.at(name);
            build_function_probe(name, blk.value("params", nlohmann::json::object()),
                                 variable.built.publish, variable.value, getters);
        }

        // Every widget exists now, so the window can be arranged. Done before
        // the graph is connected and started so the first frame a sink paints
        // lands where it belongs rather than being moved out from under itself.
        apply_gui_layout();
        publish_gui_layout(true);

        for (const auto& c : j.at("connections")) {
            std::string src = c[0].get<std::string>(), dst = c[2].get<std::string>();
            const bool message = c.size() > 4 && c[4].get<std::string>() == "message";
            if (message) {
                g_tb->msg_connect(byname.at(src),
                                  c[1].get<std::string>(),
                                  byname.at(dst),
                                  c[3].get<std::string>());
            } else {
                g_tb->connect(
                    byname.at(src), c[1].get<int>(), byname.at(dst), c[3].get<int>());
            }
            for (auto& sb : g_stats) {
                if (!message && sb.name == src) sb.has_out = true;
                if (!message && sb.name == dst) sb.has_in = true;
            }
        }

        // Reference point for the realtime factor: a GUI sink if present, else a
        // throttle, else whichever block declares the highest rate. Chosen here
        // rather than in the block loop because it needs has_in/has_out, which
        // only the connections above can fill.
        //
        // Three requirements, each of which used to be missing and each of which
        // made a healthy graph report as broken:
        //
        //   * the candidate must carry a stream port. A QT GUI *control* grows a
        //     widget and a gr::block just as a sink does (Toggle Switch, Msg
        //     Push Button, Edit Box, ...), but has no item counter at all, so
        //     picking one pinned the factor at 0.00x. Which one got picked came
        //     down to block *name* ordering, so renaming a text box could break
        //     the gauge.
        //   * the candidate must declare a rate of its own. The denominator is
        //     read from the block the numerator is measured at, so a graph that
        //     decimates 960k down to 48k no longer reads as 0.05x realtime.
        //   * ties are broken by the highest declared rate rather than by
        //     whichever block happened to be last in the file.
        const StatBlock* ref = nullptr;
        auto consider = [&ref](const StatBlock& sb) {
            if (!ref || sb.item_rate > ref->item_rate) ref = &sb;
        };
        auto eligible = [](const StatBlock& sb) {
            return sb.item_rate > 0.0 && (sb.has_in || sb.has_out);
        };
        for (const auto& sb : g_stats)
            if (eligible(sb) && sb.is_widget) consider(sb);
        if (!ref)
            for (const auto& sb : g_stats)
                if (eligible(sb) && sb.id.find("throttle") != std::string::npos)
                    consider(sb);
        if (!ref)
            for (const auto& sb : g_stats)
                if (eligible(sb)) consider(sb);
        g_ref_item_rate = ref ? ref->item_rate : 0.0;
        const std::string ref_name = ref ? ref->name : std::string();
        for (auto& sb : g_stats) sb.is_ref = (!ref_name.empty() && sb.name == ref_name);
        // This is exactly the list a scheduler builds its threads from. Unlike
        // the URL-time estimate it recursively expands every instantiated
        // hierarchy with its actual parameters. Note this is a throwaway
        // flatten() purely to count: start_prepared_flowgraph() does the real
        // one, because merge_connections is not involved and flattening twice
        // is cheap next to allocating a worker.
        auto flat = g_tb->flatten();
        const int flat_blocks = static_cast<int>(flat->calc_used_blocks().size());
        // How many threads *this* scheduler will make of that. TPB answers with
        // the block count; the single-threaded one answers 1.
        const int scheduler_workers = g_plugin->thread_estimate(flat_blocks);
        g_scheduler_workers = scheduler_workers;
        // Give diagnostics a sane timestamp while an upgraded tier is loading;
        // start_prepared_flowgraph resets it when sample processing begins.
        g_run_start = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_radio_stats_mutex);
            g_radio_stats.clear();
        }
        // +1 for the detached sched->wait(); plus UHD's own threads, which belong
        // to no block and exist whichever scheduler is running.
        const int required_workers =
            scheduler_workers + 1 + g_usrp_aux_threads;
        const int exact_tier = worker_tier_for(required_workers);
        const int selected_tier = EM_ASM_INT({ return globalThis.__grPoolTier || 16; });
        const int target_tier = std::max(selected_tier, exact_tier);
        const int allocated_workers = EM_ASM_INT({
            return PThread.unusedWorkers.length + PThread.runningWorkers.length;
        });
        const int missing_workers = std::max(0, target_tier - allocated_workers);

        std::string count_msg = "workers: calc_used_blocks() = " +
            std::to_string(flat_blocks) + "; ";
        // Only worth saying when the scheduler does not give each block a thread.
        if (scheduler_workers != flat_blocks)
            count_msg += std::to_string(scheduler_workers) + " scheduler thread" +
                (scheduler_workers == 1 ? "" : "s") + "; ";
        count_msg +=
            std::to_string(required_workers) + " required including flowgraph runner; tier " +
            std::to_string(selected_tier);
        if (target_tier != selected_tier)
            count_msg += " -> " + std::to_string(target_tier);
        post_info_to_editor(count_msg);

        g_pending_success_message = "blocks=" + std::to_string(nblocks) +
            " sinks=" + std::to_string(nsinks);
        const unsigned int generation = ++g_run_generation;
        if (missing_workers > 0) {
            post_info_to_editor("workers: preloading " +
                std::to_string(missing_workers) + " missing worker" +
                (missing_workers == 1 ? "" : "s") + " before scheduler start");
            preload_workers_then_start(target_tier, generation);
        } else {
            EM_ASM({ globalThis.__grPoolTier = $0; }, target_tier);
            start_prepared_flowgraph(generation);
        }
    } catch (const std::exception& e) {
        report(false, std::string("exception: ") + e.what());
    }
}

// ---- on-demand category loading -------------------------------------------
// A flowgraph may reference blocks whose C++ lives in a category side module
// (digital/dtv/network/pdu/vocoder). Those modules are fetched over the network
// and dlopen'd the first time they're needed; their file-scope registrars then
// populate the block registry (see registry.cpp wasm_registry_add). Loading is
// asynchronous, so gr_run_json kicks off a load chain that ends by calling
// run_now() once every required module is present.
static std::set<std::string> g_loaded_modules;

// Tell the editor (parent frame) about a category's load state so it can color
// the palette. Also stashed on window for same-page inspection/tests.
static void notify_module(const std::string& module, const char* state) {
    // NOTE: EM_ASM splits its macro arguments on commas that are not inside
    // parentheses, so the JS body must avoid bare commas (no `{a:1, b:2}` object
    // literals, no `var a, b`). Build the message object field by field instead.
    EM_ASM({
        try {
            var name = UTF8ToString($0);
            var st = UTF8ToString($1);
            window.__grModules = window.__grModules || {};
            window.__grModules[name] = st;
            if (window.parent && window.parent !== window) {
                var m = {};
                m.type = 'gr-module';
                m.module = name;
                m.state = st;
                window.__grPostToEditor(m);
            }
        } catch (e) {}
    }, module.c_str(), state);
}

// Deferred modules a flowgraph needs, dependencies first (topological order).
// Threads UHD and libusb create outside GNU Radio's scheduler, which the block
// count therefore cannot predict: one libusb event-handling task and one WebUSB
// thread (both shared -- libusb's session is a global singleton, and its
// Emscripten backend pins every device to a single thread of its own), plus one
// asynchronous-message task per open B2xx. A `fake` device opens none of them,
// and is excluded here because unlike the URL-time estimate in runner.html this
// one can see the parameter.
//
// The device count is also what seeds g_hardware_pending: each of these blocks
// calls gr_hardware_init_end() exactly once, from its first work() call.
static int usrp_device_count(const nlohmann::json& j) {
    int devices = 0;
    for (const auto& blk : j.at("blocks")) {
        if (blk.at("id").get<std::string>() != "wasm_usrp_b2xx_source")
            continue;
        std::string device;
        if (blk.contains("params")) {
            auto it = blk.at("params").find("device");
            if (it != blk.at("params").end() && it->is_string())
                device = it->get<std::string>();
        }
        if (device == "fake" || device.rfind("fake:", 0) == 0)
            continue;
        ++devices;
    }
    return devices;
}
static int usrp_aux_threads(const nlohmann::json& j) {
    const int devices = usrp_device_count(j);
    return devices ? devices + 2 : 0;
}

static std::vector<std::string> modules_needed(const nlohmann::json& j) {
    std::set<std::string> need;
    const auto& map = block_module_map();
    for (const auto& blk : j.at("blocks")) {
        auto it = map.find(blk.at("id").get<std::string>());
        if (it != map.end())
            need.insert(it->second);
    }
    std::vector<std::string> order;
    std::set<std::string> seen;
    std::function<void(const std::string&)> visit = [&](const std::string& m) {
        if (!seen.insert(m).second)
            return;
        auto d = module_deps().find(m);
        if (d != module_deps().end())
            for (const auto& dep : d->second)
                visit(dep);
        order.push_back(m);
    };
    for (const auto& m : need)
        visit(m);
    return order;
}

struct LoadCtx {
    std::vector<std::string> mods;
    std::size_t idx;
    std::string fgs;
};

static void load_next(LoadCtx* ctx);

// Where a fetched side module is parked for dlopen. It has to be a path in
// Emscripten's own filesystem rather than a URL -- see load_next().
static const char* const kSideModuleDir = "/side-modules";

static std::string side_module_path(const std::string& module) {
    return std::string(kSideModuleDir) + "/" + module + ".wasm";
}

static void on_module_loaded(void* user, void* /*handle*/) {
    auto* ctx = static_cast<LoadCtx*>(user);
    const std::string& m = ctx->mods[ctx->idx];
    g_loaded_modules.insert(m);
    notify_module(m, "loaded");
    // dlopen kept its own copy of these bytes (struct dso::file_data, which is
    // what a thread catching up later instantiates from), so the staged file
    // has done its job.
    ::unlink(side_module_path(m).c_str());
    ++ctx->idx;
    load_next(ctx);
}

static void on_module_error(void* user) {
    auto* ctx = static_cast<LoadCtx*>(user);
    const std::string module = ctx->mods[ctx->idx];
    delete ctx;
    ::unlink(side_module_path(module).c_str());
    const char* err = dlerror();
    notify_module(module, "error");
    report(false, "failed to load category module: " + module + ".wasm" +
                      (err ? std::string(" — ") + err : std::string()));
}

// The fetch that now precedes every dlopen. This error path is the network's;
// on_module_error above is the dynamic linker's.
static void on_module_fetch_error(void* user) {
    auto* ctx = static_cast<LoadCtx*>(user);
    const std::string module = ctx->mods[ctx->idx];
    delete ctx;
    notify_module(module, "error");
    report(false, "failed to fetch category module: " + module + ".wasm");
}

static void on_module_fetched(void* user, void* data, int size) {
    auto* ctx = static_cast<LoadCtx*>(user);
    const std::string& m = ctx->mods[ctx->idx];
    const std::string path = side_module_path(m);

    ::mkdir(kSideModuleDir, 0777);  // fails harmlessly after the first module
    bool staged = false;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        staged = size > 0 && std::fwrite(data, 1, static_cast<std::size_t>(size), f) ==
                                 static_cast<std::size_t>(size);
        if (std::fclose(f) != 0)
            staged = false;
    }
    if (!staged) {
        const std::string module = m;
        delete ctx;
        ::unlink(path.c_str());
        notify_module(module, "error");
        report(false, "could not stage category module: " + module + ".wasm");
        return;
    }
    emscripten_dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL, ctx,
                      on_module_loaded, on_module_error);
}

// ---- the JavaScript Block's source fetch ------------------------------------
// A JS block's factory reads its descriptor synchronously by evaluating the
// source, so unlike the Python Block there is nothing to instantiate ahead of
// time and nothing to await -- but a *repo* JS block's source is a file, and a
// constructor cannot fetch one. So the whole flowgraph waits once, here, for a
// few kilobytes of text.
//
// The one rule, which is also what makes a shared link work before a pull
// request merges: use the inline source when a block instance carries one,
// otherwise fetch by id.
static std::string g_js_pending_flowgraph;

static nlohmann::json js_sources_needed(const nlohmann::json& lowered) {
    std::set<std::string> wanted;
    for (const auto& b : lowered["blocks"]) {
        const std::string id = b.value("id", std::string());
        const auto entry = block_js_map().find(id);
        if (entry == block_js_map().end()) continue;
        const auto params = b.value("params", nlohmann::json::object());
        if (!params.value("_js_source", std::string()).empty()) continue;
        if (!params.value("_source_code", std::string()).empty()) continue;
        wanted.insert(id);
    }
    nlohmann::json request = nlohmann::json::array();
    for (const auto& id : wanted)
        request.push_back({ { "id", id }, { "file", block_js_map().at(id) } });
    return request;
}

static void prepare_python_then_run(const std::string& fgs);

static void fetch_uhd_images_then_prepare(const std::string& fgs);

static void fetch_js_sources_then_prepare(const std::string& fgs) {
    nlohmann::json request;
    try {
        request = js_sources_needed(nlohmann::json::parse(fgs));
    } catch (const std::exception& e) {
        report(false, std::string("JS Block error: ") + e.what());
        return;
    }
    if (request.empty()) {
        fetch_uhd_images_then_prepare(fgs);
        return;
    }
    g_js_pending_flowgraph = fgs;
    const std::string text = request.dump();
    // Same bridge shape as the Pyodide prepare step below: runner.html holds the
    // fetching, an EM_ASM body is the only thing that can see the module's
    // exports. NOTE the EM_ASM comma caveat -- the bridge is built field by field.
    EM_ASM({
        var bridge = {};
        bridge.finish = function(ok, payload) {
            var pointer = payload ? stringToNewUTF8(payload) : 0;
            _gr_finish_js_sources(ok ? 1 : 0, pointer);
            if (pointer) _free(pointer);
        };
        window.__grJsBridge = bridge;
        window.__grLoadJsBlockSources(UTF8ToString($0));
    }, text.c_str());
}

// Called back from runner.html with {block id: source} once every repo JS block
// the flowgraph uses has been fetched (or with the reason it could not be).
extern "C" EMSCRIPTEN_KEEPALIVE void gr_finish_js_sources(int ok, const char* payload) {
    const std::string fgs = std::move(g_js_pending_flowgraph);
    g_js_pending_flowgraph.clear();
    if (!ok) {
        report(false, payload && *payload ? payload
                                          : "JS Block: its source could not be fetched");
        return;
    }
    try {
        const auto sources = nlohmann::json::parse(payload ? payload : "{}");
        for (const auto& item : sources.items())
            set_js_block_source(item.key(), item.value().get<std::string>());
    } catch (const std::exception& e) {
        report(false, std::string("JS Block: unreadable source payload: ") + e.what());
        return;
    }
    fetch_uhd_images_then_prepare(fgs);
}

// ---- the USRP B2xx image prepare step --------------------------------------
// UHD loads FX3 firmware and an FPGA bitstream from disk while opening a device,
// and in a browser "disk" is MEMFS. The files are served from this origin (see
// scripts/assemble-site.mjs) rather than a bucket, so there is no CORS to get
// wrong and nothing to keep in sync with the UHD pin but the build itself.
//
// Every image is fetched, not just the one the board needs: which board it is
// comes from its EEPROM, which UHD reads only once it has opened the device --
// long after this step has to finish. That is ~14 MB, once, and only for a
// flowgraph with a real device; a `fake` one fetches nothing. It is also small
// next to what follows, since pushing the bitstream over USB takes minutes.
static const char* const kUhdImageFiles[] = {
    "usrp_b200_fw.hex",
    "usrp_b200_fpga.bin",
    "usrp_b210_fpga.bin",
    "usrp_b200mini_fpga.bin",
    "usrp_b205mini_fpga.bin",
};

static std::string g_uhd_pending_flowgraph;

static bool needs_uhd_images(const nlohmann::json& j) {
    return usrp_aux_threads(j) > 0;  // non-fake B2xx blocks, counted once already
}

static void fetch_uhd_images_then_prepare(const std::string& fgs) {
    bool needed = false;
    try {
        needed = needs_uhd_images(nlohmann::json::parse(fgs));
    } catch (...) {
        needed = false;
    }
    if (!needed) {
        prepare_python_then_run(fgs);
        return;
    }
    nlohmann::json names = nlohmann::json::array();
    for (const char* name : kUhdImageFiles)
        names.push_back(name);
    g_uhd_pending_flowgraph = fgs;
    const std::string text = names.dump();
    // Same bridge shape as the JS-source and Pyodide steps: runner.html does the
    // fetching, and an EM_ASM body is the only thing that can see the exports.
    EM_ASM({
        var bridge = {};
        bridge.finish = function(ok, message) {
            var pointer = message ? stringToNewUTF8(message) : 0;
            _gr_finish_uhd_images(ok ? 1 : 0, pointer);
            if (pointer) _free(pointer);
        };
        window.__grUhdImagesBridge = bridge;
        window.__grLoadUhdImages(UTF8ToString($0));
    }, text.c_str());
}

extern "C" EMSCRIPTEN_KEEPALIVE void gr_finish_uhd_images(int ok, const char* message) {
    const std::string fgs = std::move(g_uhd_pending_flowgraph);
    g_uhd_pending_flowgraph.clear();
    if (!ok) {
        report(false, message && *message
                          ? message
                          : "USRP B2xx: the firmware and FPGA images could not be fetched");
        return;
    }
    prepare_python_then_run(fgs);
}

// ---- the Embedded Python Block's prepare step ------------------------------
// A Python Block's io signature, history and output multiple come from its own
// Python object -- and are needed *before* the C++ block is constructed, because
// GR sizes buffers at construction. The block's constructor cannot go and ask:
// it runs here on the browser main thread, which may not block.
//
// So the whole flowgraph waits once instead. Every Python Block is instantiated
// in the Pyodide worker before any C++ block is built, which also means the
// Python runtime's download and startup happen with the console pane visible and
// a failure is reported against the block that caused it.
static std::string g_python_pending_flowgraph;

// {scope: {variable: value}, blocks: [{name, source, params}]}, or no blocks at
// all when the flowgraph has none -- which is the overwhelmingly common case, and
// the one where nothing is fetched and nothing waits.
static nlohmann::json python_prepare_request(const nlohmann::json& lowered) {
    nlohmann::json blocks = nlohmann::json::array();
    for (const auto& b : lowered["blocks"]) {
        if (b.value("id", std::string()) != "epy_block") continue;
        const auto& params = b["params"];
        nlohmann::json values = nlohmann::json::object();
        for (const auto& item : params.items())
            if (item.key() != "_source_code" && item.key() != "_io_cache") {
                values[item.key()] = item.value();
                // An expression over live controls: Python gets the number it
                // starts at, and the callback follows it from there.
                if (!item.value().is_string() ||
                    !live_expr::is_program(item.value().get<std::string>()))
                    continue;
                const auto scope = lowered.value("variables", nlohmann::json::object());
                std::map<std::string, double> starting;
                for (const auto& variable : scope.items())
                    if (variable.value().is_number())
                        starting[variable.key()] = variable.value().get<double>();
                if (const auto value =
                        live_expr::Program(item.value().get<std::string>())
                            .evaluate(starting))
                    values[item.key()] = *value;
            }
        nlohmann::json entry = nlohmann::json::object();
        entry["name"] = b.value("name", std::string());
        entry["source"] = params.value("_source_code", std::string());
        entry["params"] = std::move(values);
        blocks.push_back(std::move(entry));
    }
    nlohmann::json request = nlohmann::json::object();
    request["blocks"] = std::move(blocks);
    request["scope"] = lowered.value("variables", nlohmann::json::object());
    return request;
}

static void prepare_python_then_run(const std::string& fgs) {
    nlohmann::json request;
    try {
        request = python_prepare_request(nlohmann::json::parse(fgs));
    } catch (const std::exception& e) {
        report(false, std::string("Python Block error: ") + e.what());
        return;
    }
    if (request["blocks"].empty()) {
        run_now(fgs);
        return;
    }
    g_python_pending_flowgraph = fgs;
    const std::string text = request.dump();
    // The glue itself lives in runner.html, which is a far better place for 90
    // lines of worker plumbing than an EM_ASM string. But runner.html's scope
    // cannot see the module's exports or its memory -- only an EM_ASM body runs
    // inside the module scope -- so hand it both here, as a bridge object.
    //
    // NOTE the EM_ASM comma caveat (see notify_module above): arguments are split
    // on commas outside parentheses, so the bridge is built field by field rather
    // than as an object literal.
    EM_ASM({
        var bridge = {};
        bridge.memory = wasmMemory;
        bridge.finish = function(ok, message) {
            var pointer = message ? stringToNewUTF8(message) : 0;
            _gr_finish_pyodide_prepare(ok ? 1 : 0, pointer);
            if (pointer) _free(pointer);
        };
        window.__grPyodideBridge = bridge;
        window.__grPyodidePrepare(UTF8ToString($0));
    }, text.c_str());
}

// Called back from runner.html once the worker has instantiated every Python
// Block (or failed to). Mirrors gr_finish_worker_preload above.
extern "C" EMSCRIPTEN_KEEPALIVE void gr_finish_pyodide_prepare(int ok, const char* message) {
    const std::string fgs = std::move(g_python_pending_flowgraph);
    g_python_pending_flowgraph.clear();
    if (!ok) {
        report(false, std::string("Python Block: ") +
                          (message && *message ? message : "the Python runtime failed to start"));
        return;
    }
    run_now(fgs);
}

static void load_next(LoadCtx* ctx) {
    while (ctx->idx < ctx->mods.size() && g_loaded_modules.count(ctx->mods[ctx->idx]))
        ++ctx->idx;  // already fetched in a previous run
    if (ctx->idx >= ctx->mods.size()) {
        const std::string fgs = std::move(ctx->fgs);
        delete ctx;
        fetch_js_sources_then_prepare(fgs);   // ... then the Python prepare step
        return;
    }
    const std::string& m = ctx->mods[ctx->idx];
    notify_module(m, "loading");
    // Fetch the module into Emscripten's filesystem *first*, then dlopen that
    // path rather than the URL -- because of what the other threads do next.
    //
    // dlopen loads the module into the calling thread only. Every other pthread
    // catches up on its own (_emscripten_dlsync_self), and where it gets the
    // bytes from depends entirely on how this call named them:
    //
    //   * a URL, which this used to pass, is nowhere in memory, so each
    //     catching-up worker re-fetches it with a *synchronous* XMLHttpRequest.
    //     Chromium services those off the main thread and they finish in
    //     milliseconds. Firefox runs a worker's synchronous XHR through the
    //     browser main thread, which at that moment is inside this dlopen -- so
    //     the fetches never complete, every scheduler thread stays stuck in one,
    //     and the tab hangs on a blank runner. That made every flowgraph using a
    //     deferred category unrunnable in Firefox, gr-paint's among them.
    //   * a file, which this passes now, is read into linear memory by
    //     load_library_start() and hung off the DSO handle, and a catching-up
    //     worker instantiates from those bytes. No thread touches the network.
    //
    // The fetch here is the ordinary asynchronous one, and the staged file is
    // unlinked again as soon as dlopen has taken its copy.
    const std::string url = m + ".wasm";  // served next to runner.html
    emscripten_async_wget_data(url.c_str(), ctx, on_module_fetched,
                               on_module_fetch_error);
}


extern "C" EMSCRIPTEN_KEEPALIVE
int gr_run_json(const char* grc_text) {
    try {
        nlohmann::json lowered = grc_lower::lower(grc_yaml::parse(grc_text));
        g_usrp_aux_threads = usrp_aux_threads(lowered);
        auto* ctx = new LoadCtx{ modules_needed(lowered), 0, lowered.dump() };
        load_next(ctx);  // fetch missing category modules, then run_now()
        return 0;
    } catch (const std::exception& e) {
        report(false, std::string("flowgraph error: ") + e.what());
        return 1;
    } catch (...) {
        report(false, "flowgraph error: unrecognized exception");
        return 1;
    }
}

// Build the diagnostics snapshot the panel renders. Reads GR's per-block
// performance counters plus cumulative item counts; the JS panel derives
// throughput, realtime factor, CPU share and the bottleneck from successive
// snapshots. Published to the page via a main-thread QTimer (see below) rather
// than a JS->C++ call, because Qt overrides Emscripten's exported runtime
// methods (ccall/cwrap are not reliably available on this build).
static std::string build_stats_json() {
    nlohmann::json out;
    out["uptime_s"] = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - g_run_start).count();
    // The realtime factor is items/s at the block flagged "ref" divided by
    // this. Both consumers (diag.js, the editor's run report) do that one
    // division and nothing else; everything that makes the two comparable --
    // decimation, vector length, a throttle's parameter name -- is settled
    // above, at the one place that knows the reference block's parameters.
    out["ref_item_rate"] = g_ref_item_rate;
    // Host metrics gathered here (not from JS): Qt's WASM build drops most of
    // Emscripten's Module runtime symbols, and touching a non-exported one
    // (Module.PThread, Module.HEAP8, ...) aborts the whole runtime.
    out["wasm_heap"] = (double)emscripten_get_heap_size();
    out["dsp_threads"] = g_scheduler_workers;
    // UHD's libusb event and asynchronous-message tasks. Reported separately: they
    // occupy workers but run no block, so folding them into dsp_threads would
    // misreport the scheduler's width.
    if (g_usrp_aux_threads)
        out["radio_aux_threads"] = g_usrp_aux_threads;
    // A radio block's own counters, shaped like a __grUsbStats entry so a reader
    // needs one code path for both. Absent until a block publishes.
    {
        std::lock_guard<std::mutex> lock(g_radio_stats_mutex);
        if (!g_radio_stats.empty()) {
            try {
                out["radio"] = nlohmann::json::parse(g_radio_stats);
            } catch (...) {
                // A malformed publish must not cost the whole snapshot.
            }
        }
    }
    // runner.html selects this before Emscripten initializes its worker pool.
    // Read the same value here so diagnostics report the active tier rather
    // than duplicating a build-time constant that can drift from the runtime.
    out["pool"] = EM_ASM_INT({
        return (typeof globalThis.__grPoolTier === 'number')
            ? globalThis.__grPoolTier : 16;
    });

    auto vmax = [](const std::vector<float>& v) {
        return v.empty() ? 0.0f : *std::max_element(v.begin(), v.end());
    };

    nlohmann::json arr = nlohmann::json::array();
    for (auto& sb : g_stats) {
        nlohmann::json b;
        b["name"] = sb.name;
        b["id"] = sb.id;
        b["ref"] = sb.is_ref;
        // Message-only blocks (no stream port on either side: PDU croppers, CRC
        // checkers, framers) have no item counter at all, so "items" below stays
        // 0 for them however well they are working. Flag them so consumers can
        // tell "moved nothing" apart from "has nothing to count".
        b["msg_only"] = !sb.has_out && !sb.has_in;
        // Cumulative item count at a representative port; JS differentiates it
        // over the poll interval to get items/s (true flow, indep. of counters).
        uint64_t items = 0;
        if (sb.has_out)      items = sb.blk->nitems_written(0);
        else if (sb.has_in)  items = sb.blk->nitems_read(0);
        b["items"] = items;
        // Per-block performance counters.
        b["work_us"] = sb.blk->pc_work_time_avg() / 1000.0;      // ns -> us
        b["work_total_s"] = sb.blk->pc_work_time_total() / 1e9;  // ns -> s
        b["in_full"] = vmax(sb.blk->pc_input_buffers_full());    // 0..1
        b["out_full"] = vmax(sb.blk->pc_output_buffers_full());  // 0..1
        if (auto js = std::dynamic_pointer_cast<grworld::JsBlockWasm>(sb.blk)) {
            b["javascript"] = {
                { "work_calls", js->work_calls() },
                { "last_requested", js->last_requested() },
                { "last_produced", js->last_produced() },
                { "last_consumed", js->last_consumed() },
                { "zero_progress_calls", js->zero_progress_calls() },
                { "msgs_in", js->messages_in() },
                { "msgs_out", js->messages_out() },
                { "tags_out", js->tags_out() },
            };
        }
        // Probe Signal is deliberately observable in the diagnostics snapshot.
        // Besides being useful in the debug panel, this lets browser tests verify
        // sample values after they have passed through the WASM scheduler.
        if (sb.id == "blocks_probe_signal_x") {
            if (auto probe =
                    std::dynamic_pointer_cast<gr::blocks::probe_signal_b>(sb.blk))
                b["value"] = static_cast<unsigned int>(probe->level());
            else if (auto probe =
                         std::dynamic_pointer_cast<gr::blocks::probe_signal_s>(sb.blk))
                b["value"] = probe->level();
            else if (auto probe =
                         std::dynamic_pointer_cast<gr::blocks::probe_signal_i>(sb.blk))
                b["value"] = probe->level();
            else if (auto probe =
                         std::dynamic_pointer_cast<gr::blocks::probe_signal_f>(sb.blk))
                b["value"] = probe->level();
            else if (auto probe =
                         std::dynamic_pointer_cast<gr::blocks::probe_signal_c>(sb.blk)) {
                const gr_complex value = probe->level();
                b["value"] = { value.real(), value.imag() };
            }
        }
        arr.push_back(b);
    }
    out["blocks"] = arr;
    return out.dump();
}

// Publish the snapshot onto window.__grstats for the diagnostics panel. Runs on
// the Qt main thread (QTimer), so reading counters + touching the DOM is safe.
static void publish_stats() {
    std::string s = build_stats_json();
    EM_ASM({ if (typeof window !== 'undefined') window.__grstats = UTF8ToString($0); }, s.c_str());
}

// A self-contained demo flowgraph (.grc) used when no flowgraph is supplied via
// the URL hash, so the runner still shows the signal+noise scope on its own.
static const char* kEmbeddedFlowgraph = R"GRC(options:
    parameters:
        generate_options: qt_gui
        id: embedded_demo
    states:
        coordinate: [10, 10]
        rotation: 0
        state: enabled
blocks:
-   name: src
    id: analog_sig_source_x
    parameters:
        type: complex
        samp_rate: '32000'
        waveform: analog.GR_COS_WAVE
        freq: '1500'
        amp: '1'
    states:
        coordinate: [50, 70]
        rotation: 0
        state: enabled
-   name: noise
    id: analog_noise_source_x
    parameters:
        type: complex
        amp: '0.25'
        seed: '42'
    states:
        coordinate: [50, 250]
        rotation: 0
        state: enabled
-   name: add
    id: blocks_add_xx
    parameters:
        type: complex
    states:
        coordinate: [300, 130]
        rotation: 0
        state: enabled
-   name: thr
    id: blocks_throttle
    parameters:
        type: complex
        samp_rate: '32000'
    states:
        coordinate: [490, 130]
        rotation: 0
        state: enabled
-   name: snk
    id: qtgui_time_sink_x
    parameters:
        type: complex
        size: '1024'
        samp_rate: '32000'
        name: MULTI-SOURCE
    states:
        coordinate: [700, 80]
        rotation: 0
        state: enabled
connections:
- [src, '0', add, '0']
- [noise, '0', add, '1']
- [add, '0', thr, '0']
- [thr, '0', snk, '0']
)GRC";

// Read a flowgraph .grc from the URL hash (editor sets runner.html#<encoded grc>).
// Returns a malloc'd C string, or nullptr if no hash.
static char* flowgraph_from_url() {
    return (char*)EM_ASM_PTR({
        var h = (typeof window !== 'undefined') ? window.location.hash : '';
        if (h && h.length > 1) {
            try { return stringToNewUTF8(decodeURIComponent(h.substring(1))); }
            catch (e) { return 0; }
        }
        return 0;
    });
}

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    // Give GR's logger somewhere to go (see BrowserLogSink): without this every
    // runtime error, including a block throwing out of work(), is discarded.
    gr::logging::singleton().add_default_sink(std::make_shared<BrowserLogSink>());

    // The flowgraph fills the whole runner tab: no title bar, no frame, nothing
    // to drag or resize. Where a widget goes is the GUI Layout block's business
    // (see docs/gui-layout.md), so a window inside the tab would only be a
    // second, weaker way to arrange the same widgets -- and it wasted the
    // margin around itself. Qt's WASM platform draws its non-client area from
    // these flags plus the window state: frameless *and* full screen, so
    // neither the title bar nor the resize handles are created.
    const Qt::WindowFlags window_flags = Qt::Window | Qt::FramelessWindowHint;
    g_container = new QWidget(nullptr, window_flags);
    // Never shown (there is no title bar), but Qt uses it for the window's
    // accessible name.
    g_container->setWindowTitle(QStringLiteral("GNU Radio Flowgraph"));
    // No minimum: the window tracks the browser tab, and a floor larger than a
    // narrow phone-sized tab would push the arrangement off the right edge.
    g_container->setMinimumSize(0, 0);
    g_container->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    // The window's own layout never changes: an error banner may be inserted
    // above, and everything else happens inside g_gui_area, whose layout each
    // run replaces with the arrangement its GUI Layout block asks for.
    auto* outer = new QVBoxLayout(g_container);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    // ... and the layout must not put that minimum back. A layout on a *window*
    // defaults to SetDefaultConstraint, which on every activate() copies its
    // total minimum size onto the window -- and setMinimumSize() grows a window
    // that is smaller than the new floor. So the moment a run adds widgets, the
    // arrangement's minimum (each grid row is `row_height` tall, plus whatever
    // the plots ask for) resized this frameless full-screen window taller than
    // the tab and the bottom row fell off the bottom of the page. Nothing pulled
    // it back, because the only thing that re-applies the screen geometry to a
    // full-screen window is a screen-geometry *change* -- which is why the
    // arrangement snapped into place as soon as the browser window was resized
    // and looked cut off until then. With no constraint the window stays the
    // size the browser gave it and the grid squeezes into it, which is exactly
    // the state a resize used to produce. setMinimumSize(0, 0) above does not
    // prevent this: an explicit *zero* minimum is indistinguishable from having
    // set none at all, so the layout is free to overwrite it.
    outer->setSizeConstraint(QLayout::SetNoConstraint);
    g_gui_area = new QWidget(g_container);
    g_gui_area->installEventFilter(geometry_watcher());
    outer->addWidget(g_gui_area, 1);

    // The QScreen is the browser-backed canvas, so its geometry is the tab.
    // showFullScreen() both sizes the window to it and keeps it sized to it:
    // Qt resizes full-screen windows itself whenever the screen geometry
    // changes, which is what a browser resize looks like from here.
    g_container->setGeometry(app.primaryScreen()->geometry());
    g_container->showFullScreen();
    // Editor passes the flowgraph via the URL hash; fall back to the embedded demo.
    char* fg = flowgraph_from_url();
    std::string fgs = fg ? fg : kEmbeddedFlowgraph;
    if (fg) free(fg);
    // Defer the first run until the Qt event loop is running, so GR's worker
    // creation is serviced by the main loop (see gr_run_json).
    QTimer::singleShot(0, [fgs] { gr_run_json(fgs.c_str()); });

    // Publish diagnostics to window.__grstats ~3 Hz for the panel (diag.js).
    static QTimer stats_timer;
    static QSize last_gui_area_size;
    QObject::connect(&stats_timer, &QTimer::timeout, [] {
        publish_stats();
        // apply_gui_layout()'s row-height scaling (above) is a function of the
        // window size it was last called with, so a resize after the run
        // started -- there's no resizeEvent hook here, see the QScreen comment
        // above main() -- needs a re-layout, not just a re-publish. Only on an
        // actual size change: apply_gui_layout() rebuilds the whole grid, which
        // would be wasted work at 3 Hz otherwise.
        if (g_gui_area && g_gui_area->size() != last_gui_area_size) {
            last_gui_area_size = g_gui_area->size();
            apply_gui_layout();
        }
        // Cheap: it posts only when the arrangement or the window's geometry
        // actually changed, which is the only way the editor's Arrange overlay
        // hears about the browser tab being resized.
        publish_gui_layout(false);
    });
    stats_timer.start(333);

    return app.exec();
}
