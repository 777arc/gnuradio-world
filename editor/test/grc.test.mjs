import assert from 'node:assert/strict';
import { build } from 'esbuild';
import { readFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { exampleFiles } from './example-files.mjs';
import { bundleModule } from './bundle-module.mjs';
import { mainSource as main, blockDefsSource, runSessionSource }
  from './editor-contract-source.mjs';

// grc.ts is TypeScript and pulls in js-yaml, so bundle it to an importable mjs.
const out = join(tmpdir(), `grc-test-${process.pid}.mjs`);
await build({
  entryPoints: [new URL('../src/grc.ts', import.meta.url).pathname],
  bundle: true, format: 'esm', outfile: out, logLevel: 'silent',
});
const { dumpGrc, parseGrc, emitScalar } = await import(pathToFileURL(out));

// ---- byte-for-byte format (matches PyYAML's GRCDumper: 4-space indent,
// "-   name" sequences, flow coordinate/connections, single-quoted numerics) ----
const doc = {
  options: { parameters: { id: 'top', generate_options: 'qt_gui', hier_block_src_path: '', max_nouts: '0', run: 'True' },
             states: { coordinate: [10, 10], rotation: 0, state: 'enabled' } },
  blocks: [{ name: 'x1', id: 'analog_sig_source_x',
    parameters: { samp_rate: '32000', waveform: 'analog.GR_COS_WAVE', type: 'complex', grid: 'False', mod_code: '"gray"', amplitude: '1', minoutbuf: '256', maxoutbuf: '1024' },
    states: { coordinate: [50, 70], rotation: 0, state: 'enabled' } }],
  connections: [['b1', '0', 'b2', '0']],
  metadata: { file_format: 1, grc_version: '3.11.0.0' },
};
const expected = `options:
    parameters:
        id: top
        generate_options: qt_gui
        hier_block_src_path: ''
        max_nouts: '0'
        run: 'True'
    states:
        coordinate: [10, 10]
        rotation: 0
        state: enabled
blocks:
-   name: x1
    id: analog_sig_source_x
    parameters:
        samp_rate: '32000'
        waveform: analog.GR_COS_WAVE
        type: complex
        grid: 'False'
        mod_code: '"gray"'
        amplitude: '1'
        minoutbuf: '256'
        maxoutbuf: '1024'
    states:
        coordinate: [50, 70]
        rotation: 0
        state: enabled
connections:
- [b1, '0', b2, '0']
metadata:
    file_format: 1
    grc_version: 3.11.0.0
`;
assert.equal(dumpGrc(doc), expected, '.grc output must match GRC/PyYAML formatting byte-for-byte');

// ---- scalar quoting rules (PyYAML SafeDumper, allow_unicode=False) ----
assert.equal(emitScalar('analog.GR_COS_WAVE'), 'analog.GR_COS_WAVE', 'identifiers stay plain');
assert.equal(emitScalar('32000'), "'32000'", 'integer-like strings are quoted');
assert.equal(emitScalar('-1'), "'-1'", 'negative-int-like strings are quoted');
assert.equal(emitScalar('0.1'), "'0.1'", 'float-like strings are quoted');
assert.equal(emitScalar('True'), "'True'", 'bool-like strings are quoted');
assert.equal(emitScalar(''), "''", 'empty strings are quoted');
assert.equal(emitScalar('"gray"'), `'"gray"'`, 'strings containing quotes are single-quoted');
assert.equal(emitScalar('a → b'), '"a \\u2192 b"', 'non-ASCII is escaped in a double-quoted scalar');
assert.equal(emitScalar('frame_size*8'), 'frame_size*8', 'expressions stay plain');

// ---- round-trip: dump -> parse -> dump is stable and preserves values ----
const text = dumpGrc(doc);
const back = parseGrc(text);
assert.equal(back.options.parameters.hier_block_src_path, '', 'empty hierarchical source path round-trips');
assert.equal(back.blocks[0].parameters.waveform, 'analog.GR_COS_WAVE');
assert.equal(back.blocks[0].parameters.mod_code, '"gray"');
assert.equal(back.blocks[0].parameters.samp_rate, '32000', 'quoted numerics parse back as strings');
assert.equal(back.blocks[0].parameters.minoutbuf, '256', 'minimum output buffer round-trips');
assert.equal(back.blocks[0].parameters.maxoutbuf, '1024', 'maximum output buffer round-trips');
assert.deepEqual(back.blocks[0].states.coordinate, [50, 70], 'coordinate round-trips as numbers');
assert.deepEqual(back.connections[0], ['b1', '0', 'b2', '0'], 'connections round-trip');
assert.equal(dumpGrc(back), text, 'dump -> parse -> dump is a fixed point');

// Native GRC writes `bus_structure: null` into every block's states, and a
// Missing Block (an `import`, say) keeps its states exactly as loaded -- so the
// dumper meets a null on the Save of almost any native flowgraph it cannot run.
{
  const nativeDoc = structuredClone(doc);
  nativeDoc.blocks[0].states = { bus_sink: false, bus_structure: null, coordinate: [8, 8] };
  const nativeText = dumpGrc(nativeDoc);
  assert.match(nativeText, /\n {8}bus_structure: null\n/, 'None is written as PyYAML does');
  assert.equal(parseGrc(nativeText).blocks[0].states.bus_structure, null, 'and reads back as None');
}

const fftDoc = structuredClone(doc);
fftDoc.blocks[0] = {
  name: 'fft_vxx_0', id: 'fft_vxx',
  parameters: { fft_size: '1024', window: 'window.blackmanharris(1024)' },
  states: { coordinate: [50, 70], rotation: 0, state: 'enabled' },
};
const fftText = dumpGrc(fftDoc);
assert.match(fftText, /window: window\.blackmanharris\(1024\)/);
assert.equal(parseGrc(fftText).blocks[0].parameters.window, 'window.blackmanharris(1024)',
  'saved FFT windows retain the native Python expression, not runner coefficients');

// GTK-style missing blocks reconstruct only the connected ports, preserving
// their GRC tokens rather than confusing sparse stream indices with UI slots.
const { missingBlockDefinition, missingPortIndex, missingPorts } =
  await bundleModule('../src/missing-block.ts');
const missing = {
  uid: 'ghost', id: 'uninstalled_custom_block', name: 'custom_0',
  x: 100, y: 200, enabled: true, bypassed: false, rotation: 90,
  params: { type: 'complex', num_inputs: '99', custom_expression: 'samp_rate / 8' },
  missing: { in: [], out: [], states: { bus_source: true } },
};
assert.equal(missingPortIndex(missing, 'in', '7'), 0);
assert.equal(missingPortIndex(missing, 'in', '2'), 1);
assert.equal(missingPortIndex(missing, 'in', 'command'), 2);
assert.equal(missingPortIndex(missing, 'in', '7'), 0, 'fan-in reuses the same port');
assert.equal(missingPortIndex(missing, 'out', '7'), 0, 'input/output namespaces are separate');
assert.equal(missingPortIndex(missing, 'out', 'pdu'), 1);
assert.equal(missingPortIndex(missing, 'out', 'pdu'), 1, 'fan-out reuses the same port');
assert.deepEqual(missingPorts(missing, 'in').map(p => [p.id, p.streamIndex, p.domain, p.name]),
  [['7', 7, 'stream', '?'], ['2', 2, 'stream', '?'], ['command', -1, 'message', '?']]);
const ghostDef = missingBlockDefinition(missing);
assert.equal(ghostDef.label, 'Missing Block');
assert.equal(ghostDef.inputs, 3, 'a saved num_inputs parameter does not invent ghost ports');
assert.equal(ghostDef.outputs, 2);
assert.deepEqual(Object.fromEntries(ghostDef.params.map(p => [p.id, p.def])), missing.params,
  'unknown parameters remain available for Properties and saving');
const copied = JSON.parse(JSON.stringify(missing));
missingPortIndex(copied, 'out', 'other');
assert.equal(missingPorts(missing, 'out').length, 2,
  'history/clipboard copies retain independent port lists');
assert.equal(missingPorts(copied, 'out').length, 3);
assert.deepEqual(copied.missing.states, { bus_source: true });

// Native's implicit per-block Comment parameter is multiline. The web dumper
// uses an escaped YAML scalar rather than PyYAML's folded presentation, but the
// value desktop GRC reads must remain byte-for-byte the same text.
const commented = structuredClone(doc);
commented.blocks[0].parameters.comment = 'first line\nsecond line';
const commentedText = dumpGrc(commented);
assert.match(commentedText, /comment: "first line\\nsecond line"/,
  'multiline block comments must be emitted as one safe YAML scalar');
assert.equal(parseGrc(commentedText).blocks[0].parameters.comment,
  'first line\nsecond line', 'multiline block comments must round-trip intact');

// ---- the flowgraph id is derived from the Options Title ----
// The Options block has no ID of its own, so nothing carries a loaded one into
// the model; `id` is regenerated from the Title on the way out. It ends up as a
// class and file name in native's generated Python, so whatever the Title is, it
// has to come out matching the rule native validates ids against.
assert.match(main, /id: OPTIONS_ID, name: OPTIONS_ID/,
  'the Options block must not hold a flowgraph id of its own');
assert.match(main, /const optionParams: Record<string, GrcScalar> = \{ generate_options: 'qt_gui', id: flowgraphId\(\) \}/,
  'the saved .grc must carry the derived flowgraph id');
assert.match(main, /optionParams\[k\] = String\(v\);\s*}\s*optionParams\.hier_block_src_path = '';/,
  'exported Options must carry an empty hierarchical source path');
const derivedId = title => {
  const id = String(title || '').trim().replace(/[^A-Za-z0-9_]/g, '_');
  if (!id) return 'default';
  return /^[A-Za-z]/.test(id) ? id : `fg_${id}`;
};
assert.match(main,
  /const id = String\(opt\?\.params\.title \|\| ''\)\.trim\(\)\.replace\(\/\[\^A-Za-z0-9_\]\/g, '_'\);\s*if \(!id\) return DEFAULT_FLOWGRAPH_ID;\s*return \/\^\[A-Za-z\]\/\.test\(id\) \? id : `fg_\$\{id\}`;/,
  'this test re-implements flowgraphId(); keep the two in step');
assert.equal(derivedId('RDS Receiver'), 'RDS_Receiver', 'spaces become underscores');
assert.equal(derivedId('AX.25 deframer (US01)'), 'AX_25_deframer__US01_');
assert.equal(derivedId('DroneID — Mavic 3'), 'DroneID___Mavic_3', 'non-ASCII becomes underscores too');
assert.equal(derivedId(''), 'default', 'an untitled flowgraph gets the native default id');
assert.equal(derivedId('   '), 'default');
assert.equal(derivedId('8PSK Demo'), 'fg_8PSK_Demo', 'a leading digit is not a legal id');
assert.equal(derivedId('_private'), 'fg__private', 'nor is a leading underscore');
// Whatever a title throws at it, the result has to be a usable identifier.
for (const file of exampleFiles) {
  const title = parseGrc(await readFile(
    new URL(`../../example_flowgraphs/${file}`, import.meta.url), 'utf8')).options?.parameters?.title;
  assert.match(derivedId(title), /^[A-Za-z]\w*$/, `${file} title yields an unusable flowgraph id`);
}

// ---- the Benchmark Tool's hand-written .grc ----
// Those flowgraphs are text that module builds and hands straight to the
// runner, never round-tripped through the editor, so nothing else would notice
// them going malformed. Parsing them here is the guard.
const { benchmarkTables, benchmarkCases } = await bundleModule('../src/benchmark.ts');
const benchmarks = benchmarkCases();
assert.deepEqual(benchmarkTables().map(table => table.key), ['filters', 'chain', 'chain-sts'],
  'filters are measured first, then the chains on each scheduler');
assert.equal(benchmarks.length, 18,
  'four filters at three tap counts, plus three chain lengths on two schedulers');
assert.equal(new Set(benchmarks.map(benchmark => benchmark.key)).size, benchmarks.length,
  'case keys are unique');
for (const benchmark of benchmarks) {
  const parsed = parseGrc(benchmark.grc);
  const names = parsed.blocks.map(block => block.name);
  // One case per flowgraph: whatever is under test gets the machine to itself,
  // and it is always the block named 'dut' that the rate is read from.
  assert.equal(names[0], 'src', `${benchmark.key}: starts at the Null Source`);
  assert.equal(names[names.length - 1], 'snk', `${benchmark.key}: ends at the Null Sink`);
  assert.ok(names.includes('dut'), `${benchmark.key}: has a block to measure`);
  // Every block is connected in one line, source through to sink.
  assert.equal(parsed.connections.length, names.length - 1, `${benchmark.key}: a chain, not a fan`);
  for (const [index, connection] of parsed.connections.entries())
    assert.deepEqual(connection, [names[index], '0', names[index + 1], '0'],
      `${benchmark.key}: hop ${index} is in series`);

  if (/^mult(-sts)?:/.test(benchmark.key)) {
    const count = Number(benchmark.key.split(':')[1]);
    assert.equal(names.length, count + 2, `${benchmark.key}: ${count} blocks plus source and sink`);
    // GNU Radio runs a thread per block, so a chain's length decides the
    // runner's prewarmed pool: 256 workers is the ceiling, and a chain needing
    // more would start threads on demand from a scheduler thread, which has to
    // proxy each Worker allocation to the main thread.
    assert.ok(names.length + 1 <= 256, `${benchmark.key}: needs more workers than the runner pools`);
    for (const block of parsed.blocks.slice(1, -1)) {
      assert.equal(block.id, 'blocks_multiply_const_vxx', `${benchmark.key}: chain of Multiply Const`);
      assert.equal(block.parameters.type, 'complex', `${benchmark.key}: complex I/O`);
    }
    // The two chain groups are a comparison, so the only thing allowed to differ
    // between them is which scheduler runs the flowgraph -- not the flowgraph.
    const sts = benchmark.key.startsWith('mult-sts:');
    assert.equal(benchmark.scheduler, sts ? 'sts' : undefined,
      `${benchmark.key}: the scheduler is the only difference between the groups`);
    const twin = benchmarks.find(other =>
      other.key === (sts ? `mult:${count}` : `mult-sts:${count}`));
    assert.equal(benchmark.grc, twin?.grc,
      `${benchmark.key}: both schedulers must run a byte-identical flowgraph`);
    // Nothing in the chain waits inside work(), which is what makes it safe to
    // run single-threaded at all. See docs/schedulers.md.
    for (const block of parsed.blocks)
      assert.ok(!/audio_|file_source|sigmf|recording|rtlsdr|plutosdr|hackrf|epy_block/.test(block.id),
        `${benchmark.key}: ${block.id} waits inside work() and would stall a shared thread`);
  } else {
    assert.deepEqual(names, ['src', 'dut', 'snk'], `${benchmark.key}: source, filter, sink`);
    const dut = parsed.blocks[1];
    const taps = Number(benchmark.key.split(':')[1]);
    if (benchmark.key.startsWith('scipy:')) {
      // The Python row filters in scipy instead. Its tap count is a parameter of
      // the block's own __init__, and its source has to survive the .grc as one
      // escaped line -- a Python `#` comment in there once truncated the value,
      // so parse it back and check it is the whole program.
      assert.equal(dut.id, 'epy_block', `${benchmark.key}: an Embedded Python Block`);
      assert.equal(dut.parameters.ntaps, String(taps), `${benchmark.key}: tap count`);
      const source = String(dut.parameters._source_code);
      assert.match(source, /^import numpy as np\n/, `${benchmark.key}: source starts intact`);
      assert.match(source, /fftconvolve\(input_items\[0\]/, `${benchmark.key}: work() survived`);
      assert.ok(source.endsWith('return n\n'), `${benchmark.key}: source ends intact`);
    } else if (benchmark.key.startsWith('js:')) {
      // The JavaScript row convolves directly. Its tap count is substituted into
      // the source itself rather than passed as a parameter, because `history` is
      // read from the descriptor before any parameter is applied -- GR sizes
      // buffers from it at construction. Same one-escaped-line requirement as
      // above: the source carries `//` comments a naive reader would truncate at.
      assert.equal(dut.id, 'wasm_js_block', `${benchmark.key}: a JavaScript Block`);
      const source = String(dut.parameters._source_code);
      assert.match(source, /^gr\.export\(\{\n/, `${benchmark.key}: source starts intact`);
      assert.match(source, new RegExp(`history: ${taps},`), `${benchmark.key}: tap count`);
      assert.match(source, /new Float32Array\(\d+\)\.fill\(1e-4\)/,
        `${benchmark.key}: every NTAPS was substituted`);
      assert.doesNotMatch(source, /NTAPS/, `${benchmark.key}: no placeholder left behind`);
      assert.ok(source.endsWith('});\n'), `${benchmark.key}: source ends intact`);
    } else {
      // Complex in, complex out, real taps, and no decimation.
      assert.equal(dut.parameters.type, 'ccf', `${benchmark.key}: complex I/O with real taps`);
      assert.equal(dut.parameters.decim, '1', `${benchmark.key}: rate is input and output samples`);
      assert.equal(JSON.parse(String(dut.parameters.taps)).length, taps,
        `${benchmark.key}: tap count`);
    }
  }
}

// ---- Help ▸ SDR Receive Speed Test's private hardware flowgraph -----------
// Like the CPU benchmark cases above, this goes straight to runner.html. Keep
// the numeric-looking USB serial textual and prove the Source really is what
// the Null Sink counts rather than a raw worker-only throughput test.
const { sdrReceiveBenchmarkFlowgraph } =
  await bundleModule('../src/sdr-speed-test.ts');
const speedTests = [
  ['hackrf', 'wasm_hackrf_source', 20000000],
  ['plutosdr', 'wasm_plutosdr_source', 61440000],
  ['rtlsdr', 'wasm_rtlsdr_source', 3200000],
];
for (const [radio, sourceId, rate] of speedTests) {
  const speedTest = parseGrc(
    sdrReceiveBenchmarkFlowgraph(radio, '00000001', rate));
  assert.deepEqual(speedTest.blocks.map(block => block.name),
    ['sdr_source', 'sdr_sink']);
  assert.equal(speedTest.blocks[0].id, sourceId);
  assert.equal(speedTest.blocks[0].parameters.device, '00000001');
  assert.equal(speedTest.blocks[0].parameters.samp_rate, String(rate));
  assert.equal(speedTest.blocks[1].id, 'blocks_null_sink');
  assert.deepEqual(speedTest.connections, [['sdr_source', '0', 'sdr_sink', '0']]);
}
const hackrfSpeed = parseGrc(
  sdrReceiveBenchmarkFlowgraph('hackrf', '00000001', 20000000));
assert.equal(hackrfSpeed.blocks[0].parameters.bandwidth, '0');
assert.equal(hackrfSpeed.blocks[0].parameters.amp, 'False');
const plutoSpeed = parseGrc(
  sdrReceiveBenchmarkFlowgraph('plutosdr', '00000001', 61440000, 65536));
assert.equal(plutoSpeed.blocks[0].parameters.channels, '1');
assert.equal(plutoSpeed.blocks[0].parameters.bandwidth, '56000000');
assert.equal(plutoSpeed.blocks[0].parameters.buffer_size, '65536');
const rtlSpeed = parseGrc(
  sdrReceiveBenchmarkFlowgraph('rtlsdr', '00000001', 3200000));
assert.equal(rtlSpeed.blocks[0].parameters.type, 'complex');
assert.equal(rtlSpeed.blocks[0].parameters.bufflen, '262144');

// ---- the Options block's browser-only `scheduler` key ----
// It names one of the runner's scheduler plugins (docs/schedulers.md). Three
// things have to hold, and none of them is visible from either side alone.
const schedulersHpp = await readFile(
  new URL('../../runner/src/schedulers.hpp', import.meta.url), 'utf8');
const runnerSchedulers = [...schedulersHpp.matchAll(/^\s*\{ "([a-z]+)", "/gm)].map(m => m[1]);
assert.ok(runnerSchedulers.length >= 2,
  'failed to read the plugin table out of runner/src/schedulers.hpp');
const schedulerParam =
  blockDefsSource.match(/\{ id: 'scheduler',[\s\S]*?\},\n/)?.[0] ?? '';
const editorSchedulers =
  [...(schedulerParam.match(/options: \[([^\]]*)\]/)?.[1] ?? '').matchAll(/'([a-z]+)'/g)]
    .map(m => m[1]);

// 1. The dropdown offers exactly the schedulers the runner can actually make.
//    Drift either way is silent: an editor-only name falls back to the default
//    at run time, and a runner-only one is simply unreachable.
assert.deepEqual(editorSchedulers, runnerSchedulers,
  'the Options Scheduler dropdown and runner_sched::plugins() must list the same names');

// 2. The schema default, the constant main.ts omits on save, and the runner's
//    own fallback are the same scheduler. If the first two ever disagree, every
//    saved .grc grows a `scheduler:` key; if the last does, the key is omitted
//    and the runner then picks something else.
const schemaDefault = schedulerParam.match(/def: '([a-z]+)'/)?.[1];
const omittedDefault = main.match(/const SCHEDULER_DEFAULT = '([a-z]+)';/)?.[1];
assert.equal(schemaDefault, omittedDefault,
  'block-defs.ts `def` and main.ts SCHEDULER_DEFAULT must name the same scheduler');
assert.equal(schemaDefault, runnerSchedulers[0],
  'the omitted default must be the runner\'s first plugin, which select() falls back to');
assert.match(main,
  /if \(k === SCHEDULER_PARAM && String\(v\) === SCHEDULER_DEFAULT\) continue;/,
  'the default scheduler must be left out of the saved .grc entirely');

// 3. No committed flowgraph carries the default key. A flowgraph may deliberately
//    select another registered scheduler, but `tpb` must still be omitted rather
//    than leaking out of the editor's default serialization path.
for (const file of exampleFiles) {
  const text = await readFile(
    new URL(`../../example_flowgraphs/${file}`, import.meta.url), 'utf8');
  const scheduler = parseGrc(text).options?.parameters?.scheduler;
  assert.notEqual(scheduler, schemaDefault,
    `${file} must not carry the default scheduler key`);
  if (scheduler !== undefined)
    assert.ok(runnerSchedulers.includes(scheduler),
      `${file} must name a registered non-default scheduler`);
}

// The editor's own ?scheduler= is handed on to the runner frame, which is what
// makes the choice reachable without editing (and re-saving) the flowgraph.
assert.match(runSessionSource, /\['scheduler', 'rounds'\]/,
  "run-session.ts must forward ?scheduler= and ?rounds= onto the runner URL");

console.log(`checked .grc round-trip, byte-exact formatting, ${exampleFiles.length} derived flowgraph ids, ` +
  `${benchmarks.length} CPU benchmark cases, the scheduler option against ` +
  `${runnerSchedulers.length} runner plugins, and the SDR speed-test flowgraph`);
