#!/usr/bin/env python3
"""Post-build patches for the MAIN_MODULE runner.js. There are two.

1. addFunction signatures.

Qt-for-WASM takes the address of JS-library asyncify probe functions
(jsHaveJspi, jsHaveAsyncify, qt_asyncify_*). Under Emscripten dynamic linking
(MAIN_MODULE) these are placed in the function table by updateGOT via
addFunction(value) with NO signature, tripping:
  Aborted(Assertion failed: Missing signature argument to addFunction)   (dev)
or a convertJsFunctionToWasm failure once assertions are stripped (release).

There is no build flag to supply the signature (it is Qt-internal glue), so we
patch the one place that needs it: the addFunction slow path calls
`convertJsFunctionToWasm(func, sig)`. We wrap the `sig` argument so a missing
signature is synthesised from the JS arity (i32 return + i32 params). This is
correct for the 0-arg probes Qt calls at startup and harmless for the
suspend/resume shims (never called by the runner, which uses no nested Qt event
loops). Anchoring on the `convertJsFunctionToWasm(a, b)` call — whose name
Emscripten preserves — makes the patch survive -O2/-Oz JS minification (which
renames locals and drops the assertion line).

2. Release the main thread's mailbox waiter on unload. Emscripten's thread mailbox
keeps one Atomics.waitAsync permanently pending on the heap, and Firefox does not
drop that waiter when the page that made it goes away -- so the whole shared heap,
4 GiB of address space included, outlives the runner iframe. Every Run then
leaked one, neither Stop nor reloading the page gave it back, and a session ended
in "worker sent an error! ... out of memory" or a crashed tab. The patch notifies
the waiter on pagehide and stops the mailbox re-arming it. (Better
still a task before: see releaseRunnerHeap() in editor/src/runner-frame.ts.)
Only the main thread needs it: workers are terminated with the page and do not leak. Do not "simplify"
this to Emscripten's no-waitAsync fallback -- with it on the workers too, starting
a flowgraph hangs Firefox.
"""
import re
import sys

MARKER = "gr_addfunc_sig"
# convertJsFunctionToWasm(<func>, <sig>) with possibly-minified identifier args.
CALL_RE = re.compile(r"convertJsFunctionToWasm\(([A-Za-z_$][\w$]*),\s*([A-Za-z_$][\w$]*)\)")


WAIT_MARKER = "gr_release_mailbox"
# The mailbox's feature test and the wait it guards, in
# __emscripten_thread_mailbox_await:
#   if(typeof Atomics.waitAsync==="function"){var wait=Atomics.waitAsync(<heap>,<index>,<value>);
WAIT_RE = re.compile(
    r"""if\s*\((typeof Atomics\.waitAsync\s*={2,3}\s*["']function["'])\)\s*\{\s*"""
    r"""(var [\w$]+\s*=\s*Atomics\.waitAsync\(([\w$]+(?:\(\))?),\s*([^,;]+),\s*[^,;]+\);)""")


def patch_wait_async(text: str, path: str) -> "str | None":
    if WAIT_MARKER in text:
        print(f"patch_runner_js: mailbox wait already patched in {path}")
        return text

    def repl(m: "re.Match") -> str:
        test, wait, heap, index = m.groups()
        # `window` is undefined on a pthread, so only the main thread registers.
        return (f'if({test}&&!globalThis.__grUnloading){{{wait}'
                f'if(globalThis.window&&!window.__grReleaseMailbox){{'
                f'window.__grReleaseMailbox=()=>{{window.__grUnloading=true;'
                f'Atomics.notify({heap},{index})}};'
                f'window.addEventListener("pagehide",window.__grReleaseMailbox)}}'
                f'/*{WAIT_MARKER}*/')

    text, n = WAIT_RE.subn(repl, text)
    if n != 1:
        print(f"patch_runner_js: ERROR expected one mailbox Atomics.waitAsync in "
              f"{path}, found {n}", file=sys.stderr)
        return None
    print(f"patch_runner_js: patched the mailbox Atomics.waitAsync in {path}")
    return text


def patch_add_function(text: str, path: str) -> "str | None":
    if MARKER in text:
        print(f"patch_runner_js: addFunction already patched in {path}")
        return text

    def repl(m: "re.Match") -> str:
        func, sig = m.group(1), m.group(2)
        # /*MARKER*/ default the signature from arity when the caller omitted it.
        return (f'convertJsFunctionToWasm({func},'
                f'(typeof {sig}=="undefined"?("i"+"i".repeat({func}.length)):{sig})'
                f'/*{MARKER}*/)')

    text, n = CALL_RE.subn(repl, text)
    if n == 0:
        print(f"patch_runner_js: ERROR convertJsFunctionToWasm anchor not found in {path}",
              file=sys.stderr)
        return None
    print(f"patch_runner_js: patched {n} convertJsFunctionToWasm call(s) in {path}")
    return text


def main(path: str) -> int:
    text = open(path).read()
    for patch in (patch_add_function, patch_wait_async):
        patched = patch(text, path)
        if patched is None:
            return 1
        text = patched
    open(path, "w").write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
