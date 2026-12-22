# Toolchain, build workflow, and the module split

Everything needed to go from a fresh machine to a built stack, plus the build
invariants that make the WASM link work. [AGENTS.md](../AGENTS.md) keeps only the
short version — the environment block and the incremental rebuild commands.

## Toolchain and prerequisites

Supported baseline: Ubuntu 24.04. The repo can live anywhere — `deps/env.sh`, the
Qwt config, and the runner/qtgui `CMakeLists.txt` derive the repository root from
their own locations, while `$GR` selects the GNU Radio source submodule (CI sets
it explicitly). Only Qt is assumed to be under `~/Qt`; adjust the `QT_*`
variables if yours differs.

Userspace (no sudo) requirements:

- **emsdk 3.1.70** (matches Qt 6.9).
- **Qt 6.9.1 for WebAssembly (multithread) + host tools**, via `aqtinstall`.
- **Node ≥ 20** (for the editor build and the dev server; Ubuntu 24 ships 18).
- Locked npm packages under both `editor/` and `runner/`; the runner package
  supplies browser GUI assets such as MapLibre rather than executable build code.
- Dependency sources fetched under `deps/src/` (VOLK 3.1.2, Boost 1.83, spdlog
  1.12, GMP 6.3, FFTW 3.3.10, libosmocore 1.14.2, Qwt 6.3, CRCpp 1.2.2,
  libusb 1.0.30, UHD 4.10.0.0, and pinned turbofec).

System packages and toolchains on a fresh machine:

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build git curl \
  python3 python3-venv python3-pip pipx autoconf automake libtool pkg-config \
  bzip2 xz-utils

# Node 20 (Ubuntu 24 ships 18; the editor build needs >= 20)
curl -fsSL https://deb.nodesource.com/setup_20.x | sudo -E bash -
sudo apt-get install -y nodejs

# Emscripten 3.1.70 (matches Qt 6.9)
git clone https://github.com/emscripten-core/emsdk.git ~/emsdk
~/emsdk/emsdk install 3.1.70 && ~/emsdk/emsdk activate 3.1.70

# Qt 6.9.1: host tools + threaded WebAssembly, into ~/Qt
pipx install aqtinstall
aqt install-qt linux desktop 6.9.1 linux_gcc_64      -O ~/Qt
aqt install-qt all_os wasm    6.9.1 wasm_multithread -O ~/Qt
```

**Environment — re-run in every new shell:**

```bash
cd /path/to/gnuradio-world
source deps/env.sh                            # activates emsdk, exports $SYSROOT
export GR="$PWD/gnuradio"
export QT_HOST=~/Qt/6.9.1/gcc_64
export QT_WASM=~/Qt/6.9.1/wasm_multithread
# Optional build-time override; Vite otherwise defaults to
# https://recordings.gnuradioworld.com for the recording bucket.
export VITE_RECORDINGS_R2_BASE=https://recordings.gnuradioworld.com
```

## 1. Fetch and cross-build the C++ dependencies → `sysroot/`

Two scripts; versions are pinned in `fetch-deps.sh` and nowhere else. Both are
idempotent, so re-running after a failure is cheap. `build-deps.sh` installs the
shared runner dependencies (spdlog, VOLK, Boost, FFTW in both precisions, GMP,
libosmocore, Qwt), then libusb and UHD. The DroneID side module compiles the fetched
turbofec C sources and header-only CRCpp directly, so those two need no separate
install step.

```bash
bash deps/fetch-deps.sh         # -> deps/src/   (skips what is present)
bash deps/build-deps.sh         # -> sysroot/    (needs QT_HOST + QT_WASM)
bash deps/fetch-pyodide.sh      # -> pyodide/    (optional; ~30 MB)
bash deps/fetch-usrp-images.sh  # -> deps/usrp-images/  (optional; ~14 MB)
```

`fetch-pyodide.sh` is separate and optional: nothing in the C++ build needs it,
and a tree without it builds and runs fine — only a flowgraph containing an
Embedded Python Block notices, and its tests skip with a message. See
[embedded-python.md](embedded-python.md).

Every tarball `fetch-deps.sh` downloads lists **alternate mirrors after its
preferred URL**, tried in order, because SourceForge and ftp.gnu.org both
throttle and drop CI runners — ftp.gnu.org refusing connections outright is what
broke the dependency build once already, and GMP now goes to GNU's
`ftpmirror.gnu.org` redirector first for that reason. Add mirrors as extra
arguments after the tar flags; they must unpack to the same directory name.
`DEPS_MIRROR=https://host/path` bypasses the whole list and pulls every tarball
from a host you control (files keep their upstream basenames).
`SYSROOT=/tmp/scratch bash deps/build-deps.sh` builds into a throwaway prefix,
which is how to test a change to the recipe without risking a working tree.

### libusb and UHD (the USRP B2xx Source)

These two are built last and exist for one block. They are pinned **as a pair**:
UHD's B2xx support is matched to firmware and FPGA images published for the same
release, and `deps/fetch-usrp-images.sh` verifies those images against the SHA-256
manifest shipped inside the UHD tarball. Bumping one without the other is how a
board ends up running a mismatched bitstream.

Five patches in `deps/patches/` are applied by `fetch-deps.sh`. The three runtime
correctness fixes prevent a hang, a corrupt receive stream, and a WebAssembly
function-signature trap during device initialisation:

| patch | what it fixes |
|-------|---------------|
| `libusb-emscripten-cancel-transfer.patch` | `cancel_transfer` is a no-op in the WebUSB backend, so a read on an endpoint with no data never times out. Cancelled reads are completed and *orphaned* for the next reader rather than dropped. |
| `libusb-emscripten-usb-thread.patch` | WebUSB transfers otherwise run on the browser main thread and compete with Qt plotting, limiting sustained receive throughput. |
| `uhd-frame-sized-endpoint-flush.patch` | UHD drains its receive endpoint with 512-byte reads while frames are 8176 bytes; the final, cancelled read truncates the first frame of the next stream. |
| `uhd-emscripten-direct-clock.patch` | Boost's microsecond clock calls `localtime_r` through a function pointer whose MAIN_MODULE/SIDE_MODULE wrapper has a different wasm signature. UHD logging uses a direct conversion so device discovery does not trap. |
| `uhd-no-static-package-export.patch` | `install(EXPORT uhdTargets)` fails to generate in a static build. Nothing here uses `find_package(UHD)`. |

Two build flags are load-bearing and fail silently if dropped:

- **UHD must be compiled with `-fexceptions`.** Emscripten disables exception
  catching by default, which makes every `try`/`catch` inside UHD inert; a bad
  parameter then escapes as an opaque trap instead of a message. Same rule as the
  rest of the tree — see "Exception catching is a compile-time flag" below.
- **Whatever links `libuhd.a` must use `-Wl,--whole-archive`.** UHD registers its
  device finders through static initializers that nothing references, so without
  it the link succeeds and `uhd::device::find()` reports no devices for ever.

`ENABLE_STATIC_LIBS` stays **OFF**: it is a separate "also build `uhd_static`" path
that is broken off-MSVC (it links `Boost::system`, which UHD never asks
`find_package` for). `BUILD_SHARED_LIBS=OFF` already makes the normal target static.

UHD also needs Boost **filesystem** and **serialization**, which is why they are in
the `b2` line alongside the components GNU Radio uses.

The images are runtime assets, not build inputs: nothing links them, and a
flowgraph only fetches them when it contains a real (non-`fake`) B2xx block. They
stay out of git and out of `sysroot/`, under the git-ignored `deps/usrp-images/`.

They are **served from this origin**, beside `runner.html`, rather than from the
recordings bucket — `runner/CMakeLists.txt` copies them into `runner/build/uhd-images/`
for the dev server and `scripts/assemble-site.mjs` puts them at
`runner/build/uhd-images/` in the deploy, which is where the runner looks because it
fetches them relative to its own URL. Same origin means no CORS policy to keep in
step, no bucket credentials in CI, and one source of truth for the UHD pin:
`deps/fetch-usrp-images.sh` verifies every archive against the manifest inside the
pinned UHD tarball. The cost is ~14 MB on the deploy, and every file is far below
Pages' 25 MiB per-file limit — `runner.wasm`, at ~23 MB, is the one that is close.

A tree that never ran the fetch script deploys without them, exactly as it does
without Pyodide; a real USRP then reports that its images are missing instead of
the site failing to assemble.

## 2. Build GNU Radio and the WASM apps

```bash
# GR C++ modules: no Python, static, emulated (software) double-mapped vmcircbuf.
# -fPIC is required for the MAIN_MODULE/SIDE_MODULE dynamic linking (see below);
# -fexceptions keeps GR's own try/catch alive under Emscripten (see below).
# ENABLE_DEFAULT=OFF also disables gnuradio-runtime, so it has to be re-enabled
# explicitly -- without it every component fails its dependency check with
# "user force-enabled gr-blocks but configuration checked failed".
emcmake cmake -S "$GR" -B gr/build-gr -GNinja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-pthread -fPIC -fexceptions" -DCMAKE_C_FLAGS="-pthread -fPIC" \
  -DCMAKE_INSTALL_PREFIX="$SYSROOT" -DCMAKE_PREFIX_PATH="$SYSROOT" -DCMAKE_FIND_ROOT_PATH="$SYSROOT" \
  -DENABLE_DEFAULT=OFF -DENABLE_PYTHON=OFF -DENABLE_GR_QTGUI=OFF -DENABLE_GR_AUDIO=OFF \
  -DENABLE_GNURADIO_RUNTIME=ON \
  -DENABLE_GR_ANALOG=ON -DENABLE_GR_BLOCKS=ON -DENABLE_GR_DIGITAL=ON \
  -DENABLE_GR_FFT=ON -DENABLE_GR_FILTER=ON -DENABLE_GR_FEC=ON -DENABLE_GR_DTV=ON \
  -DENABLE_GR_NETWORK=ON -DENABLE_GR_PDU=ON -DENABLE_GR_VOCODER=ON \
  -DENABLE_GR_CHANNELS=ON \
  -DCMAKE_DISABLE_FIND_PACKAGE_libunwind=ON
cmake --build gr/build-gr

# Regenerate direct C++ factories and the matching editor palette.
python3 runner/gen_registry.py
python3 editor/gen/gen_blocklib.py editor/public/blocks.json

# Install pinned browser packages used by the runner and editor.
(cd runner && npm ci)
(cd editor && npm ci)

# gr-qtgui sinks → runner (links core + emits per-category side modules) → editor
(cd qtgui  && "$QT_WASM/bin/qt-cmake" -S . -B build -GNinja -DQT_HOST_PATH="$QT_HOST" -DCMAKE_CXX_FLAGS="-pthread -fPIC" && cmake --build build)
(cd runner && "$QT_WASM/bin/qt-cmake" -S . -B build -GNinja -DQT_HOST_PATH="$QT_HOST" -DCMAKE_BUILD_TYPE=Release && cmake --build build)
(cd editor && npm run build)

# The editor build also emits /recording/index.html and its lazy viewer bundle;
# there is no separate IQEngine checkout or build.
```

> **Optimized vs. dev build.** `-DCMAKE_BUILD_TYPE=Release` runs the link-time
> `wasm-opt -Oz` pass on the core module (~100 MB → ~18 MB); the side modules are
> always built `-Oz`. Omit `-DCMAKE_BUILD_TYPE=Release` for a fast, unoptimized
> core when iterating (each optimized link adds ~1 min). Switching build type is a
> reconfigure, so re-run the `qt-cmake` line when you change it.

## Build invariants to preserve

- GNU Radio is built static, without Python or gr-audio/gr-qtgui. The browser's
  selected upstream Qt 6 sinks are built separately in `qtgui/` because the
  integrated gr-qtgui target still requires Python libraries; gr-audio's two blocks are
  rebuilt on Web Audio in `blocks/src/browser_audio.cpp` — see
  [audio.md](audio.md).
- `ENABLE_DEFAULT=OFF` also disables the runtime, so `ENABLE_GNURADIO_RUNTIME=ON`
  must be explicit.
- All GNU Radio, runner, and side-module objects need `-pthread -fPIC`.
- Compile all of them with `-fexceptions`; setting it only at link time does not
  preserve C++ catch blocks under Emscripten. Emscripten drops landing pads
  unless `-fexceptions` (≡ `-sNO_DISABLE_EXCEPTION_CATCHING`) is on the *compile*
  line — having it only at link makes every `try`/`catch` in that object inert, so
  a bad block parameter escapes as an opaque `Uncaught <pointer>` that kills the
  runtime instead of surfacing as `RUNNER_FAIL: <message>`. Everything is compiled
  with it: the runner target, the side modules, and the `build-gr` GR libraries
  (so GR's `thread_body_wrapper` catches an exception thrown from a block's
  `work()` and logs it instead of killing the worker).
- Disable `libunwind`; the WASM runtime uses `vmcircbuf_emulated`. See
  [double-mapped-buffer.md](double-mapped-buffer.md).
- Side modules must use `WASM_BIGINT` to match Qt's ABI. Existing CMake rules
  already enforce this.
- **FFTW** uses `FFTW_ESTIMATE` under WASM because `FFTW_MEASURE` benchmarking
  hangs there.

After GNU Radio sources or block metadata change, always regenerate both the
runtime factories and the editor palette before rebuilding:

```bash
python3 runner/gen_registry.py
python3 editor/gen/gen_blocklib.py editor/public/blocks.json
node editor/gen/gen_knowledge.mjs        # Graham's search index, from blocks.json and the tree
```

`npm run blocks` in `editor/` runs all three, and every editor build reruns
the last (it is fast and depends on `blocks.json`, `blocks/wiki/`, `docs/` and
`example_flowgraphs/`). Do not hand-edit generated registry or palette artifacts; change source block
metadata (for a vendored module, its `blocks/overlays/<module>/metadata.yml`
rather than the submodule's own yaml), `runner/gen_registry.py`, or the
handwritten registry as appropriate, then regenerate.

## On-demand category modules

The runner is an Emscripten `MAIN_MODULE` that loads block categories on demand.
`gen_registry.py` splits the block factories into a core registrar
(blocks/analog/fft/filter, linked into the main module) and one self-registering
`generated_registry_<m>.cpp` per deferred category (including but not limited to
digital/dtv/network/pdu/vocoder). The runner CMake compiles each of those into a
`SIDE_MODULE` (`runner/build/<m>.wasm`); at run time `gr_run_json` inspects the
flowgraph and `emscripten_dlopen`s only the categories it uses. Constraints that
make this work (all handled by the build): everything is `-fPIC`; `MAIN_MODULE=2`
+ `EXPORT_ALL` + whole-archived core + a generated `side_exports.rsp` export every
symbol the side modules import; side modules use `-sWASM_BIGINT` to match Qt's
ABI; and `patch_runner_js.py` fixes a Qt+MAIN_MODULE `addFunction` assertion.
That script also releases the main thread's `Atomics.waitAsync` on `pagehide`:
Emscripten's thread mailbox leaves one permanently pending, Firefox never drops
it, and each Run leaked its whole WASM heap (~150 MB resident, 4 GiB of address
space) until the tab ran out of memory — a page reload did not free it either. The
editor releases it a task earlier still, through `releaseRunnerHeap()`, wherever it
unloads a runner frame, or the heap lingers until some later full collection. To check
for a regression, Run and Stop repeatedly in Firefox and watch the content
process's memory; Chromium does not show it.
Verify with `node test/test_lazy_scenarios.mjs`.

**A side module is staged in the filesystem before it is `dlopen`'d, and that is
load-bearing.** `emscripten_dlopen` loads the module into the *calling* thread
only; every other pthread catches up by itself (`_emscripten_dlsync_self`), and
where each one gets the bytes from is decided by how the path was named. Name a
URL and the bytes are nowhere in memory, so every catching-up worker re-fetches
the module with a **synchronous `XMLHttpRequest`** of its own. Chromium services
those off the main thread and they finish in milliseconds; Firefox runs a
worker's synchronous XHR *through the browser main thread*, which at that moment
is sitting inside the `dlopen` — so none of them ever completes, every scheduler
thread stays stuck in one, and the tab hangs on a blank runner. That made every
flowgraph using a deferred category unrunnable in Firefox, which is a large share
of them. So `load_next()` in `runner/src/runner.cpp` fetches the module
asynchronously, writes it to `/side-modules/<m>.wasm`, and `dlopen`s *that* path:
Emscripten's `load_library_start()` then reads the file into linear memory and
hangs it off the DSO handle, a catching-up worker instantiates from those bytes,
and no thread touches the network. The staged file is unlinked once `dlopen` has
taken its copy. Keep the staging step — `test_lazy_scenarios.mjs` passes without
it, because Chromium is the one browser where the URL form works.

**Symbol export is automatic:** `gen_side_exports.py` scans each side module's
`env`/GOT imports and re-exports them from main with `--export-if-defined`, so
you don't maintain an export list by hand. What that automation *cannot* do is
resolve a symbol nothing in the main module references — see "Symbols across the
core/side-module boundary" in [adding-modules.md](adding-modules.md#symbols-across-the-coreside-module-boundary)
for the two cases that need a manual edge.

For a fast out-of-tree module compile loop:

```bash
cmake --build runner/build --target side_modules
```

Once it compiles, do the full runner relink, rebuild the editor, and run the
headless smoke test.

## Version reporting

**Help ▸ Software Versions** lists every piece of software in the stack, and not
one of those numbers is written by hand.
[`editor/gen/gen_versions.mjs`](../editor/gen/gen_versions.mjs) reads them back out
of the file that pins each one — `deps/fetch-deps.sh` for the C++ dependencies,
`deps/env.sh` for Emscripten, `build.yml` for Qt, `deps/fetch-pyodide.sh` for the
Python runtime, `.gitmodules` plus the gitlinks for GNU Radio and the OOTs,
`gnuradio/CMakeLists.txt` for GNU Radio's own version, and
`editor/package-lock.json` and `runner/package-lock.json` for browser packages —
and `vite.config.ts` serves the
result as the `virtual:versions` module, so dev and build both report the tree
they are running out of and nothing is checked in to go stale.

Two consequences. A new dependency needs **no** edit to the dialog as long as it
is pinned in one of the forms already used (`clone`, `clone_commit`, `fetch_tar`,
a submodule, a locked npm package); it appears on its own. And *reword* a pin
file and its table silently empties rather than anything failing — collection is
best-effort by design, so a missing submodule checkout or a tree with no git
history degrades to "unknown" instead of breaking the build. `node
editor/gen/gen_versions.mjs` prints the manifest, which is how to check a table
is still being filled.

## Host-only dependencies

UHD, Boost.Asio networking, Boost.Locale, and libsndfile need an Emscripten
guard, a browser-safe replacement, or exclusion of the affected block. See
[adding-modules.md](adding-modules.md) for the standard fixes.
