# Implementing a block: the registry, and what browsers change

Where a block's C++ lives, which side of the registry line it belongs on, and the
per-block traps that are not guessable from the code. [AGENTS.md](../AGENTS.md)
carries the short version — the one placement rule and its table. For adding a
whole *module* of blocks, read [adding-modules.md](adding-modules.md) instead.

## Where a block's source lives

One rule decides it: **`blocks/` is what a human wrote about blocks; `runner/` is
the app plus everything generated.** So `generated_registry*.cpp`,
`generated_modules.cpp` and `generated_blocks.json` stay under `runner/` — they
are build outputs — and the `gr-<m>/` submodules stay at the repository root,
because they are pristine checkouts rather than anything of ours.

| what | where |
|------|-------|
| metadata for a block with no upstream definition | `blocks/grc/<id>.block.yml` |
| its implementation, any browser replacement of an **in-tree** GNU Radio block, and any C++ rebuild of an in-tree Python hier block | `blocks/src/` — `<module>_hier.hpp` per GNU Radio module rebuilt |
| browser-only metadata for one module's blocks | `blocks/overlays/<module>/metadata.yml` |
| a headers-only stand-in for a host-only dependency | `blocks/overlays/gr-<m>/shims/` |
| GRC metadata for an OOT block upstream ships without a `.block.yml` (a Python hierarchy only a script ever built) | `blocks/overlays/gr-<m>/grc/<id>.block.yml`, read as part of that module — see [adding-modules.md](adding-modules.md) |
| C++ rebuilt from an **out-of-tree** module's Python-only block | `blocks/overlays/gr-<m>/` |
| a block whose `work()` is **JavaScript** rather than C++ | `blocks/js/<id>.js`, with `flags: [js]` in its `blocks/grc/<id>.block.yml` — see [docs/js-blocks.md](js-blocks.md) |

A JS block is the one entry above that needs no C++ at all: its id binds to one
generic factory through a generated table, and its source is fetched at run time
rather than compiled in, so editing a shipped block is a file copy. Adding one
still relinks, because that generated table is. `gen_registry.py` skips the
generated-C++ path for it for free, because that path is gated on
`"cpp" in flags`. The yml stays authoritative — it
is what gives the block its palette entry, its parameters and its ports, and the
generator fails the build if the descriptor's own port declaration disagrees
with it.

`blocks/overlays/gnuradio/` is the one directory holding metadata alone. The
GNU Radio submodule is not one module but fifteen, so there is no single module
to attribute its C++ to and no single module its block ids can be checked
against — which is exactly why `blocks/src/` exists and why `validate()` skips
the ownership check for that directory only. Everything else is uniform: a
module is a directory, and `block_overrides.load()` discovers it by name, so
adding a module is adding a directory rather than editing a list.

The overlay directories are on the compiler's include path (`GR_INCLUDE_DIRS` in
`runner/CMakeLists.txt`), so a rebuilt block's header resolves by bare name from
the generated registrar that constructs it. Keep those filenames unique across
modules — they share one flat search path.

## Registry and module conventions

Direct C++ factories are generated from GRC `.block.yml` `cpp_templates`.
The factory *table* — every `block-id → factory` entry, including the
hand-written ones needing browser widgets, live setters, or a browser-specific
composed block — lives in [`runner/src/registry.cpp`](../runner/src/registry.cpp).
The classes those factories construct live in `blocks/` per the table above; the
table stays whole because it is the index.

The line between the two is **whether the code reads a flowgraph parameter**.
Anything taking a `const json&` — the `*_from()` decoders, the widget builders,
the `make_*()` factory helpers — is factory-side and stays in `registry.cpp`
beside the table. A block class, and the pure functions it is built out of (the
OFDM sync words, the PSK constellation), take plain C++ arguments and belong in
`blocks/`. That is what lets the block headers stay free of `nlohmann/json` and
of `BuiltBlock`.

- A hand-written factory needs no declaration anywhere else. `gen_registry.py`
  reads the set of custom ids back out of `registry.cpp`'s own factory table, so
  registering one there is what stops a duplicate generated factory being
  emitted for it. Document *why* it is hand-written above the factory itself.
- Put block metadata that cannot be rendered in `INVALID_CPP_TEMPLATES`, with a
  reason.
- A block that *builds* fine but should not be offered in the browser goes in
  `EXCLUDED_BLOCKS` instead, mapping its id to the reason the palette shows on
  hover. It stays visible and greyed out like a Python-only block, and its C++
  is left in place so re-enabling it is one line. `satellites_sat_3cat_1_deframer`
  is the worked example: see "A correlator with a loose threshold" below.
- Python-only `gr.hier_block2` definitions are unavailable unless explicitly
  rebuilt as C++ hierarchies in `blocks/src/<module>_hier.hpp` (or, for
  gr-satellites, `blocks/overlays/gr-satellites/satellites_{hier,deframers}.cpp`).
- **A `flags: [python]` yaml is not proof the block is Python.** Upstream only
  writes `cpp_templates` where someone needed C++ generation, so a good many
  blocks with a perfectly ordinary C++ impl declare Python alone and are greyed
  out here for no better reason — the whole of gr-pdu's utility set
  (Take/Skip To PDU, Tags To PDU, Random PDU, PDU Set/Remove/Filter/Split, Add
  System Time, Time Delta), gr-channels' offset and fading models, the FFT
  filter conveniences, FM Detector and Multiply by Matrix were all in that
  state. Check `gnuradio/gr-<m>/lib/` before assuming a rebuild is needed: when
  the impl is there, the port is an overlay entry (`flags: [python, cpp]` plus
  the `cpp_templates` upstream never wrote) in
  `blocks/overlays/gnuradio/metadata.yml`, and its callbacks become live setters
  for free. The Python-only ones that remained — gr-channels' impairment
  generators and balancers, the QAM modem, the three message-pair utilities —
  are rebuilt in `blocks/src/channels_hier.hpp`, `digital_hier.hpp` and
  `message_pair_blocks.hpp`. What is still greyed out either has no meaning
  here (`pdu_pdu_lambda` is a Python lambda; the JS Block is the answer) or
  needs a typed companion object the runner does not model (the generic and
  tagged FEC encoders and decoders, the two adaptive equalizers, the packet
  header parser).
- Blocks absent from the WASM registry remain visible but disabled in the editor
  palette.
- Symbol exports for side modules are generated automatically by
  `gen_side_exports.py`; do not maintain a manual export list.

`runner/generated_blocks.json` is the authoritative runtime support manifest,
used to mark palette entries runnable or unavailable. Blocks whose constructors
require a separately typed GRC companion object (an OFDM equalizer, packet
formatter, or message queue) are listed under `skipped` with a reason; the runner
has a small typed-object registry for the exceptions it does support —
constellation variables for Constellation Modulator, and gr-fec's CC Decoder
Definition (`variable_cc_decoder_def`), which `fec_async_decoder` and
`fec_extended_decoder` look up by name.

### Native output-buffer controls

The editor mirrors GRC's implicit **Min Output Buffer** (`minoutbuf`) and
**Max Output Buffer** (`maxoutbuf`) fields at the top of a block's Advanced tab.
They appear on every DSP block whose definition declares an output port,
including a message output, and do not appear on variables, virtual blocks, or
input-only sinks. Values are counts of output items, not bytes; `0` retains GNU
Radio's allocator default.

The runner applies positive values through `set_min_output_buffer()` and
`set_max_output_buffer()` immediately after constructing each primitive or
hierarchical block, before connecting and starting the flowgraph. Keep that
timing: the scheduler allocates stream buffers while the graph is flattened at
start. These settings size the buffers between blocks; they are distinct from
`set_max_noutput_items()`, which limits a scheduler work call.

### Live setters come from the yaml's callbacks

GRC's own generator re-emits a block's `callbacks:` whenever a parameter's
expression changes; that is how a native flowgraph's Range slider moves a
running block. There is no generator in the browser, so the runner binds a QT
GUI Range straight to an entry in the factory's `numeric_setters` map — see the
parameter loop in [`runner/src/runner.cpp`](../runner/src/runner.cpp), which
looks the setter up **by GRC parameter id** and skips the binding in silence
when there is none. A parameter with no setter is frozen at its
construction-time value while the slider still moves and still publishes, which
is the failure that looks most like a working flowgraph. The editor warns about
it (see "A frozen parameter that names a control" below), because the runner
cannot.

`gen_registry.py` therefore emits one setter per translatable callback, so a
generated factory is as live as a hand-written one. Simple callbacks — one
argument that is exactly one numeric parameter
(`set_noise_voltage(${noise_voltage})`) — become direct setters. Compound method
callbacks become one setter per referenced numeric or boolean parameter, backed
by shared state so changing any input recomputes the callback with the latest
values of all the others. That is what makes tap-design callbacks such as
`set_taps(firdes.low_pass(...))` live. Vector, string and enum parameters are not
themselves controllable through the double-valued GUI controls, but their fixed
values may be arguments to a compound callback. Structural parameters are
skipped too: they picked which class was constructed and cannot change on a
running graph. Generator-specific snippets that are not ordinary `set_*`,
`update_*`, or no-argument `reset()` method calls still need a hand-written
factory. If one of those snippets references a numeric or boolean parameter,
generation rejects that block instead of silently emitting a frozen parameter.

Two things about the yaml can break the build, both fixed with the `callbacks`
overlay key (`blocks/overlays/<module>/metadata.yml`), which replaces just the
callback list and leaves the rest of `cpp_templates` alone:

- **Upstream names a method the C++ class does not have.** GRC's Python
  generator only ever emitted the text, so nothing upstream compiled it —
  `digital_mpsk_snr_est_cc` says `set_tag_nsamples`, the class declares
  `set_tag_nsample`. Overlay the corrected list.
- **A Python-only block rebuilt here as a `hier_block2`** cannot expose its
  upstream setters at all, because the factory holds a `hier_block2`, not the
  class the callbacks name. `callbacks: []` is how that rebuild says so; the
  four gr-satellites rebuilds are the worked examples.

Where no `cpp_templates` callback list exists, the Python one is used — the two
agree throughout GNU Radio today, and it is what makes Message Strobe's period
and Probe Rate's alpha live.

### And the editor underlines the parameters that got one

Native GRC underlines a parameter's label in its Properties dialog when the
block has a callback naming it (`format_label_markup` in
`grc/gui/canvas/param.py`; its Qt GUI dropped the marking). The same underline
is here, over a stricter fact: not what the yaml *asks* for, but what the
factory actually installed. A callback this generator could not render, or one
a hand-written factory never got around to, is not a parameter this runtime can
change — and it is the parameter that looks live and is not that costs someone
an afternoon.

So the set is read back out of the C++ rather than declared anywhere.
`gen_registry.py`'s `setter_params()` extracts the `numeric_setters` keys from
the text of each factory it is about to write and from each entry of
`registry.cpp`'s hand-written table, following a call into the helper a factory
delegates to (`make_fosphor_sink`, `finish_symbol_sync`). They reach the palette
as `live_params` in the `generated_blocks.json` manifest, become each
parameter's `live` flag in `blocks.json`, and are underlined by
`editor/src/properties-dialog.ts`. Adding a setter is therefore the whole of it:
regenerate, and the parameter is underlined.

Two blocks are resolved in the editor instead, because their parameters are
whatever the user's own source declares: the Embedded Python Block underlines
the callbacks its introspection found, and the JS Block underlines every numeric
parameter — which is exactly what each factory turns into setters at run time.
Repo JS blocks (`blocks/js/`) follow the same rule from their `.block.yml`, and a
`runtime_module` block's setters are read from its `make_<id>()` in
`blocks/src/`.

### A frozen parameter that names a control

`live` also decides what the editor says about a parameter that uses a control
and has no setter (`frozenLiveParameters()` in `editor/src/validation.ts`):

- A **bare name** (`freq`) gets a *warning*: an amber note in the Properties
  dialog, a line in the Errors dialog, and a line in the console on every Run.
  It does not block Run, because starting from a slider's initial value is a
  legitimate use and existing flowgraphs rely on it.
- An **expression** (`freq/2`) is an *error*. Nothing could ever have loaded with
  one, so refusing it breaks no flowgraph, and it has no value worth running with.

A false warning therefore means `live_params` is missing a setter the factory
does install. Fix `gen_registry.py`'s reading of that factory, not the warning.

### Expressions over a live variable

A parameter may be an expression over controls and Function Probes —
`int(probe) + samp_rate/1000` — and follows them while the graph runs. There is
no expression evaluator in the runner, and this does not add one:
`compileLive()` in [`editor/src/live-expr.ts`](../editor/src/live-expr.ts) folds
everything that is fixed for the run into numbers and writes what is left as a
postfix program, which
[`runner/src/live_expr.hpp`](../runner/src/live_expr.hpp) replays on each change:

```
int(probe) + samp_rate/1000   →   __live__ $probe int 32 +
```

The program exists only in the resolved `.grc` on the Run path, never in a saved
file. What it covers is one scalar at a time: arithmetic, `**`, `//`, `%`,
`int float abs min max round`, and the common `math`/`numpy` functions. A list, a
string, a comparison or a `firdes` design over a live variable is refused by the
editor with a message saying so.

Two evaluators have to agree, so both run one table,
`runner/test/live_expr_cases.json`: `editor/test/expr.test.mjs` compiles each
expression and compares the program and its value, `runner/test/grc_test.cpp`
replays the program. Add an operation to both evaluators and to that table
together. Expected values come from CPython.

A setter driven this way can be handed something no slider would send. The
runner's `guarded_setter()` drops a value that is not finite and one the block
throws on, keeps the last good value, and says so in the console once. What it
does **not** do is know a block's own limits: a Delay accepts any integer and
answers a negative or enormous one in its own way, as it does natively.

## Keeping a heavy dependency out of the main module: `runtime_module`

A hand-written factory normally lives in `registry.cpp`, which is compiled into
the always-loaded main module — so its dependencies are downloaded by every
flowgraph, including the ones that never touch the block. That is fine for a few
kilobytes of browser code. It is not fine for the USRP B2xx Source, whose factory
links all of UHD.

Such a block opts out by declaring a **runtime module** in its own metadata:

```yaml
id: wasm_usrp_b2xx_source
runtime_module: b2xx
```

and the module name is listed in `runner/modules.json` under `runtime_modules`,
which is separate from `deferred`: a deferred category is a GNU Radio component
with an upstream source tree to scan and `cpp_templates` to generate from, while a
runtime module has neither.

What that buys, and what it costs:

- `gen_registry.py` emits `runner/src/generated_registry_<module>.cpp`, a file-scope
  registrar that runs when the side module is `dlopen`'d. It declares and registers
  **`BuiltBlock make_<block id>(const nlohmann::json&)`** — so the convention is
  that the block's implementation defines a factory of exactly that name. Nothing
  is generated from `cpp_templates`, because these blocks have none.
- The block id is added to the support manifest and to the block → module map, so
  the runner fetches `<module>.wasm` before construction, and the editor's palette
  shows the block as runnable rather than greyed out.
- `runtime_module` is **build metadata and must never reach a saved `.grc`.** The
  editor's schema does not carry it, so it cannot; do not add it there.
- `runner/CMakeLists.txt` needs a build rule for the module, and a configure-time
  check fails the build if `modules.json` and CMake disagree about which side
  modules exist.

### The symbol boundary

A side module resolves its undefined symbols against the main module at `dlopen`
time, and the main module is linked `MAIN_MODULE=2`: it contains only what it
references, and only what it contains can be exported. For a GR category that is
invisible, because it uses the same standard-library surface the runner already
uses. A module carrying a large foreign dependency does not, and the failure is
always the same shape:

```
bad export type for '<mangled symbol>': undefined
```

Three mechanisms cover three different kinds of symbol, and it is worth knowing
which one applies before reaching for any of them:

1. **Ordinary code and data symbols** are handled for you.
   `runner/gen_side_exports.py` reads every side module's GOT/`env` imports and
   emits `--export-if-defined` for each into `side_exports.rsp`, consumed by the
   runner link. A new side module gets this for free; there is no list to maintain.
2. **Standard-library surface the runner does not use** has to be made *present*
   before it can be exported. Two ways, and the choice matters:
   - Carry it in the side module, by linking Emscripten's **position-independent**
     archives (`<emsdk>/.../lib/wasm32-emscripten/pic/libc++-mt.a`; the ordinary
     archive is not PIC and wasm-ld rejects it outright). `malloc`/`free` still
     resolve to the main module, so the allocator stays shared.
   - Or reference it from the main module, in
     [`runner/src/side_module_abi.cpp`](../runner/src/side_module_abi.cpp) — which
     needs `EMSCRIPTEN_KEEPALIVE`, or wasm-ld collects the function and everything
     it pulled in.

   **RTTI must take the second route.** `type_info` is compared by address, so a
   second copy in the side module makes an exception thrown there uncatchable in
   the runner.
3. **Functions Emscripten implements in JavaScript** (`getaddrinfo`, from
   `library_sockfs.js`) are in no archive at all, so neither mechanism above can
   see them. `-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE` puts such a function in
   `runner.js` but *not* in `wasmImports`, which is what the loader hands a side
   module. What works is referencing it from the main module's C++, which is why
   `side_module_abi.cpp` calls `getaddrinfo` it has no interest in.

`--bind` on the main module is necessary but **not sufficient**: embind's
JavaScript library only emits the pieces the main module's own code uses. A side
module importing an embind entry point the runner never touches gets an
unresolved stub, which loads fine and then dies at the call site with
`TypeError: resolved is not a function` — the least informative error in this
whole area. libusb needs `_emval_iter_begin`/`_emval_iter_next` (it range-fors
over the array from `navigator.usb.getDevices()`) and `_emval_coro_suspend`/
`_emval_coro_make_promise` (its `promiseThen` is a C++20 coroutine, on the worker
path). `side_module_abi.cpp` forces all four. The coroutine pair is declared by
hand there because `val.h` only declares it under C++20 and the runner is C++17 —
they are `extern "C"`, so a local declaration is enough to import them.

One more trap: build the side module **without `--bind`** even when it uses
`emscripten::val`. The API is header-only against the `_emval_*` entry points the
main module exports; adding `--bind` makes the side module re-run embind's
built-in type registrations at `dlopen` and abort with
`BindingError: Cannot register type 'void' twice`.

## Writing the C++

### `registry.cpp` compiles its includes with Qt's macros in scope

`emit` is one of them — it expands to nothing, so a member function called
`emit()` compiles to `();` and the error points at the call site with "expected
expression" rather than at the name. `signals` and `slots` are the other two.
`blocks/src/text_sink.hpp` calls its line flusher `flush_line()` for exactly this
reason. A block header pulled in only by a *side* module is unaffected: no Qt
there.

### A block that prints text has somewhere to print it

A byte stream of characters — gr-ham's Varicode Decoder, say — goes to
`wasm_text_sink` ("Text Sink"), which writes lines to the console pane; upstream
flowgraphs end such a chain in a File Sink and open the file afterwards, which
cannot work against Emscripten's in-memory filesystem. It is line-oriented
because Emscripten's print hook only calls out to JS on a newline, so a Max Line
Length break is what makes a decode that never sends one visible at all.

### A correlator with a loose threshold can starve the main thread

`satellites_sat_3cat_1_deframer` is in `EXCLUDED_BLOCKS` for this. Its syncword
search accepts a 32-bit pattern with up to 4 bit errors, so on noise-like input
it reports a frame constantly and runs a full decode on each one. At 200 kS/s the
page stops responding altogether — not a crash and not a deadlock: the same
flowgraph at 2 kS/s finishes in under a second, and `syncword_threshold: 0`
clears it at full rate, which is what points at the search rather than the
Reed-Solomon decode that several other deframers also use. Worth remembering when
judging another block: measure at two rates and two thresholds before blaming the
arithmetic.

### Python hier blocks

`gr.hier_block2` compositions such as PSK Mod or the OFDM Transmitter have no C++
path at all, so the browser gets the same block id backed by the same chain
rebuilt as a C++ `hier_block2` in `blocks/src/digital_hier.hpp`
(`digital_psk_mod`, `digital_ofdm_tx`). Where the Python block computes defaults
with numpy (the OFDM sync words), reproduce them exactly: numpy's legacy
`RandomState(seed)` is MT19937 seeded identically to `std::mt19937(seed)`, and
`randint(2)` is one 32-bit draw's low bit.

The QAM modem is the same shape as PSK's over `make_qam_constellation()`, which
reproduces `qam.py`'s two layouts (differential: quadrant in the top two bits,
a grid within it; otherwise a Gray-numbered square grid) in a
`constellation_rect`. Upstream's own yaml still names `digital.qam.qam_mod`, a
class this GNU Radio no longer ships, so the block is broken natively and runs
here. PSK Demod and QAM Demod share `connect_generic_demod()`, the
generic_demod chain.

Both demods are faithful to upstream, including a defect: their yaml defaults
`freq_bw` to `6.28/100`, a value from before `fll_band_edge_cc` reformulated
its loop gain (now `beta = 2*pi*4*bw/sps`, roughly 27x what the old
`control_loop` gains gave). At 0.0628 the FLL is unstable on a clean
unit-power signal — it swings to its frequency rail within a few hundred
samples and false-locks there with a zero error term — natively as well as
here, which a NumPy port of the same loop reproduces line for line. At 0.005
it locks, and a loopback recovers every bit (QPSK 58 bits of latency, 16-QAM
116). `blocks/overlays/gnuradio/metadata.yml` overrides the palette default for
both blocks; a `.grc` carrying upstream's value still gets upstream's
behaviour. When a demod chain "runs but decodes garbage", check this first.

### Python GUI blocks

The same story with a `QWidget` instead of a chain: gr-rds's `rds_panel` is a
Python QWidget, and it is the only place an RDS receiver ever shows its decoded
ASCII, so `registry.cpp` rebuilds it as a message-sink block whose handler records
the parser's `(type, text)` tuples and whose QTimer paints them (message handlers
run on GR threads; widgets are main-thread only). See
`example_flowgraphs/gr-rds/rds_receiver.grc`.

### The Graphic Item shows a picture, and the browser decodes it

gr-qtgui's QT GUI Graphic Item (`qtgui_graphicitem`) is a Python `QLabel`
upstream, and its demo feeder, QT GUI Graphic Overlay Sample Source
(`qtgui_graphicoverlay`), a Python thread. Both keep upstream's ids, parameters
and message contract, rebuilt in
[`blocks/src/qtgui_graphic_item.hpp`](../blocks/src/qtgui_graphic_item.hpp) and
[`qtgui_graphic_overlay.hpp`](../blocks/src/qtgui_graphic_overlay.hpp). What
differs:

- **A file is a URL.** The item's `file` is a URL, or a picture bound with
  Browse (it is in `LOCAL_FILE_PARAMS`). A path arriving on the `filename` port,
  and every overlay's `filename`, is a URL only: same-origin like
  `/example_images/earth.jpg`, or served with permissive CORS. Validation refuses
  a desktop path, or one built with `subprocess`/`gnuradio-config-info` as every
  upstream example does, before Run (`looksLikeLocalPath()` in
  `editor/src/py-literal.ts`), so a native flowgraph opens and saves fine but
  says why it cannot run until its pictures are re-pointed.
- **Decoding is the browser's**, through the same helpers as Image File Source
  (`startImageJob` and `__grLoadImageRGBA` in `runner.html`). Everything happens on
  the GUI thread: the constructor starts the job, and a `QTimer` polls it without
  blocking. Message handlers only queue. Each overlay file is fetched once and
  cached. A load that fails is an error-level log, so the runner's verdict
  becomes RUNNER_FAIL, the browser's equivalent of upstream's `gr.log.error`
  (and its `sys.exit` for the main picture).
- **A picture sent to `filename` replaces the original.** Upstream swaps only the
  displayed pixmap, so the new picture is unscaled until the next resize, which
  then brings back the old one. Here the scaling rules apply to it.
- **Repeat off sends the list once.** Upstream's loop is `while repeat`, so a list
  with a positive delay and Repeat off sends nothing at all. Here it is sent
  once, item by item.
- **The overlay list is a `py_literal`** (see
  [flowgraph-files.md](flowgraph-files.md)), converted to exactly the PMT that
  `pmt.to_pmt()` would build. The palette default names
  `/example_images/satdishsmall.png`, because upstream's `exampleoverlay.png`
  does not exist anywhere.

`example_flowgraphs/qtgui/graphic_item_overlay.grc` is upstream's
`test_graphicitem_overlay.grc` re-pointed at this site, and
`test/fixtures/wasm_qtgui_graphic_item.grc` the smoke case. QT GUI App Background
(`qtgui_grbackground`) stays greyed out: it is not a block at all, but a
stylesheet applied to the native window.

### The musical keyboard is a source and a widget

`wasm_musical_keyboard_source` combines the SamSonic piano widget with a
hand-written polyphonic source in
[`blocks/src/musical_keyboard_source.hpp`](../blocks/src/musical_keyboard_source.hpp).
The QWidget records pressed roots and chord choices in a mutex-protected note
snapshot; the block's scheduler thread reads that snapshot and emits a mono
float stream. With no active or releasing notes, every emitted sample is exact
zero so the source continues to schedule like any other signal source.

The Qt-free engine in
[`blocks/src/musical_keyboard_synth.hpp`](../blocks/src/musical_keyboard_synth.hpp)
is a small subtractive synth: up to three detuned oscillators per note, PolyBLEP
anti-aliasing for saw and square, an ADSR envelope, a per-note topology-preserving
resonant low-pass filter whose cutoff follows that envelope, and soft saturation
after the polyphonic mix. Its numeric sound controls have matching
`numeric_setters` in the hand-written factory so QT GUI Range blocks can change
them while the graph is running. The waveform and initial chord remain
construction-time choices; the running widget owns subsequent chord changes.

### Python blocks whose dependency is a browser capability

These get rebuilt around the browser's version of it. gr-paint's
`paint_image_source` ("Image File Source") decodes an image with PIL upstream;
there is neither PIL nor a filesystem here, so
[`blocks/overlays/gr-paint/paint_image_source.cpp`](../blocks/overlays/gr-paint/paint_image_source.cpp)
names a local picture or a URL and lets the platform decode it
(`__grLoadImageSource` in `runner.html`). Two things generalize from it:

- **A decode is asynchronous and a GNU Radio constructor is not.** The
  constructor only *starts* the job (returning an id); the wait is a futex in
  `work()`, on the source's own scheduler thread, where blocking stalls nothing
  else — the same split `BrowserFileSource` uses. Do not try to resolve it in the
  constructor: that runs on the browser main thread, which cannot block in a
  non-Asyncify build.
- **A dimension the decode discovers is not available when buffers are sized.**
  Buffers are sized before any block's `start()`, so unlike the Python this block
  cannot `set_output_multiple(width)`; it emits at line granularity instead,
  tagging `image_width`/`line_num` at each line start.

A **local picture** rides the same session-only binding a local recording does:
`LOCAL_FILE_PARAMS` in `main.ts` names the parameter each such block keeps its
file in, which is what puts a Browse control in its Properties dialog and rewrites
that parameter to a `/local-files/...` path on the Run path (`RUN_BOUND_PARAMS`
adds Public HTTP Recording's URL, rewritten the same way to
`/recordings/external/...`). A `.grc` still stores only the file name. An image on
another origin must be served with permissive CORS headers, which is why the
`example_flowgraphs/gr-paint/` examples paint same-origin assets from
`editor/public/example_images/`.

## Function Probe

GRC's Function Probe (`variable_function_probe`) is a Python thread that calls a
method of a generated block object and assigns the result to a variable. Here it
is a live variable like a QT GUI Range, with no widget: a `QTimer` on the
browser main thread calls a getter the block's factory registered, and publishes
to the same subscribers a slider would (`build_function_probe()` in
`runner.cpp`). It shares the main thread with the sliders so that a setter still
has exactly one caller. Three differences from native follow:

- **Only listed functions can be probed.** There is no Python to look a method
  up by name. A generated block lists its own under the `probes` key of
  `blocks/overlays/<module>/metadata.yml`; a hand-written factory calls
  `add_numeric_getter(built, "level", ...)`. Each must take no arguments, return
  a real number and be safe to call from the main thread while `work()` runs.
  `gen_registry.py` reads the set back out of the C++, as it does for setters,
  and it reaches the editor as `probe_functions`, which is how validation can say
  "that block has no such function" and name the ones it has. Function Args must
  be empty.
- **The poll rate is capped at 60 Hz**, with a note in the console, and an
  unchanged value is not republished — some setters redesign a filter whether or
  not anything moved.
- **It polls by the wall clock**, so it voids the deterministic scheduler's
  guarantee the way a throttle does.

`example_flowgraphs/blocks/function_probe_moving_target.grc` is the worked
example and `test/fixtures/wasm_function_probe.grc` the smoke case.

## GUI blocks

### Two blocks cross between a variable and a message

gr-blocks' Variable to Message and Message Pair to Var are Python upstream and
work through *generated* Python: the first's `variable_changed(${target})`
callback is re-emitted whenever the variable changes, the second calls the
flowgraph's own `set_<target>()`. Nothing generates Python here, so both ride
the live-control machinery instead (`blocks/src/message_pair_blocks.hpp`):

- **Variable to Message** is an ordinary block with a `set_value()` setter and
  a `set_value(${target})` callback in its overlay, with `target` retyped
  numeric — so the runner binds the control the parameter names to it exactly
  as it binds a Range to a Signal Source's frequency, and every move of the
  control publishes a pair. Nothing is published at start, as nothing is
  natively.
- **Message Pair to Var** is the reverse, and the one binding a generated
  factory cannot express: its hand-written factory fills
  `BuiltBlock::variable_drivers["target"]`, and the binding loop in
  `runner.cpp` hands that the named control's `BuiltBlock::set_value`. A
  control that can be set from the flowgraph (today: QT GUI Range, every
  widget style) moves its widget through the same signal a click would raise,
  so its paired editor and its subscribers follow; a value equal to the one it
  already holds is republished anyway, because natively every `set_<var>()`
  re-runs the callbacks. The set is queued and drained by a timer on the GUI
  thread, since the message handler runs on a GR thread.

Both only ever work against a **control**, because a plain `variable` is
inlined by the runner's lowering step and does not exist at run time; Message
Pair to Var says so, once, when a pair arrives with nothing to set. And both
ship with defaults that collide — `msgname: freq` beside `target: freq` — which
is what exposed the runner's habit of inlining *any* parameter whose text is a
variable's name, string-typed or not. The editor's Run path now quotes a
non-live `string` parameter that names a variable (`resolveParamsForRun()` in
`main.ts`), and the runner's readers strip one pair of quotes, so the pair is
named `freq` rather than after the Range's value.

### A QT GUI control is two objects, not one

Most of GRC's "GUI Widgets/QT" family are Python QWidgets upstream, rebuilt in
[`blocks/src/qtgui_controls.hpp`](../blocks/src/qtgui_controls.hpp). Each is a
*variable* (it publishes a value under its block ID, which
`is_variable_control()` in `grc_lower.hpp` marks so run_now() builds it before
anything else) and usually also a *message* block (a `state`/`value` port), and
those cannot be the same object: a QWidget is not a `gr::block`. So the factory
returns a `BuiltBlock` carrying both, and the flowgraph connects the block by the
control's own name. Three things follow, and none is guessable:

- **The value model is a double**, so a control's `type: string` option has
  nothing to publish. The factories throw by name and
  `blocks/overlays/gnuradio/metadata.yml` prunes the option, rather than letting
  the palette offer one the runtime always refuses.
- **A state control announces itself in `start()`**, which upstream's Python
  widgets do not do. Without it a receiver wired to a Toggle Switch has no idea
  which way the switch is set until someone flips it, and gr-qtgui's own C++
  control (`edit_box_msg_impl::start`) already publishes its default this way.
  The Msg Push Button deliberately does not: a momentary trigger announces an
  event, and an event that did not happen must not be announced.
- **`isVariableControl()` in `editor/src/validation.ts` is that C++ rule**, spelled
  the same way — the `variable_qtgui_` prefix plus Digital Number Control and
  Function Probe — so the
  editor cannot decide a block is not a control when the runner decides it is.
  Every editor-side judgement goes through it, including `isControlWidget()` in
  `gui-layout.ts`, which is what picks a one-row tile over a four-row one and has
  to agree with `apply_gui_layout()` for the preview to match the window.
  `VARIABLE_CONTROL_IDS` beside it is the enumerable list of the controls the
  palette offers today, and a case in `editor/test/validation.test.mjs` asserts it
  against blocks.json — it is for listing, never for deciding.

A control's own parameters are read when it is constructed, before any other
control exists, so they cannot reference one — except QT GUI Label's Value, which
is *bound* through a numeric setter rather than read, and so may name a control
and track it. `example_flowgraphs/qtgui/control_widgets.grc` exercises every one
of them.

### The FFT window defaults to rectangular, not Blackman-harris

The Frequency Sink and the Waterfall Sink both take upstream's `wintype`, with
upstream's seven options, but their default here is `window.WIN_RECTANGULAR`
where native GRC's is `window.WIN_BLACKMAN_hARRIS` — an unconfigured sink shows
the unweighted spectrum. The default lives in two places that must agree, since
the editor writes the parameter into every `.grc` it saves but a hand-authored
one may omit it: the schema in `editor/src/block-defs.ts` and the fallback
argument to `window_type_from()` in `registry.cpp`. A `.grc` carrying `wintype`
— native or ours — always wins over both.

Read that parameter through `window_type_from()` and never through
`p.value<int>()` or `number_from()`. It arrives as the *string* `window.WIN_*`,
so an integer read throws (`type_error.302`, or "must be numeric") and takes the
whole flowgraph with it; both sinks had that bug, unnoticed because the editor
was dropping the parameter before the runner ever saw it.

### The fosphor sink

The gr-fosphor Qt sink is a dual-backend GUI path (its standalone GLFW
counterpart is hidden — a separate desktop window has no browser meaning).
`runner.html` asks for a WebGPU adapter before starting such a flowgraph and
compiles the pipelines in `runner/src/fosphor_webgpu.js`; a C++ sink in
[`blocks/overlays/gr-fosphor/`](../blocks/overlays/gr-fosphor/) publishes IQ
frames through a lock-free double buffer in shared WASM memory, and WGSL does the
window, 1024-point FFT, waterfall and render without reading signal data back. It
reproduces the native fosphor visual model (persistent 1024x128 density
histogram, upstream rise/decay constants and palette, live and max-hold traces).
If adapter, device, pipeline or canvas setup fails, the registry constructs the
Qt6 CPU spectrum/waterfall hierarchy instead.

### The browser-native Spectrum Analyzer

`wasm_spectrum_analyzer_sink` is a GNU Radio World-specific frequency-only
instrument. [`blocks/src/spectrum_analyzer_sink.cpp`](../blocks/src/spectrum_analyzer_sink.cpp)
runs the window and real/complex FFT on the block's scheduler thread, then
publishes normalized linear-power bins through a lock-free double buffer in
shared WASM memory. [`runner/src/spectrum_analyzer.js`](../runner/src/spectrum_analyzer.js)
owns the Canvas2D trace, HTML controls, box-zoom history, max hold,
occupied-bandwidth calculations and always-on multi-signal detection. A drag on
the plot zooms both its frequency and level axes, and right-click restores one
saved view. Its initial autoscale and the Auto button reserve at least one full
vertical division above the highest trace or visible annotation. All controls,
axes, annotations, and control tooltips use the editor's 16 px base text size.
The status Span measures FFT-bin coverage, including the complex transform's
exclusive upper-edge bin, so an unzoomed 1 MHz complex spectrum reads 1 MHz
rather than the distance between its first and last bin centers. The detector learns
its initial noise floor from exactly the first 10,000 published spectrum bins.
The estimator uses the 20th percentile and corrects that lower-tail quantile to
mean noise power using the exponential distribution of raw FFT-bin power. This
is resistant to occupied bins without treating isolated FFT nulls as the floor.
The automatic threshold is 6 dB above the estimate and adapts slowly over later
10,000-bin batches; moving the threshold slider disables adaptation until
Relearn is pressed. The detector
forms a two-pass linear-power moving average before threshold comparison. The
resulting triangular frequency-domain envelope rejects isolated noise crossings,
consolidates small fragments at signal edges and bridges periodogram notches
within a modulated signal, while peaks and occupied bandwidth still come from
the original unsmoothed bins. It measures every resulting above-threshold island
independently, tracks identities between frames for stable colors, and publishes
the signals through `read_plot_data`. Float input publishes only DC through
Nyquist; complex input is FFT-shifted and two-sided. Signal colors deliberately
exclude the green hue band reserved for the spectrum trace.

Each detected region has one annotation above its center line containing center
frequency, 99% occupied bandwidth, ENBW-corrected total signal power and the
unsmoothed maximum-bin level. Total power sums the region's linear FFT-bin power
and divides by the selected window's equivalent noise bandwidth before applying
the calibration offset. A calibrated complex source whose squared sample
magnitude is power in milliwatts therefore reads directly in dBm with a zero
offset. Normal-weight text puts the centered signal id on a line of its own. Placement
prefers either side of the peak, then above or below, so the annotation does not
cover a tone's tip. The peak dot and annotation Max are latched to the strongest
peak in each completed one-second window, keeping both steady between updates
without missing a brief maximum. A newly detected signal appears immediately.
The peak dot remains on the trace. `read_plot_data` exposes the annotation's signal id,
center frequency, 99% bandwidth, total power, power unit and maximum level,
along with peak frequency, as raw numbers rather than its rounded display
strings; there is no second peak callout to obscure the plot.

The construction-time `MMO Mode` parameter leaves that detector and numeric
snapshot alone and swaps only the detected-signal presentation. Its implementation
lives in `runner/src/spectrum_analyzer_mmo.js`, outside the FFT renderer: the
analyzer hands it measured signals with stable ids, and it owns received-power
health bars, five-second levels, generated enemy classes, status effects, boss
selection, spawn/loss and damage animations, and user-enabled sound cues. The
boss keeps its larger gold bar anchored over the strongest signal rather than
using a separate banner. Damage is a fall of more than 3 dB from a track's
running maximum; after the hit that maximum resets to the current power, and a
drop over 10 dB is critical. Losing detection destroys the track's levels and
maximum immediately even though its dissolve animation remains briefly. MMO state
is intentionally absent from `read_plot_data`, so Graham sees the same measurements
in either presentation.

Like the WebGPU fosphor path, its `QWidget` is a placement placeholder, so GUI
Layout needs no special case and no scheduler thread touches the DOM. Neither
sink tracks its own geometry: the runner publishes every placed widget's
rectangle whenever the arrangement changes (`publish_gui_layout()` in
`runner.cpp`), and each renderer positions itself from that one report — see
"Positioning a browser-native overlay" in [docs/gui-layout.md](gui-layout.md). Unlike fosphor, its renderer
registers both a bounded numeric snapshot and a drawable Canvas2D layer with
`runner/src/gui_observation.js`, so both `read_plot_data` and `capture_plots`
observe it without block-specific branches in the editor. Keep the power bridge
linear; averaging and 99% OBW must not integrate values after their conversion
to dB.

### The two map sinks

`wasm_adsb_map_sink` (ADS-B Map) and `wasm_ais_map_sink` (AIS Map) are the
same construction with different decoders behind them, and either is the
template for the next block that plots something geographic. The C++ side
([`blocks/src/adsb_map_sink.cpp`](../blocks/src/adsb_map_sink.cpp),
[`blocks/src/ais_map_sink.cpp`](../blocks/src/ais_map_sink.cpp)) is a
message-only block whose `QWidget` is a placement placeholder: its handler
queues what arrives under a mutex, a `QTimer` on the widget batches it to
`globalThis.__grAdsbMap` / `__grAisMap` as JSON from the browser main thread,
and nothing on a scheduler thread ever touches the DOM. The display is
[`runner/src/adsb_map.js`](../runner/src/adsb_map.js) /
[`runner/src/ais_map.js`](../runner/src/ais_map.js): MapLibre over the
vendored `maplibre-6.8.0/` directory (OpenFreeMap vector styles when the
network allows, a graticule otherwise), a Canvas2D overlay for the markers,
the list, search and details, positioned from the shared `gr-widgets` layout
report and registered with `gui_observation.js` so `read_plot_data` gets a
`kind: "map"` snapshot and `capture_plots` gets both canvases. Copy one file
pair, rename the globals, and the layout, observation and CMake copy rules
need nothing new beyond the `<script>` tag in `runner.html`.

Where the two differ is deliberate. The ADS-B Decoder hands the ADS-B map an
already-decoded, cumulative record per aircraft, so its C++ parses the PDU
metadata. The AIS chain hands the AIS map a *packet* — HDLC Deframer's raw
payload bytes, or the `!AIVDM` sentence AIS PDU to NMEA makes of them — so the
AIS message decoder (position reports 1/2/3/18/19/27 and 9, static data 5/24,
base stations 4, aids to navigation 21, multi-sentence reassembly) lives in
`ais_map.js` and the C++ only forwards bytes as hex. That puts the decoding
where `runner/test/ais_map.test.mjs` can run it on plain Node, checked
against gr-ais's reference packet and the published EVER DIADEM type 5
example, and it makes both inputs decode identically by construction: the
deframer's bytes are read MSB first, the order `pdu_to_nmea` armors them in.
Two things about vessel state: a position report's "not available" field
replaces the previous value rather than leaving a stale speed on screen, while
static data (name, call sign, type, destination) only ever accumulates, since
an empty text field means unreported, not cleared; and a vessel is listed by
MMSI until its type 5 or 24 arrives, which on a live channel can be minutes.

### A widget's placement is not the block's business

`gui_hint` does nothing here; a singleton **GUI Layout** block arranges the whole
runner window. Whether a block *has* a widget is decided in C++, and the block
says so in its metadata with `gui: true` → the `gui` flag in blocks.json, so a
factory that grows a `QWidget` without that declaration silently loses its tile.
See [gui-layout.md](gui-layout.md).

### The block that reads hardware

RTL-SDR Source is the one block whose data comes from a USB device rather than a
file, a URL or another block. It is the same shape as `BrowserFileSource` — a
worker fills a ring in shared WASM memory, `work()` drains it on the source's own
scheduler pthread — with the differences a live source forces: a full ring drops
rather than waits, and the block sends commands *back* through a mailbox so a QT
GUI Range can retune the dongle while the graph runs. Its device permission has
to be obtained under a user gesture before the flowgraph starts, which is why the
editor prompts on the Run click. Read [rtlsdr.md](rtlsdr.md) before touching any
of it.

### The two blocks that reach the sound card

Audio Sink and Audio Source keep gr-audio's ids, parameters and ports over an
entirely different device: gr-audio is not built (there is no ALSA, OSS or
PortAudio in a tab), so `blocks/src/browser_audio.cpp` drives a Web Audio
`AudioWorkletProcessor` through a ring in shared memory instead. Audio Sink is
the flowgraph's clock, exactly as it is natively, by blocking on ring space —
with a wall-clock fallback for the browser's autoplay policy, which can leave a
context suspended until the page is clicked. Read [audio.md](audio.md) before
touching either.

### The three blocks that read a file

File Source, GR World Recording and Public HTTP Recording are all
`BrowserFileSource` over a path the browser resolves a binding through, and they
differ only in where that path comes from — a session-bound local file, an R2
bucket key the *runner's factory* expands, or a public URL the editor rewrites on
the Run path. Read [recording-viewer.md](recording-viewer.md) before touching any
of them.
