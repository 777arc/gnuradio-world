import assert from 'node:assert/strict';
import { build } from 'esbuild';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { readFile } from 'node:fs/promises';
import { bundleModule } from './bundle-module.mjs';

// expr.ts is TypeScript; bundle it to an importable mjs (same as grc.test.mjs).
const out = join(tmpdir(), `expr-test-${process.pid}.mjs`);
await build({
  entryPoints: [new URL('../src/expr.ts', import.meta.url).pathname],
  bundle: true, format: 'esm', outfile: out, logLevel: 'silent',
});
const { evaluate, buildScope, formatValue, serializeForRunner, Complex } = await import(pathToFileURL(out));

let passed = 0;
const scope = buildScope([
  { id: 'variable', name: 'samp_rate', params: { value: '32000' } },
  { id: 'variable', name: 'decimation', params: { value: '4' } },
  { id: 'variable', name: 'frame_size', params: { value: '30' } },
  { id: 'variable', name: 'sps', params: { value: '4' } },
  { id: 'variable', name: 'nfilts', params: { value: '32' } },
  { id: 'variable', name: 'alpha', params: { value: '0.35' } },
  { id: 'variable', name: 'MTU', params: { value: '1500' } },
  { id: 'variable', name: 'snr_db', params: { value: '10' } },
  { id: 'variable', name: 'esno_0', params: { value: '[0, 1, 2, 3]' } },
  // a chained variable that references another
  { id: 'variable', name: 'cutoff', params: { value: 'samp_rate/decimation' } },
]);

// ok(expr, expected[, scope]) — expected is compared against formatValue().
function ok(src, expected, sc = scope) {
  const r = evaluate(src, sc);
  assert.ok(r.ok, `evaluate(${JSON.stringify(src)}) failed: ${r.ok ? '' : r.error}`);
  assert.equal(formatValue(r.value), expected, `for ${JSON.stringify(src)}`);
  passed++;
}
// num(expr, expected) — numeric closeness for float taps etc.
function approx(src, expected, eps = 1e-6, sc = scope) {
  const r = evaluate(src, sc);
  assert.ok(r.ok, `evaluate(${JSON.stringify(src)}) failed: ${r.ok ? '' : r.error}`);
  assert.ok(Math.abs(r.value - expected) < eps, `for ${JSON.stringify(src)}: got ${r.value}, want ${expected}`);
  passed++;
}
// Numeric closeness between two values already in hand (approx() evaluates).
function approxEq(got, want, eps, what) {
  assert.ok(Math.abs(got - want) < eps, `${what}: got ${got}, want ${want}`);
}
function fails(src, sc = scope) {
  const r = evaluate(src, sc);
  assert.ok(!r.ok, `expected ${JSON.stringify(src)} to fail but got ${r.ok ? formatValue(r.value) : ''}`);
  passed++;
}

// ---- scalar arithmetic (the common case) ----
ok('samp_rate/2', '16000');
ok('MTU*8', '12000');
ok('frame_size*8', '240');
ok('(8000000.0 * 8) / 7', '9142857.143'); // ~9142857.142857, 10 sig digits
ok('samp_rate / decimation', '8000');
ok('samp_rate*4', '128000');
ok('cutoff', '8000');                       // chained variable
ok('1/(2**3)', '0.125');

// ---- power / floor-div / modulo ----
ok('alpha**0.5', formatValue(Math.sqrt(0.35)));
ok('2**(4)-1', '15');
approx('10**(-snr_db/10)', 0.1);
ok('frame_size//15', '2');
ok('(frame_size//15)*[0, 0, 1]', '[0, 0, 1, 0, 0, 1]');   // Python list repetition!
ok('7 % 3', '1');

// ---- non-decimal integer literals ----
// GRC writes anything address- or mask-shaped in hex, and a block's *default*
// can be one: gr-ieee802-11's WiFi MAC ships `[0x23] * 6`, so a value the editor
// could not evaluate would leave a freshly placed block failing its own Run.
ok('0x23', '35');
ok('0xFF', '255');
ok('[0x23, 0x23, 0x23, 0x23, 0x23, 0x23]', '[35, 35, 35, 35, 35, 35]');
ok('[0xff] * 6', '[255, 255, 255, 255, 255, 255]');
ok('0o17', '15');
ok('0b1011', '11');
ok('0x10 + 1', '17');
fails('0x');                                // a prefix with no digits, as in Python

// ---- complex literals ----
ok('0+0j', '0');                            // simplifies to real 0
ok('1j', '0+1j');
ok('(1-alpha)**0.5*1j', formatValue(new Complex(0, Math.sqrt(1 - 0.35))));
ok('1+2j', '1+2j');

// ---- lists / vectors ----
ok('[]', '[]');
ok('[32767]', '[32767]');
ok('[-1, 1]', '[-1, 1]');
ok('[0, 1, 2]', '[0, 1, 2]');
ok('[1.0]', '[1]');
// A bare top-level tuple is a sequence, as Python reads it: gr-channels' Dynamic
// Channel Model defaults its delays to `0.0,0.1,1.3` with no brackets at all.
ok('0.0,0.1,1.3', '[0, 0.1, 1.3]');
ok('1,0.99,0.97', '[1, 0.99, 0.97]');
ok('(1.0,1.9,2.7)', '[1, 1.9, 2.7]');
fails('1,,2');

// ---- string concat + str() ----
ok('"send_frame_size=" + str(samp_rate*4)', 'send_frame_size=128000');
ok('"a" * 3', 'aaa');

// ---- builtins ----
ok('len(esno_0)', '4');
ok('int(22*sps*nfilts)', String(Math.trunc(22 * 4 * 32)));
ok('float(sps)', '4');
ok('min(3, 7, 2)', '2');
ok('max([3, 7, 2])', '7');
ok('abs(-5)', '5');

// ---- math / numpy ----
approx('math.sqrt(2)', Math.SQRT2);
approx('math.log(math.e)', 1);
approx('2*pi*1000', 2 * Math.PI * 1000);
ok('numpy.arange(0, 4, 1)', '[0, 1, 2, 3]');
ok('np.ones(3)', '[1, 1, 1]');
approx('numpy.sqrt((10.0**(-6/10.0))/2.0)', Math.sqrt((10.0 ** (-6 / 10.0)) / 2.0));

// ---- enum constants pass through symbolically ----
ok('analog.GR_COS_WAVE', 'analog.GR_COS_WAVE');
ok('window.WIN_HANN', '1');

// FFT's native default must reach the runner as coefficients, not Python text
// or an empty rectangular window. A flowgraph variable can set the length.
{
  const r = evaluate('window.blackmanharris(1024)', scope);
  assert.ok(r.ok);
  const taps = JSON.parse(serializeForRunner(r.value));
  assert.equal(taps.length, 1024);
  approxEq(taps[0], 0.00006, 1e-10, 'Blackman-Harris first tap');
  assert.ok(taps[511] > 0.999 && taps[512] > 0.999);
  approxEq(taps[0], taps[1023], 1e-10, 'Blackman-Harris symmetry');
  const sized = evaluate('window.blackman_harris(sps, 61)', scope);
  assert.ok(sized.ok);
  assert.equal(sized.value.length, 4);
  approxEq(sized.value[0], 0.0049, 1e-10, '61 dB first tap');
  ok('window.hann(sps)', '[0, 0.75, 0.75, 0]');
  ok('window.rectangular(sps)', '[1, 1, 1, 1]');
  for (const [name, first] of [
    ['blackman2', 0.0049], ['blackman3', 0.00006], ['blackman4', 0.001857],
  ]) {
    const r = evaluate(`window.${name}(8)`);
    assert.ok(r.ok, `${name} failed: ${r.ok ? '' : r.error}`);
    assert.equal(r.value.length, 8);
    approxEq(r.value[0], first, 1e-10, `${name} first tap`);
    approxEq(r.value[0], r.value[7], 1e-10, `${name} symmetry`);
    passed += 2;
  }
  {
    const blackman = evaluate('window.blackman(8)');
    const cosine = evaluate('window.coswindow(8, 0.42, 0.5, 0.08)');
    assert.ok(blackman.ok && cosine.ok);
    assert.deepEqual(cosine.value, blackman.value, 'coswindow matches the Blackman coefficients');
    const cosine4 = evaluate('window.coswindow(8, 0.21747, 0.45325, 0.28256, 0.04672)');
    const blackman3 = evaluate('window.blackman3(8)');
    assert.ok(cosine4.ok && blackman3.ok);
    assert.deepEqual(cosine4.value, blackman3.value, 'four-coefficient coswindow overload');
    const cosine5 = evaluate('window.coswindow(8, 0.084037, 0.29145, 0.375696, 0.20762, 0.041194)');
    const blackman4 = evaluate('window.blackman4(8)');
    assert.ok(cosine5.ok && blackman4.ok);
    assert.deepEqual(cosine5.value, blackman4.value, 'five-coefficient coswindow overload');
    const built = evaluate('window.build(window.WIN_BLACKMAN, 8)');
    assert.ok(built.ok);
    assert.deepEqual(built.value, blackman.value, 'window.build dispatches by native window enum');
    for (const name of ['KAISER', 'EXPONENTIAL', 'GAUSSIAN']) {
      const defaultParam = evaluate(`window.build(window.WIN_${name}, 8)`);
      const explicitParam = evaluate(`window.build(window.WIN_${name}, 8, 6.76)`);
      assert.ok(defaultParam.ok && explicitParam.ok, `${name} window with default parameter`);
      assert.deepEqual(defaultParam.value, explicitParam.value, `${name} defaults to 6.76`);
      passed++;
    }
    const normalized = evaluate('window.build(window.WIN_HANN, 8, -1, True)');
    assert.ok(normalized.ok);
    approxEq(normalized.value.reduce((sum, tap) => sum + tap * tap, 0) / 8,
      1, 1e-7, 'normalized window power');
    passed += 5;
  }
  fails('window.blackmanharris(4, 80)');
  fails('window.kaiser(4)');
  fails('window.blackman2(4, 2)');
  fails('window.coswindow(8, 1, 2)');
  fails('window.build(window.WIN_BLACKMAN)');
  fails('window.build(-1, 8)');
  fails('window.build(window.WIN_KAISER, 8, -1)');
  fails('window.build(window.WIN_TUKEY, 8)');
  passed += 2;
}

// ---- firdes returns a taps vector (length + finiteness sanity) ----
{
  const r = evaluate('firdes.low_pass(1, samp_rate, samp_rate/2, samp_rate/8)', scope);
  assert.ok(r.ok, 'firdes.low_pass failed: ' + (r.ok ? '' : r.error));
  assert.ok(Array.isArray(r.value) && r.value.length > 0 && r.value.every(Number.isFinite), 'low_pass taps');
  passed++;
  const rr = evaluate('firdes.root_raised_cosine(nfilts, nfilts, 1.0/sps, 0.35, 44*nfilts)', scope);
  assert.ok(rr.ok, 'rrc failed: ' + (rr.ok ? '' : rr.error));
  // GNU Radio's firdes forces an odd tap count, so 44*nfilts comes back +1.
  assert.ok(Array.isArray(rr.value) && rr.value.length === 44 * 32 + 1 &&
            rr.value.every(Number.isFinite), 'rrc taps');
  passed++;
  // These taps are not a preview: resolveParamsForRun ships them to the runner
  // as the actual matched filter, so the *shape* has to be right. Length and
  // finiteness alone missed a version whose tails diverged instead of decaying.
  {
    const taps = rr.value, n = taps.length, mid = (n - 1) / 2, spb = 32 / (1 / 4); // 128
    // Normalised by the sum of taps, so each branch of a polyphase clock sync
    // gets the requested DC gain (nfilts here) — not by tap energy.
    approxEq(taps.reduce((a, b) => a + b, 0), 32, 1e-6, 'rrc DC gain');
    // Symmetric about the centre, which is also the peak.
    for (const d of [1, 37, 128, 400, mid]) approxEq(taps[mid - d], taps[mid + d], 1e-9, `rrc symmetry at ${d}`);
    assert.ok(taps.every(t => Math.abs(t) <= Math.abs(taps[mid])), 'rrc peaks at its centre tap');
    // Tails decay: the outermost symbol period is far weaker than the main lobe.
    const rms = (from, to) => Math.hypot(...taps.slice(from, to)) / Math.sqrt(to - from);
    assert.ok(rms(0, spb) < 0.02 * rms(mid - spb / 2, mid + spb / 2), 'rrc tails decay');
    // A root-raised cosine's first zero sits just past one symbol period.
    let zero = 0;
    while (zero < mid && taps[mid + zero] * taps[mid + zero + 1] >= 0) zero++;
    assert.ok(zero > 0.8 * spb && zero < 1.05 * spb, `rrc first zero at ${zero}, want ~${spb}`);
    passed += 4;
  }
}

// ---- out-of-subset things fail cleanly (caller falls back to raw text) ----
fails('lambda x: x + 1');
fails('digital.psk_2()[1]');                // domain object, no shim
fails('undefined_name + 1');

// ---- buildScope resolves cross-referencing variables regardless of order ----
{
  const s = buildScope([
    { id: 'variable', name: 'b', params: { value: 'a * 2' } },   // defined before a
    { id: 'variable', name: 'a', params: { value: '5' } },
  ]);
  assert.equal(s.a, 5); assert.equal(s.b, 10);
  passed++;
}

// ---- serializeForRunner: full-precision, runner-parseable strings ----
function ser(src, expected, sc = scope) {
  const r = evaluate(src, sc);
  assert.ok(r.ok, `evaluate(${JSON.stringify(src)}) failed: ${r.ok ? '' : r.error}`);
  assert.equal(serializeForRunner(r.value), expected, `serialize ${JSON.stringify(src)}`);
  passed++;
}
ser('samp_rate/2', '16000');
ser('(8000000.0 * 8) / 7', '9142857.142857144'); // full precision, unlike display
ser('[0, 0, 1]*2', '[0, 0, 1, 0, 0, 1]');
ser('1+2j', '1+2j');
ser('numpy.arange(0, 3, 1)', '[0, 1, 2]');

// Complex-vector factories consume JSON pairs even though native GRC stores
// their expressions using Python's a+bj notation.
{
  const r = evaluate('[1+2j, 3-4j]');
  assert.ok(r.ok);
  assert.equal(serializeForRunner(r.value, true), '[[1, 2], [3, -4]]');
  passed++;
}

// A resolved firdes call serializes to a concrete taps literal the runner can parse.
{
  const r = evaluate('firdes.low_pass(1, samp_rate, samp_rate/2, samp_rate/8)', scope);
  const s = serializeForRunner(r.value);
  assert.ok(/^\[-?\d/.test(s) && s.endsWith(']'), 'firdes taps serialize to a list literal');
  passed++;
}

// Python's own answers where JavaScript's differ. The live-expression table below
// holds the rest; these are the ones a fixed parameter meets.
ok('round(2.5)', '2');
ok('round(1.005, 2)', '1');
ok('1 // 0.1', '9');
for (const src of ['1/0', '1//0', '1%0', '0**-1'])
  assert.equal(evaluate(src).ok, false, `${src} raises, as it does in Python`), passed++;

// Expressions over live variables. The runner recalculates them from what
// live-expr.ts compiles, so one table is run through both halves: this one, and
// runner/src/live_expr.hpp by way of runner/test/grc_test.cpp.
{
  const { compileLive } = await bundleModule('../src/live-expr.ts');
  const table = JSON.parse(await readFile(
    new URL('../../runner/test/live_expr_cases.json', import.meta.url), 'utf8'));
  const compile = (source, live, variables = {}) => compileLive(source, {
    scope: table.fixed, live: new Set(live), variables: new Map(Object.entries(variables)),
  });
  for (const { source, live, program, value } of table.cases) {
    const compiled = compile(source, Object.keys(live));
    assert.equal(compiled.program, `__live__ ${program}`, `compiling ${source}`);
    assert.deepEqual(compiled.names.sort(), Object.keys(live).sort());
    const result = evaluate(source, { ...table.fixed, ...live });
    if (value === null) assert.equal(result.ok, false, `${source} raises`);
    else assert.ok(Math.abs(result.value - value) < 1e-9, `${source} = ${result.value}, not ${value}`);
    passed++;
  }
  // A plain variable computed from a control stands for its own expression.
  assert.equal(compile('int(half) + 1', ['freq'], { half: 'freq/2' }).program,
    '__live__ $freq 2 / int 1 +');
  assert.equal(compile('a', ['freq'], { a: 'b', b: 'a' }).kind, 'fixed', 'a cycle terminates');
  assert.equal(compile('samp_rate/2', ['freq']).kind, 'fixed');
  assert.equal(compile('freq + nope', ['freq']).kind, 'fixed',
    'an undefined name is an ordinary error, not an unsupported live expression');
  for (const [source, what] of [
    ['firdes.low_pass(1, samp_rate, freq, 1000)', 'firdes.low_pass()'],
    ['[freq]', 'a list'], ['freq << 2', 'the << operator'],
  ]) {
    const compiled = compile(source, ['freq']);
    assert.equal(compiled.kind, 'unsupported', source);
    assert.equal(compiled.what, what);
  }
  passed += 7;
}

// py-literal.ts: the Run path's rewrite of a `py_literal` parameter (QT GUI
// Graphic Overlay's overlay list) into a literal runner/src/py_literal.hpp reads.
// Structure is walked, scalars go through this evaluator, and a number keeps its
// own spelling so Python's 1 and 1.0 stay a long and a double.
{
  const { resolvePyLiteral, pyRepr, looksLikeLocalPath } = await bundleModule('../src/py-literal.ts');
  const scope = { overlayfile: '/example_images/satdishsmall.png', x0: 10, quote: "it's" };
  const resolved = resolvePyLiteral(
    "[{'filename':overlayfile,'x':x0*2,'y':0,'scalefactor':1.0}, {'filename': overlayfile + '?v=2', 'x': -1, 'y': -1}]",
    scope);
  assert.deepEqual(resolved, {
    ok: true,
    text: "[{'filename': '/example_images/satdishsmall.png', 'x': 20, 'y': 0, 'scalefactor': 1.0}, " +
      "{'filename': '/example_images/satdishsmall.png?v=2', 'x': -1, 'y': -1}]",
    strings: ['filename', '/example_images/satdishsmall.png', 'x', 'y', 'scalefactor',
      'filename', '/example_images/satdishsmall.png?v=2', 'x', 'y'],
  });
  assert.equal(resolvePyLiteral("{'s': quote}", scope).text, `{'s': "it's"}`);
  assert.equal(resolvePyLiteral('(1)', scope).text, '1');
  assert.equal(resolvePyLiteral('(1,)', scope).text, '(1,)');
  assert.equal(resolvePyLiteral("{'a': 1}, {'b': None}", scope).text, "({'a': 1}, {'b': None})");
  assert.equal(resolvePyLiteral("{'f': max(1, 2)}", scope).text, "{'f': 2}");
  const missing = resolvePyLiteral("[{'filename': nowhere}]", scope);
  assert.equal(missing.ok, false);
  assert.match(missing.error, /"nowhere" could not be evaluated/);
  assert.equal(resolvePyLiteral("[1, 2", scope).ok, false);
  assert.equal(pyRepr('a\\b'), "'a\\\\b'");
  for (const local of ['/home/me/a.png', '~/a.png', 'C:\\pics\\a.png', 'file:///tmp/a.png',
    'subprocess.getoutput("gnuradio-config-info --prefix") + "/x.png"'])
    assert.equal(looksLikeLocalPath(local), true, local);
  for (const url of ['/example_images/a.png', 'https://example.com/a.png', 'a.png', ''])
    assert.equal(looksLikeLocalPath(url), false, url);
  passed += 16;
}

console.log(`expr.test: ${passed} assertions passed`);
