# Editor UI conventions

The editor started as a 1:1 port of `gnuradio/grc/gui_qt` and still follows it
where it can. If an edit asks that some behavior match the native version, that
directory is the reference.

## Block IDs

A block's instance name is its GRC `id`, and both halves of how it behaves come
from native GRC:

- **Generated, not authored.** `uniqueBlockName()` in `main.ts` is native's
  `_get_unique_id` (`grc/gui_qt/components/canvas/flowgraph.py`): the first free
  `<base>_<n>` counting from 0, where the base is the block key when placing a
  block (`analog_sig_source_x_0`) and the name being copied on paste or duplicate
  (`analog_sig_source_x_0_0`). Deriving it from the names in use rather than from
  a running counter is the point — undo, paste and a loaded flowgraph all feed
  the same set, so a collision cannot arise.
- **Hidden for most blocks.** Native builds the implicit `id` parameter as
  `hide: none` when the block's yaml carries the `show_id` flag and `hide: all`
  otherwise (`grc/core/blocks/_build.py` `build_params`), so only Variable, the
  QT GUI controls, Probe Signal and the ~60 other flagged blocks — the ones whose
  ID is what another block references — put an ID row on the block face and an ID
  field in the Properties dialog. `blockFlags()` in `block-library.ts` carries the
  flag out of `blocks.json` into `RunnableDef.showId`; the hand-written `variable`
  schema sets it directly, because the runner inlines variables and so
  `blocks.json` marks that block unsupported and the merge skips it. View ▸ Show
  All Block IDs is native's `grc/show_block_ids` override and forces both on for
  every block.
- **Validated as an identifier.** `^[A-Za-z]\w*$` plus uniqueness among enabled
  blocks, as in native's `validate_block_id` (`grc/core/params/dtypes.py`) —
  every ID becomes a Python identifier in generated code.

The **Options** block is the one deliberate divergence from native. Upstream it
holds the *flowgraph* id — always visible, serialized under `parameters:` rather
than as the block's `name:` — because native generates a top block class and
`.py` file from it. Nothing here does: the runner drops the options block while
lowering, and the only reader of that id in this repo is the Example Flowgraphs
palette, as a label fallback for a flowgraph with no title. So the block exposes
no ID at all (`blockIdVisible()` returns false for it, override included), and
`flowgraphId()` derives one from the Title on the way out — non-identifier
characters to underscores, an `fg_` prefix when the result would not start with a
letter, `default` when the Title is empty. That keeps the `.grc` valid for desktop
GRC without an extra field to maintain. `editor/test/grc.test.mjs` re-implements
the derivation and asserts every example's title still yields a legal id.

## View display toggles

The native canvas display preferences in View are browser-side state: they do
not alter history or the serialized `.grc`.

- **Show parameter expressions in block** replaces an evaluated value with its
  italic raw expression. **Show parameter value in block** is on by default and,
  while expressions are shown, produces `expression=value`; turning it off
  leaves the expression alone. This pairing follows native GRC — the value
  toggle has no visible effect while expressions themselves are hidden.
- **Hide Variables** removes plain Variable blocks and the QT GUI variable
  controls in `VARIABLE_IDS` from the canvas, along with wires attached to those
  controls. They remain editable through Show Variable Editor and remain in the
  saved and running flowgraph.
- **Auto-Hide Port Labels** hides label text until the pointer is over its port.
  The coloured tab and its wire endpoint contract to native GRC's 10px hidden
  width, expand to their labelled width on hover, and contract again when the
  pointer leaves or a connection gesture finishes.
- **Show Properties Field Colors** applies native GRC's dtype background palette
  to fields in block Properties and the Variable Editor. It affects dialogs
  opened after the toggle is changed.

## Flowgraph complexity

Tools ▸ Show Flowgraph Complexity displays native GRC's structural complexity
score in Bálints at the top-right of the canvas. It is off by default; opening
the editor with `?complexity=1` checks the item automatically. The query flag
uses the same convention as the other presentation flags: a bare
`?complexity` is on, while `?complexity=0` and `?complexity=false` are off.

The value is a graph-shape heuristic over required ports, fan-out, blocks,
connections and disabled elements. It is not an estimate of CPU, memory or
real-time performance. The calculation in `editor/src/flowgraph-complexity.ts`
ports `gnuradio/grc/core/utils/flow_graph_complexity.py`; the readout uses GRC's
engineering notation, so `0.000012` appears as `12u bal`. This is presentation
state only and is never serialized into the flowgraph, history or autosave. In
embedded mode it remains at the top-right, immediately below the floating embed
controls so the way-out link and zoom buttons do not cover it.

## Placing blocks from the palette

Opening a `.grc` preserves unsupported blocks as **Missing Block** placeholders,
following GTK GRC's `core/blocks/dummy.py` and `gui/canvas/` (not `gui_qt`).
They have a `#FFF2F2` body, `#FF0000` border/title, a `key:` row with the original
block type, grey `?` ports reconstructed from each connection, and `#BBBBBB`
wires. Both unsupported catalog entries and unknown out-of-tree blocks use this
treatment. They remain movable, editable, copyable and deletable; enabled
placeholders block Run with an unsupported-block error.

`Inst.missing` keeps port tokens and original states per instance, so different
instances of the same missing type can have different interfaces. Save, autosave,
history and clipboard retain their parameters, states and connections, including
named message ports and sparse stream indices. Their definitions are synthesized
by `missing-block.ts` and never installed into the runnable palette.

Clicking a runnable block row places the new block at the center of the visible
part of the canvas, including its current scroll position and zoom. The target
is the center of the block body, and the resulting top-left coordinate still
follows the current Snap to Grid setting and the canvas's top/left bounds.

Runnable rows are also native browser drag sources. Dropping one over the canvas
uses the pointer's canvas coordinate as that same block-center target; the canvas
shows a blue inset border while it is a valid destination. The browser drag
image is a lightweight canvas-block facsimile: the same body and title styling,
plus up to four typed port tabs on either side, but no parameter rows. Unavailable
rows are neither clickable placement sources nor draggable. The document owns
the drop listeners because the narrow-layout palette scrim sits above the canvas
and must still work as a landing surface while a block is dragged out of the
drawer.

## Auto-arrange (Edit ▸ Auto-Arrange Blocks)

Rewrites every block coordinate so the flowgraph reads as a left-to-right
flowchart. The engine is [`editor/src/layout.ts`](../editor/src/layout.ts), which
takes measured boxes and returns coordinates and touches neither the DOM nor the
editor's own types; `autoArrangeBlocks()` in `main.ts` does the measuring (box
size from `geom()`, port tab overhang from `portWidth()`, port offsets from
`portPos()`), applies the result, and records one history entry so the whole
arrangement undoes in a single Ctrl+Z. Nothing about it reaches the `.grc` beyond
the coordinates GRC already stores.

There is no automated test for it: whether an arrangement reads well is a
judgement for the eye, so check a change here by arranging a few of the busier
examples (`rds/rds_receiver.grc`, `ofdm/ofdm.grc`,
`gr-satellites/satellites_ax25_afsk.grc`) in the editor and looking at them.

## Narrow screens and touch

The editor is one responsive layout, not a separate mobile build. Four things
carry it, and each has a reason it is where it is:

- **One breakpoint, written twice.** `@media (max-width:820px), (max-width:1000px)
  and (max-height:500px)` in `editor.css` and the identical `NARROW_LAYOUT`
  `matchMedia` in `main.ts` — the CSS lays the palette out as a drawer, and the
  JS has to know the same thing to decide whether closing it after a tap makes
  sense. The second half of the query is a phone held sideways, which clears the
  width bound but has no room for a 460px palette either. Nothing else in the
  editor may add a breakpoint of its own; the recording viewer has one more, at
  tailwind's `md` (768px), for the same reason — see
  [recording-viewer.md](recording-viewer.md).
- **The drawer is the existing `hide-palette` state.** It is not a second mode:
  `setPaletteOpen()` toggles the same class View ▸ Show Block Tree Panel and
  Ctrl+B always toggled, so all three paths and the ☰ button stay in step. The
  palette becomes an absolutely positioned grid item pinned to its own grid area
  (row 2 / column 1), which is what leaves the header above it tappable without
  anyone measuring the header's height. Anything that puts something on the
  canvas — a block, an example, a recording — calls `closePaletteDrawer()`,
  because otherwise the drawer is covering the thing it just added.
- **Canvas gestures are pointer events**, owned by
  `editor/src/canvas-gestures.ts`, so one set of handlers serves a mouse
  and a finger. Two consequences worth knowing before touching them: a drag is
  captured on the `<svg>` root, because `render()` replaces a dragged block's own
  node on every frame and events aimed at a detached node reach no window
  listener; and a press on empty canvas arms a rubber band only for a mouse,
  since that same drag is how a finger pans the canvas.
- **A block cancels `touchmove`, and that is what makes dragging work at all.**
  `touch-action:none` is the declarative form and does nothing here — Blink
  applies the property to CSS boxes, and an SVG child element is not one, so the
  browser takes the gesture for a scroll and the block stops two frames in with a
  `pointercancel`. Cancelling the move rather than the touch start is deliberate:
  it leaves a long-press free to raise the block's context menu. It is bound per
  block rather than once on the canvas because touch events keep targeting the
  node the gesture began on even after `render()` has replaced it.
- **The console gets a collapse bar in place of its splitter.** The 7px
  `#consoleSplitter` is a drag target no finger can hit, so the narrow layout
  hides it and shows `#consoleToggle` — a full-width bar above the pane — which
  toggles the same `console-hidden` class View ▸ Show Console Panel and Ctrl+R
  always toggled (hence `toggleConsole()` rather than a class flip inline in the
  key handler, exactly as with the palette drawer). The bar is deliberately *not*
  hidden by that class: collapsed, it is the only thing left on screen that can
  bring the pane back, so it also takes over the console's safe-area inset. A
  console that is closed is a console whose runner errors go unseen, so
  `logLines()` marks the workspace `console-unread` while it is collapsed and the
  bar carries a dot until it is opened again.

## What a fresh page opens on

A reload brings back the canvas as it was, Graham or not. `editor/src/autosave.ts`
keeps the flowgraph in `localStorage['gnuradio-world.workspace']` — as the same
`.grc` text Save would download, plus the file name Save would use — and
`main.ts` writes it from the three history functions (`recordHistory`,
`resetHistory` and `restoreHistory`, so an undo is persisted too), debounced by
300 ms and flushed synchronously on `pagehide`. The store is localStorage rather
than the editor's IndexedDB for exactly that flush: the edit most worth keeping
is the one made a moment before the refresh, still inside the debounce, and an
IndexedDB write cannot even open its connection before the page is gone.

The startup path (`openStartupCanvas()`, decided by `startupSource()`) opens,
in order:

1. **whatever the URL named** — `#example=`, `#url=`, `#fg=`, `#duplicate=`,
   `?training=`. A link is shared and has to show the same thing to everyone
   who follows it, so it always wins over the saved canvas;
2. **the saved canvas**, when there is one and the page is not an embed;
3. **`digital/welcome_example.grc`**, otherwise — a first visit still lands
   on it, and it is marked `canvasIsDefaultExample` as before.

A few rules keep those from contradicting each other:

- **The untouched welcome example is never written**, nor is an embed's canvas
  or a training lesson's: `persistWorkspace()` returns early for all three. So
  a visitor who only ever looks at the welcome example keeps getting it.
- **The first recorded edit clears `#example=` from the address bar.** The URL
  used to keep naming an example after it had been edited, so a reload silently
  replaced the edit with the pristine file — the opposite of what autosave is
  for. Now an edited example is, in the address bar as on the canvas, no longer
  the example, and a reload restores the edit. The link the palette copies is
  unaffected, and an embed's address is left alone (its reload is the framing
  site's).
- **`#url=` follows the same rules as `#example=`.** File ▸ Open URL… and a
  `#url=<http(s) link>` both fetch a `.grc` straight from the browser
  (`editor/src/remote-flowgraph.ts`) — there is no proxy, so the host must send
  CORS headers. GitHub `blob/` pages, Gist pages and gitlab.com `-/blob/` pages
  are rewritten to a raw URL that does (GitLab's own `-/raw/` does not, so those
  go to its files API). The fragment stays in the address bar, the two keys
  clear each other, and the first edit clears either one. A `.grc` from the web
  is untrusted, like an opened file: it never goes through
  `trustExampleJavaScript()`, so its JS Block code asks before running.
- **Following a link is not an edit.** A page opened on `#example=` or `#url=`,
  or on a bare `#recording=` (which leaves the canvas empty), does not write the
  saved canvas until its first edit: the address bar already brings it back, and
  writing it would destroy the last visit's unsaved work, which may still be open
  in another tab. One-shot keys (`#fg=`, `#duplicate=`) are consumed on load, so
  those canvases are saved at once.
- **New and Close (`clearFlowgraph`) drop the saved canvas** rather than saving
  the blank one, so a reload after New opens on the welcome example, not on
  nothing.

A saved `.grc` goes back through `loadFlowgraph()` like an opened file, so a
flowgraph written by an older build is reconciled the same way; one that will
not load is logged and left in place, and the next edit replaces it. The
console says `restored "<title>" from <time>` so a surprising canvas is
explainable. Scripts that drive the editor (`scripts/run_example.mjs`, the
Graham evaluation driver) start a fresh browser profile, so nothing carries
over between them; `--fresh` there uses the toolbar's own New, which clears the
slot as well.

Once that initial canvas has settled, an ordinary first visit also opens the
unified About dialog. It combines the welcome, quick-start links, learning and
support resources, project description, and license information; Help ▸ About
opens that same dialog on demand. Its complete editable body lives in
`editor/src/about.html`; adding `data-example="path/to/example.grc"` to an anchor
makes its destination the normalized example URL. Every link in the dialog opens
in a new tab, including example and email links. Tests intentionally cover that
wiring, not the dialog's prose, destinations, or exact layout. The
`localStorage['gnuradio_world_welcome_seen']` marker records the dialog as soon
as it appears, including when the visitor follows one of its example links, so
later visits go straight to the editor. Embeds, `?run=1` links and an OpenRouter
OAuth return skip it without setting the marker; each has a more specific
immediate job, and the next ordinary visit still gets it.

## Opening at a given zoom (`?zoom=`)

`?zoom=75` opens the canvas at 75% instead of 100%, which is what a link or an
embed wants when its frame is smaller (or larger) than the flowgraph was drawn
for. `?zoom=fit` is the exception to the rule below: it does what Ctrl+9 does,
scaling until the whole flowgraph fits the pane (never above 100%). That is what
an embed wants when it does not know what it is framing — the generated example
pages under `/examples/` put flowgraphs of three blocks and of forty into the
same frame, and no percentage suits both.

Otherwise always a percentage, with or without the `%` — `?zoom=75` and `?zoom=75%`
mean the same thing, and so does `?zoom=5` (5%) or `?zoom=500` (500%, then
clamped) — there is no factor spelling and no value where the meaning flips.
Values outside the editor's own `ZOOM_MIN`/`ZOOM_MAX` (1%–250%) range are
clamped, and anything that is not a positive number is ignored with a console
line. `ZOOM_MIN` is only a floor against hitting exactly 0 — `scale(0)` would
hide every block and make the canvas unreachable — not a legibility limit, so
it sits far below anything actually readable.

A query parameter rather than a fragment key for the same reason `embed` is one:
it says how the page was opened, not which flowgraph to show, and nothing in the
app rewrites it — zooming with the toolbar or Ctrl+± leaves the URL alone.
`applyZoomFromUrl()` in `main.ts` runs at the end of `editorReady`, after the
flowgraph the fragment named has loaded, so it wins over any zoom the load path
picked.

## Opening centred on a point (`?center=`)

`?center=800,400` scrolls the canvas so the flowgraph coordinate `(800, 400)` —
the same units a block's own `x`/`y` are stored in — is in the middle of the
viewport instead of render()'s default top-left corner, which is what a link or
an embed wants when the interesting part of a large flowgraph is not near the
origin. `applyCenterFromUrl()` runs right after `applyZoomFromUrl()` in
`editorReady`, since the pixel position of a canvas coordinate scales with zoom;
anything that does not parse as `"x,y"` is ignored with a console line, the same
way a bad `?zoom=` is.

## Opening straight into the running flowgraph (`?run=1`)

`?run=1` presses Run for the reader: once the page has loaded whatever flowgraph
the URL named, the editor starts it and the workspace switches to the QT GUI tab,
so a link opens on the plots rather than on a canvas with a Run button over it.

```
https://gnuradioworld.com/?run=1#example=digital/welcome_example
https://gnuradioworld.com/?embed=1&run=1&zoom=fit#example=ofdm/ofdm
```

A query parameter for the same reason `embed` and `zoom` are, and with the same
truthy rule: any value but `0`/`false` turns it on, bare `?run` included, and
nothing in the app rewrites it as the reader stops and restarts the graph — so a
reload runs it again. It composes with every fragment (`#example=`, `#fg=`,
`#duplicate=`) and with `embed`; `?training=` is the one thing that suppresses
it, since a lesson's canvas is deliberately incomplete and would be refused
anyway.

`autoRunFromUrl()` fires last in `editorReady`, after the flowgraph, `?zoom=` and
`?center=`. It is deferred by a `setTimeout(…, 0)` and not awaited, because
`bootstrap.ts` reveals the application off that same promise in a microtask:
blocking there would hold a hidden page over a run that can put a modal on
screen. It calls the ordinary `run()` — not an unattended run — since a human
followed the link and can answer the unpaced-flowgraph question; in an embed it
calls `#embedRun`'s own click handler instead, so a refusal shows on the button
the way a click's would, the console pane being one of the parts an embed does
not show.

What a link cannot hand a flowgraph is a **user gesture**. A graph that needs one
at Run time refuses and says why: WebUSB's `requestDevice()` for the SDR sources
and sinks, and `showDirectoryPicker()` for a SigMF Sink with no folder bound.
Audio Sink does not refuse — the autoplay policy leaves it pacing itself by the
wall clock and discarding, so the plots run at the right rate in silence until
the page is clicked (see [audio.md](audio.md)). A `click_to_load=1` embed is the
exception to all of it: its Load button is a real gesture, so an auto-run behind
that gate has everything an ordinary Run click has.

## Opening an example as training (`?training=`)

`?training=digital/welcome_example` opens an example as a lesson rather than as
a completed canvas. The Options and GUI Layout singletons remain real because
the editor owns them; every other example block is an outline with no fill, and
every example connection is a dashed grey guide. The query value follows the
same normalization and path-safety rules as `#example=` and may include or omit
`.grc`.

A real block fills an outline only when the same block type is dragged close to
it. The block magnetically moves to the exact target while the pointer is still
held, turns green to say that releasing will place it, and detaches again when
the pointer moves away. Release copies the example's instance name, parameters,
rotation and enabled/bypassed state. The target connection guide disappears only
after the learner connects the assigned real blocks through the exact ports.
Deleting either object restores its guide; the assignment is part of editor
history, so undo and redo do the same.

The Run path refuses an incomplete lesson before ordinary flowgraph validation.
Ghosts never enter `insts`/`conns`, `.grc` output, shared links, validation or the
runner. Opening or creating another flowgraph exits training and removes the
query. `training` wins over `embed`, because the embedded layout has no block
palette and therefore cannot complete a lesson.

## Embedding a flowgraph in another page (`?embed=1`)

`https://gnuradioworld.com/?embed=1#example=digital/welcome_example` in an
`<iframe>` is the whole interface: another site gets the flowgraph and its QT
GUI, and none of the application around them.

```html
<iframe src="https://gnuradioworld.com/?embed=1#example=ofdm/ofdm"
        allow="cross-origin-isolated" width="960" height="560"></iframe>
```

A **query** parameter, not a fragment key, because the fragment already says
*which* flowgraph to show (`#example=`, `#fg=`, `#recording=`) and is rewritten as
the reader works, while this is a property of the host page's `src` that nothing
in the app may touch — which is also what makes dropping the whole query the
right way to *leave* one, as `#embedOpen` does below. Any value but `0`/`false`
turns it on, bare `?embed` included. It composes with every existing fragment, so
an embed can carry a shared `#fg=` flowgraph just as well as a named example.

Add `click_to_load=1` when the host should pay almost none of the application's
startup cost until its reader asks for it:

```html
<iframe src="https://gnuradioworld.com/?embed=1&click_to_load=1#example=ofdm/ofdm"
        allow="cross-origin-isolated" width="960" height="560"></iframe>
```

This flag has no effect without `embed`. With both flags enabled, the initial
document fills the frame with `blurry_flowgraph.png` and centres the **Load**
button over it. The tiny `bootstrap.ts` entry does not import application code;
pressing the button dynamically imports `main.ts`, whose chunk owns
`editor.css`, waits for its exported `editorReady` promise (the block catalog and
initial flowgraph), then loads the application header logo and removes the gate.
The ordinary page uses the same promise before revealing its body, so a palette
click cannot race and be overwritten by the initial flowgraph load. The gated
path keeps the editor bundle, stylesheet, block catalog, example, recording
index and runner out of the host page's initial waterfall. Like `embed`, any
value but `0`/`false` enables `click_to_load`, including the bare flag.

Add `no_scroll=1` to clip an oversized flowgraph at the frame edge instead of
showing scrollbars over it, and `no_controls=1` to drop the `#embedControls` row
— Run, the way out, and the two zoom icons — for a host that draws its own UI
for them:

```html
<iframe src="https://gnuradioworld.com/?embed=1&no_scroll=1&no_controls=1#example=ofdm/ofdm"
        allow="cross-origin-isolated" width="960" height="560"></iframe>
```

Both flags have no effect without `embed`, and both use the same truthy rule as
it and `click_to_load`: any value but `0`/`false` turns them on, including the
bare flag. `#app.embed-no-scroll` in `editor.css` turns off `#canvasScroll`'s
`overflow:auto`. `no_controls` skips unhiding `#embedControls` and instead
unhides `#embedPlayBlock` — a lone Run control drawn to look exactly like a GRC
block (same body fill, border and radius as `.blk rect.body`, kept in step by
hand since a button can't share the canvas's own selector) with a play triangle
standing in for a title, so an embed with no other UI still has a way to start
the flowgraph. It shares `updateEmbedRun()` and its click handler with
`#embedRun` — running swaps the triangle for a stop square and the block's fill
for the same blue a selected block gets, failing swaps in the same pink/red a
block with no valid definition gets. It sits over `#workspaceContent`, outside
the canvas's own scroll/zoom transform, so it stays pinned to the frame's
corner regardless of where the reader has scrolled or zoomed the flowgraph
underneath it.

Five things make it an embed, and each is one place:

- **The layout is a class.** `EMBEDDED` in `main.ts` adds `embedded` to `#app`
  and `editor.css` does the rest: header, palette and its splitter, the tab
  strip, the run bar and the console are `display:none`, so their grid tracks
  collapse and `#workspaceContent` — the editor canvas and the QT GUI pane, the
  two panels the tabs would switch between — fills the frame. `display`, not
  `visibility`, for that reason. The rules outrank the narrow-layout media query,
  which otherwise brings ☰ and the console collapse bar back on a phone-sized
  frame; an embed has neither a palette nor a console to reach.
- **One button is both Run and Stop.** `#embedRun` floats in the top centre of
  the panels, with `#embedOpen` and the zoom pair in the corner of the same row (a bar of their own
  would eat the height the host page gave the frame; the row spans the frame and
  passes pointer events through, so it is not a strip of dead canvas across the
  top). Nothing new happens when it is pressed: `run()` already
  selects the QT GUI pane and `stop()` already returns to the canvas, so the pane
  on screen follows the run state and the two actions are never both available.
  Run is nearly the only control left, so it also has to report a **refusal** —
  `run()` explains a flowgraph that fails validation in the console pane, which
  an embed does not show, hence the three-second `⚠ Cannot run` on the button.
  `?run=1` presses it for the reader on load — see
  [above](#opening-straight-into-the-running-flowgraph-run1) — through that same
  handler, so the button reports an auto-run's refusal too.
- **Zoom is two icons in the corner.** An embed has no toolbar and no menu bar,
  so `#embedZoom` — 🔍+ and 🔍−, the same glyphs and the same `setZoom()` steps
  the toolbar uses — sits beside `#embedOpen` at the right of that row, because
  Ctrl+± needs a keyboard the frame may not be in front of and a flowgraph drawn
  for a wider page needs scaling down more often than not. They carry the
  toolbar's `data-tool="Zoom In"`/`"Zoom Out"`, which is how `setZoom()` greys
  *every* zoom button out at `ZOOM_MIN`/`ZOOM_MAX` with one lookup. They are bare
  glyphs — no button chrome, unlike Run and the link they sit next to — so the
  stylesheet has to give them a dark colour: they are only ever over the light
  canvas, and every other button in the app is light on dark. The pair
  hides while the flowgraph runs: the QT GUI pane covers the canvas then, and
  `updateEmbedRun()` — which already knows the run state — is where that happens.
  A host that would rather open at a fixed level still has `?zoom=` above; these
  are what its *reader* gets.
- **The way out is a link, and it follows the canvas.** `#embedOpen` opens the
  flowgraph in the full application in a tab of its own — an `<a>` rather than a
  button, so middle-click and "copy link address" behave; below the narrow
  breakpoint it drops to "Open ↗", which is the only room a phone-sized frame has
  left beside a centred Run. Leaving the embed is
  just dropping the query the host page framed it with, and while the reader has
  changed nothing that leaves the clean, bookmarkable `#example=` link. After an
  edit that URL would open a *different* flowgraph than the one on screen, so
  `refreshEmbedOpen()` swaps in the frozen `#fg=` payload that File ▸ Copy
  Flowgraph URL hands out. It is *kept* current rather than computed on click
  because gzipping is async and a link has to know where it points beforehand,
  which is why the three history functions call it: they are where the canvas
  changes as a whole.
- **The canvas is still the editor.** Blocks can be moved, opened and rewired;
  what is missing is everything that acts on the *application* — no menus, no
  palette to add a block from, and no first-visit About dialog
  (`showWelcomePopup()` is skipped, since an embed's reader did not come for it).
- **No analytics when gnuradio.org is the host.** The Google tag in
  `index.html` is injected by an inline script that returns early when the
  page is framed and the framer's hostname is `gnuradio.org` or a subdomain of
  it, read from `location.ancestorOrigins` where the browser has it and from
  `document.referrer` otherwise (the default referrer policy still sends the
  origin cross-site, which is all a hostname check needs). The GNU Radio
  project's site has its own analytics policy, so its visitors must not be
  reported to ours; every other host — PySDR, a blog — keeps reporting, which
  is why this keys off who framed the page and not off `?embed=1`. It has to
  be decided in `index.html` rather than `main.ts`: a static `<script async
  src>` would have fetched the tag before any bundle ran, and the
  click-to-load path does not load a bundle at all.

**Running one off-site needs a cross-origin isolated host page.** The runner is
Emscripten pthreads, so it needs `SharedArrayBuffer`, and cross-origin isolation
is inherited from the top-level document — a framed page cannot earn it alone. So
the host page must send `Cross-Origin-Opener-Policy: same-origin` and
`Cross-Origin-Embedder-Policy: require-corp` and mark the frame
`allow="cross-origin-isolated"`. This is also why this site serves
`Cross-Origin-Resource-Policy: cross-origin` (`scripts/http-support.mjs`, and the
`_headers` block in `scripts/assemble-site.mjs` that deploys it): a COEP host may
only frame a document whose CORP admits it, and with the stricter value the
iframe does not load at all — `ERR_BLOCKED_BY_RESPONSE`, before any of the above
matters. Nothing here is private, so that is a cheap price; keep the two copies
of the header in step.

A host page that is *not* isolated still gets a working embed of everything but
Run: the flowgraph renders and can be explored, and pressing Run fails in the
runner. Same-origin embedding — a page on this site framing another — needs none
of it.

`editor/test/workspace-tabs.test.mjs` covers the embedded layout alongside the
tabs it stands in for. What it cannot check is that a real host page can frame
it, which is a browser-level property: to verify a change here by hand, serve a
page with those two headers, frame `?embed=1`, and confirm `crossOriginIsolated`
inside the frame before pressing Run.

`editor/test/selection.test.mjs` pins the pointer-event wiring. Everything else
about the layout is a judgement for the eye, like auto-arrange: check a change by
loading the editor at a phone viewport, opening the drawer, the Properties dialog
and a recording tab, and dragging a block with touch emulation on.
