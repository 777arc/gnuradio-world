# Recordings: the source blocks, R2, and the recording viewer

Four connected things: the browser-backed source blocks that read bytes, the one
sink block that writes them, the R2 bucket the hosted recordings come from, and
the recording tabs that display them.

`editor/src/recording/` is a focused viewer adapted from IQEngine — the SigMF
URL/blob reader, spectrogram, Time/Frequency/IQ plots, settings, annotations and
the metadata summary bar, and nothing else. IQEngine's plugins, Cyclostationary
view, backends/authentication and Pyodide path are not included, and neither are
its Global Properties and Raw Metadata editors: nothing here writes a
`.sigmf-meta` back. It is a second entry of the editor's own Vite build, emitted
at `/recording/` — there is no separate IQEngine checkout or build step.

`editor/test/recording-tabs.test.mjs` and `editor/test/real-recordings.test.mjs`
pin most of what follows. Neither runs a browser, so a change here also wants the
manual pass described in AGENTS.md's "Run and test".

## The four source blocks

The WASM registry replaces GNU Radio's POSIX-backed `blocks_file_source` with
`blocks/src/browser_file_source.cpp`, which reads a *path the browser resolves a
binding through* rather than a file on a filesystem. Four blocks are that same
class over four kinds of binding, and which one a flowgraph wants is decided by
where its samples are:

| block | parameter | the path it reads | who produces that path |
|-------|-----------|-------------------|------------------------|
| **File Source** (`blocks_file_source`) | `file` — a plain name, as native GNU Radio | `/local-files/<token>/<name>` | the editor's Run path, from the `File` picked with Properties → Browse |
| **SigMF Source** (`wasm_sigmf_source`) | `file` — a base name, no suffix | `/local-files/<token>/<base>.sigmf-data` | the editor's Run path, from the *pair* picked with Properties → Browse |
| **GR World Recording** (`wasm_gr_world_recording`) | `recording` — a bucket base key, `estevez/by701` | `/recordings/<key>.sigmf-data` | the *runner's factory*, from the key itself |
| **Public HTTP Recording** (`wasm_public_http_recording`) | `url` — any public http(s) URL | `/recordings/external/<encoded url>` | the editor's Run path, after probing the URL's size |

File Source is deliberately the native block and nothing more: it has no path
into the bucket and no URL of its own, so a flowgraph that reads a file this
project hosts, or one anybody hosts, says which by the block it uses. **SigMF
Source is kept separate from GR World Recording for the same reason** — both read
a SigMF recording, and the block title on the canvas is what says whether it came
from this computer or from the internet. Merging them would take that away.

GR World Recording's **Output Type is derived, not chosen**: the recording's
SigMF datatype says how its samples are laid out, so picking a recording writes
that parameter and the dialog shows it disabled (a `cf32_le` recording is
`complex`, a `ci16_le` one is `short` feeding IShort To Complex). For the same
reason the chooser lists only recordings whose datatype has a stream type here —
one that does not could not be corrected by hand — and the block has no vector
length at all.

Two consequences worth keeping straight. GR World Recording is the one whose path
the **C++** derives, so the editor rewrites nothing on its Run path and only
registers that path's URL and byte length; `recordingDataPath()` in
[`editor/src/recording-catalog.ts`](../editor/src/recording-catalog.ts) is the
other half of that mapping, and the two spellings have to agree or the reader
looks up a descriptor nobody registered. And every binding is session-only: a
`.grc` keeps the human-readable filename, the recording key or the URL, and never
a browser file handle.

Each running source owns a `browser_file_reader.js` worker. It reads local files
with bounded `File.slice()` calls and remote ones with required HTTP Range
requests, then feeds a fixed 16 MiB ring in shared WASM memory. Individual reads
are capped at 2 MiB, so source memory is independent of recording size. Servers
must return `206` with a matching `Content-Range`; a `200` response is rejected
before its body is consumed. Keep R2's CORS policy in `scripts/r2-cors.json`
configured to allow the `Range` request header and expose `Content-Range` — and
note that a Public HTTP Recording asks the same two things of a host nobody here
controls, which is why the editor probes it (HEAD, then a one-byte range) and
refuses the Run rather than letting the reader fail later.

**A remote range is streamed into the ring, never buffered whole, and a link
slower than the recording is a slow flowgraph rather than a blank one.** Every
piece of a response body is published to the ring the moment it lands, so the
flowgraph has its first samples within a fraction of a second at any speed and
runs at the network's rate from there. Reading the whole 2 MiB with
`arrayBuffer()` first was how issue #17 happened: a 2 MS/s complex-short
recording needs 8 MB/s, and on a wifi link giving 200 KB/s that meant fifteen
seconds of nothing, then a quarter second of signal every ten seconds — plots
that looked frozen, read as a hung tab. A response that stops making progress for
`STALL_TIMEOUT_MS` (20 s) is aborted and resumed with a Range from the byte
after the last one delivered, so nothing is delivered twice, and a reset or
short response resumes the same way; only `MAX_RETRIES` consecutive attempts
without a single byte end the source with an error. Only the consumer moves
`READ_POS`, which is what makes publishing part of a request safe: the space
counted free when the request was sized only grows while it is in flight.
`runner/test/browser_file_reader.test.mjs` drives the worker on plain Node
against a stubbed `fetch` whose stream the test feeds by hand, and is where
that contract is pinned.

`test/test_smoke.mjs` covers both backends. Its local-file case selects a sparse
file larger than 4 GiB through the actual editor and reads beyond the 32-bit
boundary; its HTTP case runs a GR World Recording against an endpoint that
refuses non-Range requests and verifies the exact range consumed.

## The progress display

The three recording blocks carry one, on by default, because a recording
streaming past with nothing saying where in it you are is the state each of them
used to leave the reader in. **File Source has none**, deliberately: it is
upstream's block, its `.grc` has to stay one native GNU Radio also reads, and
giving it a display would mean adding a browser-only parameter to that file. The
tile is one row in the flowgraph window — a bar, then the
position and the total in samples, in seconds too where the recording says what
rate it was made at, and the pass number once a repeating source has looped —
plus a tooltip with the path, the byte position and the Offset/Length selection.

Three things about it are worth knowing before touching it:

- **The block publishes one counter, not two.** `BrowserFileSource::progress()`
  divides the position and the pass number back out of the items produced since
  `start()`. It reads that way because `work()` resets its position at every
  loop, and a display that caught the two halves of that reset either side of
  each other would show the file jumping backwards.
  [`blocks/src/file_progress_widget.hpp`](../blocks/src/file_progress_widget.hpp)
  polls it on a `QTimer`, exactly as `PacketRateSinkWasm` does and for the same
  reason: a display driven by the stream freezes at the moment the stream stops,
  which is the moment it is worth reading.
- **The seconds come from the recording, or not at all.** `runner.html` puts a
  `sampleRate` on the bound descriptor where anything knows one — from the
  recordings index for a hosted recording (the editor reads it out of the
  catalog entry in `run-session.ts`), or out of the `.sigmf-meta` for a local
  one — and `progress_sample_rate()` in
  [`runner/src/registry.cpp`](../runner/src/registry.cpp) reads exactly that.
  A raw file has no metadata to ask, so Public HTTP Recording counts in samples
  alone. The flowgraph's `samp_rate` is deliberately *not* a
  fallback: it is the rate the graph processes at, which the recording is free
  to disagree with, and a confidently wrong duration is worse than none.
- **The tile is conditional, which the metadata has to say.** A block's `gui`
  declaration names the `progress` parameter rather than saying `true`, so the
  editor knows not to hold a tile open for a display that was turned off. See
  "Which blocks take a tile" in [gui-layout.md](gui-layout.md).

## SigMF Source: metadata as stream tags

SigMF Source is the only local source that reads a recording's *metadata*. A
File Source pointed at a `.sigmf-data` gets `synthesizedSigmfMeta()`, which
infers a datatype from the block's own parameters and has no captures or
annotations to offer; SigMF Source reads the real `.sigmf-meta` beside the
samples.

Three things follow from that, and each is somewhere different:

- **Both files are picked at once.** A browser cannot derive a sibling file from
  a picked `File`, so the dialog's picker is `multiple` and
  [`editor/src/sigmf-blocks.ts`](../editor/src/sigmf-blocks.ts) pairs them by
  base name. Picking one half names the other rather than failing vaguely. The
  pair, and the metadata text read out of it, are bound for the session under the
  block's `localFileToken` in `sigmfBindingsByToken` — a `.grc` keeps the base
  name and nothing else, exactly as File Source keeps a file name.
- **Output Type is derived and disabled**, the same as GR World Recording's, from
  `core:datatype`. A datatype with no stream type here is refused at pick time
  rather than half-configuring the block, because the field could not then be
  corrected by hand. A `ci16_le` recording is a *short* stream — GNU Radio's own
  convention for an interleaved-integer file — so committing the dialog also
  drops an **IShort To Complex** on the canvas already connected to the block's
  output, exactly as the Recordings palette does for a ci16 card
  (`attachIShortToComplex`). It only ever adds: an output that already goes
  somewhere is a flowgraph the reader built, and the dialog's detail line says
  which of the two it is about to do.
- **The tags are built in the runner, not the editor.** The editor ships the
  `.sigmf-meta` *text* alongside the samples (the `meta` field on a local input
  binding); the factory parses it and hands `BrowserFileSource::set_tag_plan()` a
  sorted list of `(pass-relative offset, key, value)`. Keeping it C++-side is what
  lets one specification serve both directions — see below.

The mapping itself lives in two files that share their names and keys:

| file | what it holds |
|------|---------------|
| [`blocks/src/sigmf_tags.hpp`](../blocks/src/sigmf_tags.hpp) | the tag names, the metadata keys, `pmt_to_json()`, the ISO-8601 conversions, and `MetaBuilder` — the *sink* direction. Plain C++ and pmt, no nlohmann, per AGENTS.md's placement rule |
| [`runner/src/sigmf_meta.hpp`](../runner/src/sigmf_meta.hpp) | `json_to_pmt()` and `build_tag_plan()` — the *source* direction, which has to walk a parsed JSON document, so it is factory-side |

Each capture segment emits `rx_freq`, `rx_rate` and `rx_time` — the conventional
names other GNU Radio blocks already look for — plus a `sigmf:capture` dictionary
carrying the whole segment. Each annotation emits one `sigmf:annotation`
dictionary. **Tag offsets are pass-relative**: the block's `offset` parameter is
subtracted and anything before the selection is dropped, so a trimmed selection
tags the right samples and a `repeat` pass re-emits the plan from the top
(`d_tag_cursor` resets where `d_items_into_pass` does).

`test/test_smoke.mjs` runs the whole chain against a Tag Debug, asserting that a
capture past the Offset lands shifted, that an annotation carries its label, and
that a capture *before* the Offset is dropped.

## SigMF Sink, and writing a file

There is no File Sink in this runner at all — Emscripten's filesystem is
in-memory, so anything written through it dies with the tab. SigMF Sink and
Wav File Sink (below) are the blocks whose bytes leave WASM. SigMF Sink is the mirror image of the source: a
16 MiB ring in shared memory, the same `Control` struct and futex protocol, and
a worker on the other end.

- [`blocks/src/browser_file_sink.cpp`](../blocks/src/browser_file_sink.cpp) is
  the ring half. **A full ring blocks rather than drops** — the opposite of
  RTL-SDR Source, and correct here: a sink owns its scheduler pthread, so
  stalling it backpressures the flowgraph instead of losing samples, and losing
  samples is the one thing a recording must not do.
- [`blocks/src/sigmf_sink.hpp`](../blocks/src/sigmf_sink.hpp) adds the metadata.
  `on_written()` is called with the range actually accepted, while
  `nitems_read(0)` still addresses it, so `get_tags_in_range()` sees exactly those
  tags. `finish_payload()` builds the `.sigmf-meta` at stop, when the samples are
  finally counted.
- **An integer stream is interleaved I/Q unless the block is told otherwise.**
  The bytes of a short stream out of Complex To IShort and of a genuinely real
  int16 stream are identical, so `core:datatype` cannot be inferred from the item
  type alone; the sink's `layout` parameter (*Integer Samples*) decides, and it
  defaults to `interleaved` — `ci16_le` / `ci8` / `ci32_le` — because that is
  GNU Radio's own convention for an integer recording and what the source side
  of this doc reads back as a short stream feeding IShort To Complex. `real`
  writes `ri16_le` / `ri8` / `ri32_le`. The factory in `registry.cpp` turns the
  pair into the datatype string and an `items_per_sample` of 2 or 1, and the
  sink divides `items_written()` and every tag offset by it, so
  `core:sample_count` and each `sample_start` count complex samples rather than
  components. Complex and float streams ignore the parameter.
- [`runner/src/browser_file_writer.js`](../runner/src/browser_file_writer.js) is
  the worker, with two modes. With the File System Access API it streams into a
  `FileSystemDirectoryHandle` the reader chose, and a recording is bounded only by
  the disk. Without one (Firefox, Safari) it buffers and hands both files back as
  blobs to download, bounded by `MAX_DOWNLOAD_BYTES` — **exceeding which fails the
  run** through the ring's error channel, because a recording silently missing its
  end is the worst outcome available.

**Chrome refuses the Downloads folder itself**, and will say it "contains system
files" — which reads like a bug in this app and is not one. Downloads is on
Chromium's File System Access blocklist as `kDontBlockChildren`, so the folder
cannot be taken as a directory handle while *everything inside it* can: a
subfolder works, and a single file saved into Downloads (an ordinary download) is
unaffected. `pickOutputDirectory()` in
[`editor/src/sigmf-blocks.ts`](../editor/src/sigmf-blocks.ts) is the one place
that opens the picker, and it carries the two options that make this a non-event:
`startIn: 'downloads'` (so the reader is already where they wanted to be, one
"New folder" click from done) and a stable `id` (so Chrome reopens wherever this
app was last pointed, making the choice once per browser rather than once per
run). The picker throws the same `AbortError` whether it was dismissed or a
blocked folder was chosen and then dismissed, so both call sites report
`SIGMF_OUTPUT_PICKER_HELP` rather than guessing which happened.

Three traps worth keeping straight:

- **Stop must be graceful, and the shutdown must not join.** The editor stops a
  flowgraph by unloading the runner iframe, which would kill the writer worker
  with the tail of the capture still in shared memory — and, in buffered mode,
  with the whole of it. So `stop()` posts `gr-shutdown`, `runner.html` calls the
  exported `gr_shutdown_flowgraph()`, and only the acknowledgement unloads the
  frame.

  `gr_shutdown_flowgraph()` calls `g_tb->stop()` and **returns immediately**. It
  must not do what `run_now()` does for a re-run (`stop()` then `wait()`): the
  browser main thread calls it, every block's `stop()` runs on that block's own
  scheduler thread, and `BrowserFileSink::stop()` makes a proxied
  `MAIN_THREAD_EM_ASM` call from there. Joining on the main thread deadlocks
  outright — the block waits for the main thread to run its JS, the main thread
  waits for the block to exit — and it does so for *any* flowgraph, not just one
  with a sink. What `runner.html` waits for instead is `__grSinkStats` reporting
  every writer's file closed, which is the only part of a shutdown that unloading
  the frame would actually lose; a flowgraph with no writer acknowledges on the
  first poll. The main thread never blocks, so the tab stays responsive while the
  recording finishes.

  On the editor side `stop()` stays *synchronous* — `loadFlowgraphAnimated()`
  needs the tab switch immediately — and only the unload is deferred. Whether a
  shutdown is required is captured from the graph that actually started, since
  the canvas can be edited before Stop is pressed. Execute is refused while a
  graph is being prepared, active, or its writer is still flushing, so assigning
  a new URL can never unload the iframe underneath a recording.
- **The finish handshake is two messages.** `FINISHING` (an atomic) and the
  `.sigmf-meta` (a `postMessage`) are sent separately and either can land first,
  so the worker closes the file only once it has both. For the same reason the
  worker polls an empty ring with `await sleep()` rather than `Atomics.wait()`,
  which would block its event loop and never deliver that message.
- **`__grStopBrowserFileSink` defers its `terminate()` by a turn.** On the normal
  path the worker has already closed itself and posted its result — which in
  buffered mode *carries the blobs* — and that message is still queued when the
  block's `stop()` reaches the main thread.

Both output paths are covered on plain Node by
`runner/test/browser_file_writer.test.mjs`; neither is reachable from a headless
browser, since `showDirectoryPicker()` needs a real user gesture and a download
is not observable. The C++ half wants the manual pass in AGENTS.md.

## Wav File Source and Wav File Sink

Upstream's blocks are libsndfile over a filesystem, and this runtime has neither.
They keep upstream's ids, parameters and ports over the same reader and writer as
everything above: [`blocks/src/wav_file_blocks.hpp`](../blocks/src/wav_file_blocks.hpp)
is two hierarchies, each a `BrowserFileSource` or `BrowserFileSink` moving whole
WAV frames plus a block converting a frame to a float per channel, and
[`wav_format.hpp`](../blocks/src/wav_format.hpp) is the sample scaling and header.

- **The editor parses the header**, in
  [`editor/src/wav-files.ts`](../editor/src/wav-files.ts), because reading a
  `File` is asynchronous and a block's constructor is not. The Run path binds a
  slice holding the samples alone, with the format as JSON in the binding's
  `meta`. Without the slice, a repeat pass would play the header, and a header
  that is not a whole number of frames could not be skipped with an item offset.
- **The sink's header is written last.** It counts the samples, so the block
  passes `header_bytes()` when it starts the worker, which leaves that much room,
  and returns the header in hex as its finish payload.
- **WAV and 64-bit WAV (RF64) only.** FLAC, Ogg and Append are pruned from the
  sink's options in `blocks/overlays/gnuradio/metadata.yml`, so a native flowgraph
  using one is a validation error rather than a failed run.

`test/test_smoke.mjs` round-trips a stereo file through both blocks.

## R2 recording source of truth

Production recordings live only in the Cloudflare R2 bucket
`gnuradio-wasm-recordings`, whose public custom domain is
`https://recordings.gnuradioworld.com`. The browser cannot address an R2 bucket
by its bucket name; it uses that HTTPS domain. The editor defaults to this base,
with `VITE_RECORDINGS_R2_BASE` available as a build-time override.

[`workers/sigmf-indexer/`](../workers/sigmf-indexer/) is bound to the bucket as
`RECORDINGS`. R2 object-create notifications enter `gnuradio-world-sigmf-events`;
its consumer batches up to 100 notifications
for up to 60 seconds and performs one rebuild per batch. The rebuild lists every
object, pairs keys with the same base and SigMF suffixes, reads the metadata,
derives byte and sample counts, renders any missing spectrogram thumbnail (see
below), and replaces the bucket's `index.json`. A 09:00
UTC daily cron provides a fallback, and its authenticated `POST /rebuild`
endpoint performs the same job on demand.

**Only `.sigmf-data` and `.sigmf-meta` are wired to that queue**, one
notification rule each, so a metadata correction rebuilds the catalog on its own
but anything else written to the bucket — a thumbnail, above all — does not, and
reaches the catalog through the next rebuild of any kind. To see the rules:

```bash
npx wrangler r2 bucket notification list gnuradio-wasm-recordings
```

The editor fetches that live index with `cache: no-store`, then constructs both
object URLs from each base key. A row's **View** action opens the recording
alone, **Add** drops a GR World Recording (plus an IShort To Complex for `ci16`)
on the canvas, and **Details** reveals the permanent key, full metadata,
downloads and the copy-link action.

Graham uses that same source of truth through `list_recordings` and
fetches a selected recording's `.sigmf-meta` through
`get_recording_metadata`. The latter pages captures and annotations separately,
returning the first 10 of each by default, because neither SigMF array has a
specified maximum length. See [docs/graham.md](graham.md) for the tool
contract and token bounds.

## How the palette organizes hundreds of recordings

The **Signal Recordings** palette tab opens on **category tiles**, not a list.
(The tab is named for what it holds, not the container format: every recording
here is still SigMF, and the blocks, files and indexer all keep that name.) Clicking one drills into
it; typing in the search box leaves the hierarchy entirely. Three views, one
render, in [`editor/src/recording-palette.ts`](../editor/src/recording-palette.ts),
over the rules in
[`editor/src/recording-taxonomy.ts`](../editor/src/recording-taxonomy.ts).

- **The second level is chosen, not fixed.** No single split serves a
  95-recording category and a 3-recording one, so `splitRecordings()` scores
  every candidate facet — collection, protocol, modulation, band, format, tried
  and tie-broken in that order — against the contents of the category actually
  opened, and takes the winner. Against the live catalog that puts CTF / Puzzle
  under its three GRCon events and Satellite under FSK / BPSK / AFSK, with no
  special case for either.
- **Not splitting is a real outcome.** The guards are `MIN_TO_SPLIT` (8),
  `MIN_PER_GROUP` (3), a 75% ceiling on any one group and a 60% coverage floor.
  Each was earned: without the size ones, four Maritime recordings split into
  three headings holding one card each, which reads as structure while carrying
  none. A category no facet fits renders as a flat gallery, and most of them do.
- **The refine chips are the runner-up facet.** The axis that was the second
  best way to organize a category is exactly the one worth offering as a filter
  once the best one is already the headings. Chips are computed from the whole
  category and cached per category, so using one cannot make the others vanish;
  the split is then recomputed over what survives, so refining to one band still
  shows that band organized by the category's own axis.
- **Search is global from wherever the reader is standing.** The drill-down is
  for browsing when you do not know what you want; search is for when you do,
  and the tree must never get in the second one's way. With a category open, its
  own matches lead and the rest appear under *Elsewhere in the catalog* — never
  hidden. The haystack is precomputed per recording rather than rebuilt inside
  the filter, which it used to be once per recording *per search term*.
- **One grid serves both widths.** `.rec-grid` is
  `repeat(auto-fill, minmax(240px, 1fr))`, so in the 460px palette it resolves to
  a single column and reads as the old list did, and any wider surface gets a
  gallery with no second implementation to keep in step. A container query
  stacks the card below 330px of *cell* width, because the 150px action column
  would otherwise leave the facts line no room.

### Spectrogram thumbnails

A catalog of signals that shows no signal is the thing browsing most obviously
lacked, so every recording carries a small waterfall rendered by
[`workers/sigmf-indexer/src/thumbnail.js`](../workers/sigmf-indexer/src/thumbnail.js)
and stored beside the samples at `thumbs/<base key>.png`. The indexer sets
`thumbnail: true` when it sees that object in the listing it already walks, the
catalog derives the URL from the base key, and the card renders a full-width
44px strip above its title. Roughly 10 KB each, 128x128.

```bash
node scripts/make-recording-thumbnails.mjs --out /tmp/thumbs --limit 6  # look first
node scripts/make-recording-thumbnails.mjs --upload                     # publish
node scripts/make-recording-thumbnails.mjs --upload --force             # redo all
```

**The indexer renders them.** Every rebuild finds the recordings with no
`thumbs/<base key>.png` in the listing it already walked, renders up to
`THUMBNAILS_PER_REBUILD` (20) of them from the production data object, and
flags them in the same `index.json` — so a recording gets its picture with its
first catalog entry, whether it arrived by triage approval, by hand, or by
script. The cap keeps a bulk upload from making one rebuild long; the rest are
picked up by the rebuilds after it. A failed render is logged and never fails
the rebuild, and is simply tried again next time. Recordings it cannot draw —
an unsupported or big-endian datatype, or shorter than one FFT frame — are
skipped without a read.

The script shares that renderer and is for what the indexer will not do on its
own: `--force` re-renders after a rendering change, and `--out` writes PNGs
locally to look at first.

Four things about it are load-bearing, and each was arrived at by looking at the
output rather than by reasoning about it:

- **It samples across the whole recording, not the head.** Eight seek points,
  eight rows each, is about 512 KB and eight Range requests. One head read would
  be a single request and would represent a 4 GB capture by its first fraction of
  a second.
- **Each row averages four FFTs.** A single 256-point FFT of noise has enormous
  variance, which renders as speckle that buries a weak signal *and* defeats
  PNG's compression. Averaging four flattened the floor and took the average file
  from 15 KB to 9 KB at the same time.
- **The noise floor is the median, and the range never narrows below 25 dB.**
  Most recordings are mostly noise, so putting the median at black is what makes
  a signal look like a signal. The floor on the range matters just as much: a
  recording with nothing in it has a median-to-peak spread of a few dB, and a
  plain percentile stretch amplified that into a full-brightness field of static
  — the emptiest recordings were the loudest thumbnails.
- **A real-valued recording shows only its positive half.** Widening it to I/Q
  with Q = 0 (as the viewer does) makes the spectrum Hermitian, so the negative
  half is the mirror of the positive one and drawing it would spend half the
  pixels saying the same thing twice. The freed bins go into a longer FFT
  instead — 256 points against a complex recording's 128 — so a real recording
  gets *twice* the frequency resolution rather than half a picture, and it costs
  the same bytes either way, since a real sample is half a complex one. Complex
  spectra are fftshifted with DC in the middle; real ones run DC at the left to
  Nyquist at the right.

The PNG encoder is written by hand — indexed 8-bit, `CompressionStream('deflate')`
so it runs in the Worker and in Node alike, about 60 lines —
because the alternative was a dependency that would produce a larger file.

**The `<img>` must carry `crossOrigin = 'anonymous'`, set before `src`.** The
editor is served cross-origin-isolated so `SharedArrayBuffer` works, and COEP
`require-corp` discards every cross-origin subresource that is neither
CORS-fetched nor marked `Cross-Origin-Resource-Policy` by its host. The bucket
already allows these origins, so asking for CORS is the whole fix — but without
it the object returns `200`, the browser throws the response away, and `onerror`
fires. From the call site that is indistinguishable from a missing thumbnail,
which is exactly how it presented.
Thumbnails are not `.sigmf-*` objects, so writing them fires no index rebuild —
which is what keeps the indexer's own writes from triggering another rebuild,
and also why a `--force` re-render reaches the catalog only on the next one.

Three populations hide in what a centre frequency alone would call unknown, and
`recordingBandOf()` keeps them apart. A real-valued recording is a receiver's
audio output and has no RF centre to report, which is an answer —
`Baseband / audio`. A complex recording with no `core:frequency` is an RF
capture whose metadata is incomplete, which is a gap to fill rather than a
bucket to browse, so it returns null and is left out of the facet instead of
being filed beside genuine audio.

The copied URL uses `#recording=<base key>` — the same base key the index calls
`base_filename`, and the same one the block stores, so a link is readable and
survives a re-index. View and Link remain available when the datatype has no
block representation; only Add is disabled. `server.mjs`,
`scripts/assemble-site.mjs`, and Cloudflare Pages never build or serve a
recording manifest, and no recording is ever checked into this repository.

The indexer uses standard SigMF fields wherever they exist: `core:description`,
`core:author`, `core:sample_rate`, the first capture's `core:frequency` and
`core:datetime`, and annotation `core:label` values. It additionally recognizes
this optional catalog extension in the global object:

```json
{
  "core:extensions": [
    { "name": "grworld", "version": "1.0.0", "optional": true }
  ],
  "grworld:title": "AO-73 telemetry pass",
  "grworld:category": "Satellite",
  "grworld:collection": "Daniel Estévez satellite recordings",
  "grworld:tags": ["BPSK", "telemetry", "amateur-radio"]
}
```

`grworld:title` is the display title (the basename is its fallback),
`grworld:category` is the one root browse group, `grworld:collection` is the
named group it is sectioned under, and `grworld:tags` is the many-valued
discovery vocabulary. All four are optional, the indexer removes empty and
duplicate tags, and older metadata remains fully usable. The category
vocabulary is `RECORDING_CATEGORIES` in `recording-taxonomy.ts`; prefer one of
those values over a spelling variant, and add a value there rather than
inventing one per recording.

**Every one of these is data, never an object path.** The palette falls back to
the key prefix when `grworld:collection` is absent, but the prefix is only the
fallback: grouping off the storage layout would mean moving an object re-files
it in the catalog *and* changes its permanent key. A recording that declares its
own collection can be moved in the bucket without being re-filed. A recording
with no collection at all is **Standalone uploads**.

### Filling in the catalog fields after an upload

[`scripts/backfill-recording-metadata.mjs`](../scripts/backfill-recording-metadata.mjs)
proposes these fields for every hosted recording. The rules are not in that
script — it bundles `recording-taxonomy.ts`, the same module the palette browses
with, so what it writes is exactly what the palette already infers. Running it
therefore changes no grouping anywhere; it moves each answer from a guess made
in the browser to a fact recorded in the bucket, after which the fallback never
runs for that recording again and a human can correct it in one place.

**This is a publishing step, not a one-off migration.** It skips any field a
recording already declares, so a recording that has been through it drops out
entirely and re-running touches only what is new. Upload a recording, run this,
correct anything it guessed wrong. Without it a new upload still browses
correctly — the palette derives it — but nothing in the bucket says so, and
correcting a wrong guess means hand-authoring the whole `grworld:` block and its
`core:extensions` entry.

`mergeProposal()` is the function that decides what production metadata keeps,
and `editor/test/recordings.test.mjs` pins its rules: never overwrite a declared
field, never mutate the object being written out as the backup, never append the
extension entry twice, and report no change when there is nothing to add.

```bash
node scripts/backfill-recording-metadata.mjs                    # review, writes nothing
node scripts/backfill-recording-metadata.mjs --out p.json       # the full proposal
node scripts/backfill-recording-metadata.mjs --apply --limit 3  # a trial batch
node scripts/backfill-recording-metadata.mjs --apply            # all of them
```

`--apply` writes through `wrangler r2 object put` and the `wrangler login`
session, so it needs no access keys and adds no AWS SDK to a repository that has
none. Contrary to the note under "CORS is a manual step", wrangler **v4** runs
these object commands fine on Node 20; only the older `r2 bucket cors`
invocation is pinned to v3.

Three things make it safe to run:

- it never removes or overwrites a field a recording already declares, so a
  hand-curated recording is left alone and re-running is idempotent;
- it re-reads each `.sigmf-meta` from the bucket immediately before writing —
  the index is a cache, and an edit made since it was built has to survive;
- every original is saved under `--backup` (a timestamped directory by default)
  before being replaced. **R2 has no undo**: that directory is the undo, and the
  script prints the loop that restores from it.

Start with `--limit 3`, refresh the palette, then run the rest.

Note which source each half reads. Proposals come from `index.json`, which is a
cache and can lag a recent upload; every **write** re-reads the live
`.sigmf-meta` first. So a dry run against a stale index over-reports what it will
do, and the apply still writes only what is genuinely missing.

It also fills `core:datetime` from the event date for the collections listed in
`COLLECTION_DATETIMES`, which is what makes the **Newest** sort work at all —
most recordings here carry no capture time. Only collections whose date is
genuinely known are listed. Anything else stays undated on purpose: a
confidently wrong timestamp sorts wrong forever and nothing downstream can tell
it from a real one.

To publish a recording, upload both matching objects directly to R2 using the
dashboard, the S3-compatible API, rclone, or another R2 client. The event batch
normally refreshes the index within about one minute; the daily and manual paths
remain fallbacks. Collection prefixes are part of the base key:
`estevez/ao73.sigmf-data` pairs with `estevez/ao73.sigmf-meta`. No checkout,
commit, editor rebuild, or Pages deploy is part of this workflow.

### CORS is a manual step

Keep [`scripts/r2-cors.json`](../scripts/r2-cors.json) applied to the bucket.
Committing the file changes nothing, and no workflow applies it:

```bash
# Node 20 cannot run wrangler v4. Needs a token with Workers R2 Storage: Edit,
# which the CI Pages token deliberately does not have -- `wrangler login` is the
# easy path. `set` REPLACES the whole policy, so diff `list` against the file
# first: an origin added through the dashboard and never committed back is
# dropped silently.
npx wrangler@3 r2 bucket cors list gnuradio-wasm-recordings
npx wrangler@3 r2 bucket cors set  gnuradio-wasm-recordings --file scripts/r2-cors.json
```

It allows the production origins, `https://*.gnuradio-world-previews.pages.dev`
(every PR preview) and `http://localhost:8090`, permits GET/HEAD and Range
requests, and exposes `Content-Length`/`Content-Range`. Local testing must use
`http://localhost:8090/`, matching that exact allowed origin. An origin missing
from this list is the one failure that looks like a working build: the editor
loads and flowgraphs run, and only the Recordings palette, GR World Recording's
range reads and recording tabs fail, as CORS errors in the console pane.

## Recording tabs

Every block with something to show — a GR World Recording, or a File Source
bound to a local file — gets its own workspace tab holding the recording view for
it, added when a recording is clicked in the palette, when an example that
references one is opened, or when a file is picked with Properties → Browse. A
Public HTTP Recording gets none: raw bytes at a URL are not a SigMF recording,
and nothing here knows how to describe them. A recording can also be viewed *without* being put on the canvas at all,
which is the one kind of tab no block owns. Each tab is an `<iframe>` on the
viewer at `/recording/`, driven through its base64url URL route
(`recordingViewUrl()` in `editor/src/recording-catalog.ts` builds it). The tab
state and lazy viewer lifecycle live in `editor/src/recording-tabs.ts`; the
palette cards live separately in `editor/src/recording-palette.ts`. The rules that keep it
working:

- **The tab set is derived state.** `syncRecordingTabs()` rebuilds it from the
  editor graph state at the end of every canvas render, so no mutation path has to remember to
  update it, and nothing about a tab reaches the `.grc`. It must stay synchronous
  and network-free: a remote tab's label comes from the block's own recording
  key, not from the R2 recording index.
- **A pinned tab is the exception**, and the only one. The Recordings palette's
  **View** control and the `#recording=<base key>` link both open a recording
  view for a recording nothing on the canvas refers to, so `openRecordingPreview()`
  sets `pinned` and the sync destroys only unpinned tabs it no longer wants. Such
  a tab carries a `×`, shown exactly while no block owns its recording —
  the tab bar is `.workspace-tab-group`, a tab button plus that sibling button,
  because a `<button>` cannot contain one. Both origins key the tab by the same
  `/recordings/...` path `recordingSourceFor()` derives from a GR World Recording, so
  adding the block for a previewed recording *adopts* its tab (the `×` disappears)
  rather than opening a second one, and deleting the block hands it back.
- **`#recording=` composes with `#example=` rather than replacing it.** The
  fragment names two independent things — the flowgraph on the canvas and a
  recording open beside it — so `setUrlFragment()` rewrites one key at a time over
  a whitelist (the one-shot `#fg=`/`#duplicate=` keys are consumed and dropped
  before it runs), and `openRecordingFromUrl()` runs after `loadFlowgraphFromUrl()`
  and reports separately whether it opened anything. A link naming only a
  recording therefore leaves the canvas empty instead of loading the default
  example. Recording keys keep their `/` literal (`encodeRecordingPath`, not
  `URLSearchParams.toString()`) so a copied link stays readable.
- **The iframe is created on first activation, never at sync time.** That defers
  both the viewer bundle (later tabs hit the HTTP cache) and the recording's
  samples. Once created it is kept, so revisiting a tab refetches nothing.
- **Inactive recording panes hide with `visibility:hidden`, not the `hidden`
  attribute.** `display:none` collapses an iframe to zero size, and the viewer sizes
  its spectrogram off the window it is in; it would come back sized for nothing.
  Panels are also never re-inserted into the DOM when tabs reorder — moving an
  iframe reloads the document inside it — so only the buttons are reordered.
- **A SigMF Source's tab uses the recording's real metadata.** It is the only
  local source that has any, so its tab is handed the actual `.sigmf-meta` text
  rather than a synthesized one, and shows the recording's genuine sample rate,
  centre frequency and — uniquely — its own annotation boxes on the spectrogram.
  Everything below applies to a File Source, which has no metadata to show.
- **A local file has no SigMF metadata**, so `synthesizedSigmfMeta()` writes a
  minimal one from the File Source: datatype from its `type` param (a `short`
  or `byte` source whose only sink is an interleaved-to-complex converter is
  `ci16_le`/`ci8`, the chain the recordings tab builds), sample rate from the
  flowgraph's `samp_rate` when it is numeric, and the sample count from the
  file size. Both it and the file itself are handed over as `blob:` URLs, which
  Chrome answers with `206`/`Content-Range` exactly like an HTTP recording, so a
  multi-gigabyte local file is still read in bounded pieces. The pane labels the
  metadata as inferred.
- **Real-valued recordings** (SigMF's `r*` datatypes — an `rf32_le` File Source
  of type `float`, an `ri16_le` one of type `short`, and so on) are supported by
  widening each sample to the interleaved I/Q the rest of the viewer works on,
  with Q = 0, in `convertToFloat32()`. That is deliberately the *only* place the
  difference lives: the FFT of a signal with no imaginary part is
  Hermitian-symmetric, so the spectrogram and frequency plot show the negative
  half mirroring the positive one — which is exactly what a real recording should
  look like — with no changes to either. `dataTypeToBytesPerIQSample()` is the
  other half: a real sample is one component, not two, so `ri16_le` is 2 bytes
  where `ci16_le` is 4, and every byte offset, sample count and range read
  follows from it. The Time plot drops its Q trace and labels the remaining one
  "Real", and the IQ plot says why every point is on the I axis — unless the
  frequency shift is on, which mixes a real signal down to a genuinely complex
  one and makes both meaningful again.
- **Big-endian recordings remain viewable.** Multi-byte `_be` components are
  read through `DataView` with explicit byte order; `_le` keeps the typed-array
  fast path. They still cannot be added as a GNU Radio source block, whose
  stream item layout is native little-endian, but View must not silently show
  byte-swapped samples.
- **Downloaded selections are normalized to `cf32_le`.** The viewer has already
  widened and normalized every supported input to interleaved float I/Q, so the
  selected `.sigmf-data` writes those floats explicitly little-endian and its
  metadata declares that representation. Captures and annotations are clipped
  and rebased to the selected half-open sample range; hashes, origins and other
  whole-file claims are removed.

## Viewer styling

- **Under 768px the settings stack below the plot instead of beside it.** That
  is tailwind's `md`, and it is written in two places that have to agree: the
  `md:` flex-direction variants in `recording-view.tsx` and `sidebar.tsx`, and
  `NARROW_LAYOUT_WIDTH` in `utils/constants.ts`, which the spectrogram sizing
  reads because it is computed in JS where a media query is out of reach.
  Stacked, the plot is no longer sharing width with a 256px settings column —
  subtracting the wide layout's 430px would leave it a *negative* width on a
  390px screen — and its 650px minimum height would push every control below the
  fold, so `MIN_STACKED_SPECTROGRAM_HEIGHT` applies instead. The order is
  `flex-col-reverse`: source order stays settings-first, so the plot chooser at
  the top of the settings pane still sits directly under the plot it chooses.
  This is the only breakpoint the viewer may have, as the editor has exactly one
  of its own.
- **The viewer has exactly one text size**: the editor's own chrome font,
  system-ui at 13px. The rules are the un-layered block at the top of
  [`editor/src/recording/features/ui/styles/tailwind_index.css`](../editor/src/recording/features/ui/styles/tailwind_index.css)
  — un-layered because daisyUI hard-codes a font-size on `.input`, `.label-text`,
  `.btn`, `.tab`, `.menu` and `.table` from the components layer, which any
  `@layer base` rule loses to. Size is set on `body` in px and never on `:root`,
  so tailwind's rem-based spacing and widths (the sidebar's `w-64`, and the px
  offsets in `recording-view.tsx` hand-tuned against it) stay put. Text drawn on
  a canvas inherits none of that, so the konva labels (rulers, selectors,
  annotations) and `CanvasPlot`'s axes read `APP_FONT_FAMILY`/`APP_FONT_SIZE`
  from [`editor/src/recording/utils/constants.ts`](../editor/src/recording/utils/constants.ts)
  instead. Prefer those over a new `text-*` utility.
- **The viewer's colors are the editor's, not IQEngine's.** The daisyUI theme in
  [`editor/tailwind.config.cjs`](../editor/tailwind.config.cjs) maps every token onto
  a color taken from `editor/index.html`, plus an `extend.colors` set — `field`,
  `line`, `raised`, `selected`, `muted` — for the chrome colors daisyUI has no
  token for. Style with those tokens rather than a literal hex, and if the
  editor's chrome changes, change them here too. Two places CSS cannot reach need
  the values spelled out: `CanvasPlot`'s theme constants and colorway, and the
  konva chrome (rulers, the minimap scrollbar) which reads `APP_TEXT_COLOR` and
  friends from `utils/constants.ts`. Konva overlays drawn *on the spectrogram* —
  annotation boxes, the freq/time cursors — keep their high-contrast
  white/red/blue instead, because they sit over an arbitrary colormap.
- **Rows are fetched by a loader that never throws progress away, in reads
  planned by bytes.** Upstream put the rows the spectrogram wanted into a
  react-query key and fetched every contiguous run as one range request. That
  is one request per screen at 1x — and one per *row* at any Zoom Out Level
  above it, where the rows are strided: hundreds of ~4 KB round trips to R2 at
  the ~20/s the browser's per-host connections allow, aborted and restarted
  from zero by every wheel tick, so a zoomed-out view never filled.
  [`editor/src/recording/api/iqdata/row-loader.ts`](../editor/src/recording/api/iqdata/row-loader.ts)
  replaces the query: `useGetIQData` hands it the wanted rows (visible first,
  then padding), it keeps `IQ_MAX_CONCURRENT_READS` reads in flight, merges each
  into the `rawiqdata` cache as it lands, and a changed list only changes what
  is planned next. `planIQReads` in `utils/group.ts` does the planning: rows
  closer than `IQ_READ_MERGE_GAP_BYTES` are one read with the rows between
  sliced away, no read exceeds `IQ_MAX_READ_BYTES`, and reads keep the caller's
  priority order. The constants' comment records the measurements behind them.
  Tuning the gap is a bandwidth trade: a screen at zoom level 2 on a 200 MB
  recording is ~40 MB of reads, where per-row fetching would be ~3 MB and a
  minute.
- **The Time/Frequency/IQ tabs draw on a plain 2D canvas, not plotly.** Upstream
  uses `react-plotly.js`, which is ~4.7 MB — several times the rest of the viewer
  — for one trace type, and its size is why upstream loads those three tabs
  lazily. [`editor/src/recording/features/ui/canvas-plot/CanvasPlot.tsx`](../editor/src/recording/features/ui/canvas-plot/CanvasPlot.tsx)
  replaces it: same theme, ticks, hover readout, mode bar, legend and range
  slider, plus pan/wheel-zoom/double-click-autoscale and plotly's `uirevision`
  rule (new data re-autoranges only while the reader has not zoomed). Dense
  traces use min/max decimation, one vertical segment per pixel column, which is
  what keeps the Time tab's ~650k points per trace at a few ms a frame. It is
  repo-owned code, so it is the one file under `src/recording/` that has no
  upstream counterpart to diff against.

## Community recording submissions

`/contribute-recording/` is a separate Vite entry for anonymous, multi-recording
SigMF uploads. It pairs files by their base name immediately and validates JSON,
SigMF structure, datatype, sample alignment, file limits, and the combined
submission limit before it asks the backend for an upload capability. Large
data files are split into 16 MiB R2 multipart parts with three concurrent
requests, retry handling, per-recording progress, overall progress, and a
cancel path. `.sigmf-meta` objects use ordinary bounded PUT requests.

Completed uploads appear at `/recordings/triage/`. That listing is public by
design and reads only ready D1 rows; upload capabilities and contact fields are
private. The ordinary Signal Recordings palette and GR World Recording property
dropdown still read only the production bucket's `index.json`, so triage items
cannot leak into normal discovery.

Each triage recording has a reviewer-oriented **Test in GNU Radio World** link.
It opens `/#triage=<recording UUID>`, fetches that one public triage descriptor,
and adds an ordinary GR World Recording block to a fresh canvas. The block saves
an opaque `triage/<submission>/<recording>/<base>` key. `resolveRemoteRecording`
recognizes that shape and fetches the descriptor by UUID when the flowgraph is
run, its recording tab is opened, its properties are shown, or an autosaved
canvas is restored. The current triage value remains visible in Properties but
is never added to the dropdown choices.

The backend is [`workers/sigmf-upload/`](../workers/sigmf-upload/). It owns a
separate triage R2 bucket and a D1 database for upload state, public provenance,
private contact information, and immutable review events. It repeats every
client-side validation, uses random bearer capabilities only during upload, and
expires incomplete and unreviewed data on a scheduled cleanup. Approval copies
each data object and then its metadata object to the production R2 bucket; the
existing bucket notification/indexer publishes it, thumbnail included, without a
site rebuild. Rejection and expiration remove the triage
objects.

The copy runs inside the reviewer's approve request, so an approval cut off
partway (a dropped connection, a killed request) never reaches the code that
returns the submission to `ready`, and it stays `approving` — a state the public
list and the cleanup both ignore. Reviewer mode lists those submissions first,
with a notice and Approve only: approving again with the same production keys
is safe, because `copyIfNeeded` accepts objects this submission already copied,
and rejecting is refused since some may already be public.

Admin APIs are served through a second hostname protected by Cloudflare Access.
The Worker independently verifies Access's JWT signature, issuer, audience,
expiry, and reviewer email allowlist before returning contact information or
allowing an approval/rejection. Provisioning, Access configuration, retention,
and deployment commands live in
[`workers/sigmf-upload/README.md`](../workers/sigmf-upload/README.md).
