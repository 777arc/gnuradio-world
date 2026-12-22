// Shared by everything that drives a runner iframe. Kept free of imports, so the
// benchmark's own tests can bundle it without the rest of the editor.

/**
 * Call, and await, before navigating a runner frame away. Firefox keeps the whole
 * WASM heap alive for as long as the runtime's pending Atomics.waitAsync is, so
 * the waiter has to be released first -- and its promise settled, hence the task
 * in between: released only as the frame unloads (which patch_runner_js.py also
 * does, for a page reload), the heap waits for some later full collection, and
 * run after run adds up to an out-of-memory error.
 */
export async function releaseRunnerHeap(frame: HTMLIFrameElement): Promise<void> {
  const release = (frame.contentWindow as any)?.__grReleaseMailbox;
  if (typeof release !== 'function') return;   // blank, or still loading
  release();
  await new Promise(resolve => setTimeout(resolve, 0));
}
