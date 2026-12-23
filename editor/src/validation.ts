import { RUNNABLE, type ParamDef, type ResolvedPort, type RunnableDef } from './block-defs';
import { serverProblem } from './grwire';
import { buildScope, evaluate as evalExpr, undefinedNames, type Scope } from './expr';
import type { Conn, Inst, ValidationIssue } from './graph-model';
import { compileLive, LIVE_PREFIX, LIVE_SUPPORT, type LiveContext } from './live-expr';
import { looksLikeLocalPath, resolvePyLiteral } from './py-literal';

export interface GraphPortAccess {
  portCount(block: Inst, kind: 'in' | 'out'): number;
  portMeta(block: Inst, kind: 'in' | 'out', index: number): ResolvedPort;
  portType(block: Inst, kind: 'in' | 'out', index: number): string;
  // A block's definition, which for the Embedded Python Block is synthesized per
  // instance from its own source rather than looked up by block id. Everything
  // else here is already per instance, so the parameter checks below must be too.
  def(block: Inst): RunnableDef | undefined;
}

// GRC lets a parameter's dtype depend on another parameter: `fir_filter_xxx`
// declares `taps` as `${ type.taps }`, which resolves through the `type` param's
// option_attributes to `real_vector` or `complex_vector`. Resolve that here so
// the caller sees the concrete dtype rather than the template.
export function effectiveDtype(inst: Inst, def: RunnableDef, p: ParamDef): string {
  const dtype = String(p.dtype ?? '');
  const match = dtype.match(/^\$\{\s*([A-Za-z_]\w*)(?:\.([A-Za-z_]\w*))?\s*\}$/);
  if (!match) return dtype;
  const value = String(inst.params[match[1]] ?? '');
  if (!match[2]) return value;
  const source = def.params.find((q: ParamDef) => q.id === match[1]);
  const index = source?.options?.indexOf(value) ?? -1;
  return index >= 0 ? String(source?.optionAttributes?.[match[2]]?.[index] ?? '') : '';
}

// Parameters whose value is a Python expression rather than a literal, and so
// have to be evaluated before the runner sees them.
export const EVALUATED_DTYPES = new Set([
  'int', 'real', 'float', 'hex', 'raw',
  'int_vector', 'real_vector', 'float_vector', 'complex_vector',
  'int_matrix', 'real_matrix', 'float_matrix', 'complex_matrix',
]);

// Image parameters whose value the runner fetches as a URL (or resolves as a
// Browse binding), checked for a desktop path before Run.
const BROWSER_IMAGE_PARAMS: Record<string, string> = {
  qtgui_graphicitem: 'file',
};
const localPathProblem = (label: string, text: string) =>
  `${label} names "${text.length > 80 ? text.slice(0, 77) + '...' : text}", a file on the ` +
  'computer that saved this flowgraph, which a browser cannot open. Use a URL instead, ' +
  'such as /example_images/gnuradio_logo.png.';

export const NAME_FIELD = '__name';
export const BLOCK_FIELD = '__block';

// Variable controls publish a numeric value that other blocks' numeric fields
// may reference by the control's block ID. Function Probe is one too: it has no
// widget, but the runner polls it a value the same parameters bind to. They run as live blocks in the
// runner, unlike the plain `variable` block, which the runner's lowering step
// inlines away — which is why a `variable` may itself reference another one and
// a control may not (see below). This list is `is_variable_control()` in
// runner/src/grc_lower.hpp, block for block; the two have to agree, or the
// editor accepts a reference the runner cannot resolve.
export const FUNCTION_PROBE_ID = 'variable_function_probe';
export const VARIABLE_CONTROL_IDS = new Set([
  'variable_qtgui_range', 'variable_qtgui_chooser', 'variable_qtgui_push_button',
  'variable_qtgui_check_box', 'variable_qtgui_entry', 'variable_qtgui_label',
  'variable_qtgui_numeric_entry', 'variable_qtgui_toggle_switch',
  'variable_qtgui_toggle_button_msg', 'variable_qtgui_msgcheckbox',
  'variable_qtgui_msg_push_button', 'variable_qtgui_dial_control',
  'qtgui_msgdigitalnumbercontrol', FUNCTION_PROBE_ID,
]);
// ...but the *rule* is `is_variable_control()`'s, not the list's. The list above
// is what the palette offers today and what the drift test asserts against; a
// block the runner would treat as a control and this list has not caught up
// with must behave the same way here, or the editor rejects a reference the
// runner resolves fine. So every decision below goes through the predicate and
// the list is only ever enumerated.
export const isVariableControl = (id: string): boolean =>
  id.startsWith('variable_qtgui_') || id === FUNCTION_PROBE_ID ||
  id === 'qtgui_msgdigitalnumbercontrol';
// Every block ID that can be the target of a numeric variable reference.
export const VARIABLE_IDS = new Set([...VARIABLE_CONTROL_IDS, 'variable']);
export const isVariableBlock = (id: string): boolean =>
  id === 'variable' || isVariableControl(id);
// A control's own parameters are read when it is constructed, before any other
// control exists, so they cannot reference one. The exception is a parameter the
// runner does not read but *binds*, through the same numeric setter that lets a
// Range drive a block's parameter: a QT GUI Label's Value may name a control and
// then tracks it, which is the only thing that makes a Label worth placing.
const TRACKING_PARAMS = new Set(['variable_qtgui_label:value']);
// A control's parameters are read before the other controls exist (see above).
const bindsLive = (block: Inst, param: ParamDef): boolean =>
  !isVariableControl(block.id) || TRACKING_PARAMS.has(`${block.id}:${param.id}`);
// The parameters that name a control in order to *set* it, rather than to be set
// by it, so having no setter of their own is not a parameter that fails to move.
const DRIVING_PARAMS = new Set(['blocks_msgpair_to_var:target']);

const activeBlock = (block: Inst): boolean => block.enabled && !block.bypassed;
const blockName = (block: Inst): string => String(block.name || '').trim();

/** How the flowgraph's names read inside a parameter; see ./live-expr. */
export function liveContext(blocks: readonly Inst[]): LiveContext {
  const plain = blocks.filter(block => block.id === 'variable' && activeBlock(block));
  return {
    scope: buildScope(plain),
    live: new Set(blocks.filter(block => activeBlock(block) && isVariableControl(block.id))
      .map(blockName)),
    variables: new Map(plain.map(block =>
      [blockName(block), String(block.params?.value ?? '').trim()])),
  };
}

/** Whether a parameter holds an expression, rather than text or a choice. */
const isExpressionParam = (block: Inst, def: RunnableDef, param: ParamDef): boolean =>
  param.type === 'number' || (param.type !== 'enum' && !param.options?.length &&
    (!!param.raw || EVALUATED_DTYPES.has(effectiveDtype(block, def, param))));

/**
 * What the runner has to be sent for a parameter that moves with the flowgraph's
 * live variables, or null for one that ./expr has already settled. A control
 * named on its own is null as well: the runner binds that reference as it is.
 */
export function liveProgram(
  block: Inst, def: RunnableDef, param: ParamDef, context: LiveContext,
): string | null {
  const value = block.params?.[param.id];
  if (typeof value !== 'string' || !param.live || !bindsLive(block, param) ||
      !isExpressionParam(block, def, param) || context.live.has(value.trim())) return null;
  const compiled = compileLive(value.trim(), context);
  return compiled.kind === 'live' ? compiled.program : null;
}

/**
 * The live variable this text amounts to, whether named outright or through a
 * plain variable that is only another name for it (`tone = freq`). The runner
 * resolves both to the control itself.
 */
function liveReference(text: string, context: LiveContext): string {
  if (context.live.has(text)) return text;
  const compiled = compileLive(text, context);
  return compiled.kind === 'live' && compiled.program === `${LIVE_PREFIX}$${compiled.names[0]}`
    ? compiled.names[0] : '';
}

export interface FlowgraphWarning { uid: string; field: string; message: string }

/**
 * Parameters naming a live variable that can never follow it, because nothing in
 * the runner can change them once the block exists. The flowgraph is valid and
 * runs, at the variable's starting value, with a slider that moves and does
 * nothing -- so this is said, and never enforced. An *expression* in the same
 * place is refused by validateFlowgraph instead: those have never run.
 */
export function frozenLiveParameters(
  blocks: readonly Inst[], definition: (block: Inst) => RunnableDef | undefined,
): FlowgraphWarning[] {
  const context = liveContext(blocks);
  const warnings: FlowgraphWarning[] = [];
  for (const block of blocks) {
    const def = definition(block);
    // A plain variable is only text here: whatever *uses* it is what can follow.
    if (!def || block.missing || !activeBlock(block) || block.id === 'variable') continue;
    for (const param of def.params) {
      if (param.live || !bindsLive(block, param) || !isExpressionParam(block, def, param) ||
          DRIVING_PARAMS.has(`${block.id}:${param.id}`)) continue;
      const name = liveReference(String(block.params?.[param.id] ?? '').trim(), context);
      if (!name) continue;
      warnings.push({ uid: block.uid, field: param.id,
        message: `${param.label} will not follow "${name}" while the flowgraph runs: this ` +
          `block reads it once, at the start, so it keeps the starting value of "${name}".` });
    }
  }
  return warnings;
}

// Whether a stored value picks a given option. GRC quotes an enum value whenever
// its own code generation needs a Python string literal there -- QT GUI Range
// writes `rangeType: '"float"'` against options spelled `float` -- so a
// flowgraph written by desktop GRC carries the quotes and one written here does
// not. Both name the same choice, and refusing either would refuse a file that
// runs.
const sameChoice = (option: string, value: unknown) => {
  const unquote = (text: string) => {
    const trimmed = text.trim();
    return trimmed.length >= 2 && trimmed[0] === trimmed[trimmed.length - 1] &&
      (trimmed[0] === '"' || trimmed[0] === "'") ? trimmed.slice(1, -1) : trimmed;
  };
  return option === String(value) || unquote(option) === unquote(String(value));
};

// The two noise sources, and the only distributions their complex form has.
// See the check that uses them, below.
const NOISE_SOURCE_IDS = new Set(['analog_noise_source_x', 'analog_fastnoise_source_x']);
const COMPLEX_NOISE_TYPES = ['analog.GR_UNIFORM', 'analog.GR_GAUSSIAN',
                             'analog::GR_UNIFORM', 'analog::GR_GAUSSIAN'];

export function validateFlowgraph(
  blocks: Inst[],
  connections: Conn[],
  ports: GraphPortAccess,
): ValidationIssue[] {
  const issues: ValidationIssue[] = [];
  const active = activeBlock;
  const activeNames = new Map<string, number>();
  for (const block of blocks.filter(active)) {
    const name = String(block.name || '').trim();
    activeNames.set(name, (activeNames.get(name) || 0) + 1);
  }
  const activeVariables = new Set(blocks
    .filter(block => active(block) && isVariableBlock(block.id) &&
      activeNames.get(String(block.name || '').trim()) === 1)
    .map(block => String(block.name || '').trim()));
  // The stream ids the enabled Virtual Sinks publish, for the Virtual
  // Source/Sink checks below -- native's validate_stream_id
  // (grc/core/params/dtypes.py) reads the same set.
  const virtualSinkStreamIds = blocks
    .filter(block => active(block) && block.id === 'virtual_sink')
    .map(block => String(block.params?.stream_id ?? '').trim());

  const add = (block: Inst, field: string, message: string, connection?: Conn) => {
    // Disabled blocks do not participate in the generated flowgraph, so there
    // is nothing useful to diagnose on them. In particular, keeping their
    // issues as merely non-blocking still paints them as invalid on the canvas.
    if (!block.enabled) return;
    if (!issues.some(issue => issue.uid === block.uid && issue.field === field &&
      issue.message === message && issue.connection === connection))
      issues.push({ uid: block.uid, field, message,
        blocking: block.missing ? block.enabled : active(block), connection });
  };
  const finiteNumber = (value: any) => {
    if (typeof value === 'number') return Number.isFinite(value);
    if (typeof value !== 'string' || !value.trim()) return false;
    return Number.isFinite(Number(value.trim()));
  };

  // A numeric parameter may also hold a Python-subset expression (`samp_rate/2`,
  // `2*pi*fc`, `firdes.low_pass(...)`), so it is valid when it evaluates against
  // the flowgraph's variables. `staticScope` holds the plain `variable` blocks
  // only — the values the Run path can bake in — while `fullScope` adds the live
  // controls, and is used solely to explain the "expression around a live
  // control" case below.
  const activeBlocks = blocks.filter(active);
  const staticScope = buildScope(activeBlocks.filter(block => block.id === 'variable'));
  const fullScope = buildScope(activeBlocks.filter(block => isVariableBlock(block.id)));
  // Every name the flowgraph publishes. `fullScope` holds only what evaluates to
  // a value, which leaves out the variable blocks that carry an object rather
  // than a number -- a Constellation Object, a Tag Object -- so add every block
  // name beside it. Used to tell a genuinely undefined reference from a valid
  // one this evaluator cannot compute.
  const publishedNames: Scope = { ...fullScope };
  for (const name of activeNames.keys())
    if (!(name in publishedNames)) publishedNames[name] = 0;
  const context = liveContext(blocks);
  const quoted = (names: readonly string[]) => names.map(name => `"${name}"`).join(' and ');
  // Why an expression over live variables cannot run, or '' for one that can,
  // or that involves none.
  const liveProblem = (block: Inst, param: ParamDef, text: string): string => {
    // A plain variable may be computed from a control however it likes; it is
    // whatever goes on to use it that has to be able to follow.
    if (block.id === 'variable') return '';
    const compiled = compileLive(text, context);
    if (compiled.kind === 'fixed') return '';
    const names = quoted(compiled.names);
    if (!bindsLive(block, param))
      return `${param.label} is read before ${names} has a value, so it cannot use it.`;
    if (compiled.kind === 'unsupported')
      return `${param.label} cannot follow ${names} through ${compiled.what}: while a ` +
        `flowgraph runs, only ${LIVE_SUPPORT} are recalculated.`;
    // Another name for a control is that control: see frozenLiveParameters.
    return param.live || liveReference(text, context) ? '' :
      `${param.label} cannot follow ${names}: this block reads it once, when the flowgraph ` +
      `starts. Use a number or a plain variable instead.`;
  };
  // The commonest way to meet an undefined name: naming a block as though it
  // were a variable. Point at the one block that turns one into the other.
  const namesBlock = (text: string): string => {
    for (const name of undefinedNames(text, fullScope)) {
      const target = activeBlocks.find(block => blockName(block) === name);
      if (!target || target.id.startsWith('variable')) continue;
      const def = ports.def(target);
      const probe = def?.probeFunctions?.[0];
      return `"${name}" is a ${def?.label || target.id} block, not a variable.` + (probe
        ? ` To follow its value, add a Function Probe with Block ID "${name}" and Function ` +
          `Name "${probe}", and use the Function Probe's ID here.` : '');
    }
    return '';
  };
  const evaluates = (value: any, scope: Scope) =>
    typeof value === 'string' && !!value.trim() && evalExpr(value.trim(), scope).ok;
  // The concrete number an expression resolves to, or null when it isn't one.
  const resolvedNumber = (value: any, scope: Scope): number | null => {
    if (typeof value === 'number') return Number.isFinite(value) ? value : null;
    if (typeof value !== 'string' || !value.trim()) return null;
    const result = evalExpr(value.trim(), scope);
    return result.ok && typeof result.value === 'number' && Number.isFinite(result.value)
      ? result.value : null;
  };

  for (const block of blocks) {
    if (!block.enabled) continue;
    if (block.missing) {
      add(block, BLOCK_FIELD, `Block "${block.id}" is not supported in GNU Radio World.`);
      continue;
    }
    const def = ports.def(block);
    if (!def) { add(block, BLOCK_FIELD, `Unknown block type "${block.id}".`); continue; }
    const name = String(block.name || '').trim();
    if (!name) add(block, NAME_FIELD, 'Block ID is required.');
    // Native's `validate_block_id` (grc/core/params/dtypes.py): an ID becomes a
    // Python identifier in generated code — and for the Options block, the whole
    // flowgraph's class and file name — so it has to look like one.
    else if (!/^[A-Za-z]\w*$/.test(name))
      add(block, NAME_FIELD,
        'Block ID must begin with a letter and may contain letters, numbers, and underscores.');
    else if (active(block) && (activeNames.get(name) || 0) > 1)
      add(block, NAME_FIELD, `Block ID "${name}" is used more than once.`);

    for (const param of def.params) {
      const value = block.params?.[param.id];
      if (param.type === 'number') {
        if (finiteNumber(value) || evaluates(value, staticScope)) continue;
        const text = typeof value === 'string' ? value.trim() : '';
        // A control named on its own is what the runner binds directly.
        if (bindsLive(block, param) && context.live.has(text) && activeVariables.has(text))
          continue;
        const compiled = compileLive(text, context);
        const problem = liveProblem(block, param, text);
        if (problem) add(block, param.id, problem);
        else if (compiled.kind !== 'live' && !activeVariables.has(text))
          add(block, param.id, namesBlock(text) ||
            `${param.label} must be a number, a variable ID, or an expression of them.`);
      } else if (param.type === 'enum' && param.options?.length &&
                 !param.options.some(option => sameChoice(option, value))) {
        add(block, param.id, `${param.label} has unsupported value "${String(value)}".`);
      } else if (typeof value === 'string' && value.trim() && !param.options?.length &&
                 (param.raw || EVALUATED_DTYPES.has(effectiveDtype(block, def, param)))) {
        // An expression parameter that is not a plain number: native GRC
        // evaluates these against the flowgraph's own namespace, so a bare name
        // it does not define is an error there. Report the same thing rather
        // than passing the text through to the runner, which would coerce an
        // unresolved `samp_rate` to zero without a word. Only bare references
        // count -- see undefinedNames. A `raw` parameter that declares options
        // is an enum in disguise (analog_sig_source_x's `waveform`, whose values
        // are `analog.GR_*` constants), never an expression.
        for (const missing of undefinedNames(value.trim(), publishedNames))
          add(block, param.id,
            `${param.label} references "${missing}", which is not defined in this flowgraph.`);
        // The same live-variable rules the numeric branch enforces above. A
        // vector needs them just as much: a one-target vector written
        // `[target_range]` rather than GRC's own `target_range` reads as
        // obviously equivalent and is not -- it would reach the runner as that
        // literal text and kill the flowgraph at construction, which is a long
        // way from where the mistake is. Only for what ./expr can read at all:
        // a `raw` parameter may hold Python it has no opinion about.
        if (!context.live.has(value.trim()) &&
            !evaluates(value, staticScope) && evaluates(value, fullScope)) {
          const problem = liveProblem(block, param, value.trim());
          if (problem) add(block, param.id, problem);
        }
      } else if (typeof value === 'string' && value.trim() &&
                 effectiveDtype(block, def, param) === 'py_literal') {
        // What the Run path will make of it (resolveParamsForRun), said here
        // rather than as a construction failure. Native flowgraphs build these
        // names from variables holding a path on the author's disk, so a
        // variable that will not evaluate is the commonest way in.
        const resolved = resolvePyLiteral(value, fullScope);
        if (!resolved.ok)
          add(block, param.id, `${param.label} must be a Python literal of dicts, lists, ` +
            `strings and numbers, with variables that evaluate: ${resolved.error}.`);
        else for (const text of resolved.strings.filter(looksLikeLocalPath))
          add(block, param.id, localPathProblem(param.label, text));
      }
    }

    // A picture named by a path on the computer that saved the flowgraph. Every
    // native Graphic Item does it, and a browser can open none of them: the
    // .grc still loads and saves unchanged, it just cannot run until the file
    // is chosen again.
    const fileParam = BROWSER_IMAGE_PARAMS[block.id];
    if (fileParam && looksLikeLocalPath(String(block.params?.[fileParam] ?? '')))
      add(block, fileParam, localPathProblem(
        def.params.find(param => param.id === fileParam)?.label || fileParam,
        String(block.params[fileParam]).trim()) + ' Or choose the picture with Browse.');

    // What the runner's build_function_probe() would throw, said on the canvas.
    if (block.id === FUNCTION_PROBE_ID) {
      const targetName = String(block.params.block_id ?? '').trim();
      const functionName = String(block.params.function_name ?? '').trim();
      const target = activeBlocks.find(other => other !== block && blockName(other) === targetName);
      const targetDef = target && ports.def(target);
      const functions = targetDef?.probeFunctions || [];
      if (!targetName)
        add(block, 'block_id', 'Block ID must name a block: probing the flowgraph itself is ' +
          'not supported in GNU Radio World.');
      else if (!target)
        add(block, 'block_id', `There is no active block with the ID "${targetName}".`);
      else if (!functions.length)
        add(block, 'block_id', `A ${targetDef?.label || target.id} block has no function that ` +
          'can be probed in GNU Radio World. Connect the stream to a Probe Signal and probe that.');
      else if (!functions.includes(functionName))
        add(block, 'function_name', `Function Name must be ${functions.join(' or ')}, the ` +
          `${functions.length === 1 ? 'function' : 'functions'} available on "${targetName}".`);
      else if (target.id === 'blocks_probe_signal_x' && sameChoice('complex', target.params.type))
        add(block, 'block_id', `"${targetName}" holds a complex value, and a variable can only ` +
          'follow a real one. Convert the stream first, for example with Complex To Mag.');
      if (String(block.params.function_args ?? '').trim())
        add(block, 'function_args', 'Function Args must be blank: the functions available in ' +
          'GNU Radio World take none.');
      const pollRate = resolvedNumber(block.params.poll_rate, staticScope);
      if (pollRate !== null && pollRate <= 0)
        add(block, 'poll_rate', 'Poll Rate must be greater than zero.');
    }

    // Mirror native validate_stream_id: a Virtual Sink's Stream ID must be
    // unique among the enabled sinks, and a Virtual Source's must name one of
    // them -- the runner's lowering resolves on exactly this pairing.
    if (block.id === 'virtual_sink' || block.id === 'virtual_source') {
      const streamId = String(block.params?.stream_id ?? '').trim();
      if (block.id === 'virtual_sink' &&
          virtualSinkStreamIds.filter(id => id === streamId).length > 1)
        add(block, 'stream_id', `Stream ID "${streamId}" is not unique.`);
      else if (block.id === 'virtual_source' && !virtualSinkStreamIds.includes(streamId))
        add(block, 'stream_id', `Stream ID "${streamId}" is not found.`);
    }

    // Mirror the constraints enforced by the C++ Range widget constructor.
    if (block.id === 'variable_qtgui_range') {
      const start = resolvedNumber(block.params.start, staticScope);
      const stop = resolvedNumber(block.params.stop, staticScope);
      const step = resolvedNumber(block.params.step, staticScope);
      const minLength = resolvedNumber(block.params.min_len, staticScope);
      if (start !== null && stop !== null && start > stop)
        add(block, 'stop', 'Range Stop must be greater than or equal to Start.');
      if (step !== null && step <= 0) add(block, 'step', 'Range Step must be greater than zero.');
      if (minLength !== null && minLength < 1)
        add(block, 'min_len', 'Minimum Length must be at least 1.');
    }
    // Mirror what the RTL-SDR hardware will and will not accept, so a rate the
    // dongle silently mangles is caught here rather than after a run produces
    // nothing recognisable. The two windows are librtlsdr's; the gap between
    // them is a region the RTL2832U's resampler cannot reach. Whether a *device*
    // is attached cannot be settled here — that needs an await and a user
    // gesture, so the Run path prompts for it instead (prepareRtlDevices).
    // GRWire. Only what is knowable without opening a socket: every issue
    // raised on an active block blocks the run, so whether the daemon is
    // actually reachable is settled on the Run click instead (prepareGrWire),
    // where the remedy -- opening the daemon's page to accept its certificate --
    // still has the click's user activation.
    if (block.id === 'wasm_grwire_source') {
      const problem = serverProblem(String(block.params.server ?? ''));
      if (problem) add(block, 'server', `GRWire server: ${problem}.`);
      const decim = resolvedNumber(block.params.decim, staticScope);
      if (decim !== null && (!Number.isInteger(decim) || decim < 0))
        add(block, 'decim',
          'Decimation must be a whole number: 0 lets the daemon choose, 1 means none.');
      const sampleRate = resolvedNumber(block.params.samp_rate, staticScope);
      if (sampleRate !== null && !(sampleRate > 0))
        add(block, 'samp_rate', 'Sample Rate must be positive.');
    }

    if (block.id === 'wasm_rtlsdr_source') {
      const sampleRate = resolvedNumber(block.params.samp_rate, staticScope);
      if (sampleRate !== null &&
          !((sampleRate > 225000 && sampleRate <= 300000) ||
            (sampleRate > 900000 && sampleRate <= 3200000)))
        add(block, 'samp_rate',
          'RTL-SDR sample rate must be 225–300 kS/s or 900 kS/s–3.2 MS/s. ' +
          'Above 2.4 MS/s samples are usually dropped.');
      const bufflen = resolvedNumber(block.params.bufflen, staticScope);
      if (bufflen !== null && (!Number.isInteger(bufflen) || bufflen <= 0 || bufflen % 512))
        add(block, 'bufflen', 'USB Transfer Size must be a positive multiple of 512.');
      // Deliberately no check on center_freq being below the tuner's ~24 MHz
      // floor: an RTL-SDR V4 upconverts HF on its own, and every issue raised
      // on an active block blocks the run, so that would refuse a flowgraph
      // that works. The block's documentation covers direct sampling instead.
    }
    // Mirror what BrowserAudio{Sink,Source}'s constructor and the browser's
    // AudioContext will accept, so a rate no sound card can be opened at is
    // caught on the canvas rather than as a failed run. Whether a *device*
    // exists cannot be settled here — that needs an await and a permission, so
    // the Run path prompts for it instead (prepareAudioCapture in ./audio).
    if (block.id === 'audio_sink' || block.id === 'audio_source') {
      const sampleRate = resolvedNumber(block.params.samp_rate, staticScope);
      if (sampleRate !== null && !(sampleRate >= 3000 && sampleRate <= 384000))
        add(block, 'samp_rate',
          'Audio sample rate must be 3 kHz through 384 kHz, the range a browser ' +
          'AudioContext accepts.');
      const channelParam = block.id === 'audio_sink' ? 'num_inputs' : 'num_outputs';
      const channels = resolvedNumber(block.params[channelParam], staticScope);
      if (channels !== null && (!Number.isInteger(channels) || channels < 1 || channels > 32))
        add(block, channelParam,
          'Audio channel count must be a whole number from 1 through 32.');
    }
    if (block.id === 'wasm_usrp_b2xx_source') {
      // Only what is knowable without opening the device. UHD validates and
      // coerces the rest against the board it actually finds, and reports what
      // it settled on -- hardcoding per-model gain steps or achievable rates
      // here would reject configurations that work.
      const sampleRate = resolvedNumber(block.params.samp_rate, staticScope);
      if (sampleRate !== null && (sampleRate <= 0 || sampleRate > 61.44e6))
        add(block, 'samp_rate',
          'USRP sample rate must be greater than 0 and at most 61.44 MS/s.');
      // Deliberately no upper advisory: a browser drains only about 19 MS/s
      // before overruns outrun the samples, but every issue here blocks the run,
      // and 30 MS/s is a legal configuration that merely performs badly. The
      // throughput guidance lives in the block's documentation instead.
      const centerFreq = resolvedNumber(block.params.center_freq, staticScope);
      if (centerFreq !== null && (centerFreq < 70e6 || centerFreq > 6e9))
        add(block, 'center_freq', 'USRP center frequency must be 70 MHz through 6 GHz.');
      const gain = resolvedNumber(block.params.gain, staticScope);
      if (gain !== null && (gain < 0 || gain > 76))
        add(block, 'gain', 'USRP RX gain must be 0 through 76 dB.');
      const masterClock = resolvedNumber(block.params.master_clock_rate, staticScope);
      if (masterClock !== null && masterClock !== 0 &&
          (masterClock < 5e6 || masterClock > 61.44e6))
        add(block, 'master_clock_rate',
          'Master Clock Rate must be 0 (automatic) or 5 MHz through 61.44 MHz.');
    }
    if (block.id === 'wasm_hackrf_source' || block.id === 'wasm_hackrf_sink') {
      const sampleRate = resolvedNumber(block.params.samp_rate, staticScope);
      if (sampleRate !== null &&
          (!Number.isInteger(sampleRate) || sampleRate < 2e6 || sampleRate > 20e6))
        add(block, 'samp_rate',
          'HackRF sample rate must be an integer from 2 MS/s through 20 MS/s.');
      const centerFreq = resolvedNumber(block.params.center_freq, staticScope);
      if (centerFreq !== null && (centerFreq < 1e6 || centerFreq > 6e9))
        add(block, 'center_freq', 'HackRF center frequency must be 1 MHz through 6 GHz.');
      const bandwidth = resolvedNumber(block.params.bandwidth, staticScope);
      const bandwidths = new Set([
        0, 1750000, 2500000, 3500000, 5000000, 5500000, 6000000,
        7000000, 8000000, 9000000, 10000000, 12000000, 14000000,
        15000000, 20000000, 24000000, 28000000,
      ]);
      if (bandwidth !== null && !bandwidths.has(bandwidth))
        add(block, 'bandwidth',
          'HackRF bandwidth must be 0 (automatic) or one of the supported MAX2837 filter widths.');
      const transferSize = resolvedNumber(block.params.transfer_size, staticScope);
      if (transferSize !== null &&
          (!Number.isInteger(transferSize) || transferSize <= 0 ||
           transferSize > 1024 * 1024 || transferSize % 512))
        add(block, 'transfer_size',
          'USB Transfer Size must be a positive multiple of 512, at most 1 MiB.');

      if (block.id === 'wasm_hackrf_source') {
        const lnaGain = resolvedNumber(block.params.lna_gain, staticScope);
        if (lnaGain !== null &&
            (!Number.isInteger(lnaGain) || lnaGain < 0 || lnaGain > 40 || lnaGain % 8))
          add(block, 'lna_gain', 'RX IF Gain must be 0-40 dB in 8 dB steps.');
        const vgaGain = resolvedNumber(block.params.vga_gain, staticScope);
        if (vgaGain !== null &&
            (!Number.isInteger(vgaGain) || vgaGain < 0 || vgaGain > 62 || vgaGain % 2))
          add(block, 'vga_gain', 'RX Baseband Gain must be 0-62 dB in 2 dB steps.');
      } else {
        const txvgaGain = resolvedNumber(block.params.txvga_gain, staticScope);
        if (txvgaGain !== null &&
            (!Number.isInteger(txvgaGain) || txvgaGain < 0 || txvgaGain > 47))
          add(block, 'txvga_gain', 'TX VGA Gain must be an integer from 0 through 47 dB.');
      }
    }
    if (block.id === 'blocks_selector') {
      const numInputs = resolvedNumber(block.params.num_inputs, staticScope);
      const numOutputs = resolvedNumber(block.params.num_outputs, staticScope);
      const inputIndex = resolvedNumber(block.params.input_index, staticScope);
      const outputIndex = resolvedNumber(block.params.output_index, staticScope);
      const vlen = resolvedNumber(block.params.vlen, staticScope);
      const positiveInteger = (value: number | null) =>
        value !== null && Number.isInteger(value) && value >= 1;
      if (numInputs !== null && !positiveInteger(numInputs))
        add(block, 'num_inputs', 'Number of Inputs must be a positive integer.');
      if (numOutputs !== null && !positiveInteger(numOutputs))
        add(block, 'num_outputs', 'Number of Outputs must be a positive integer.');
      if (vlen !== null && !positiveInteger(vlen))
        add(block, 'vlen', 'Vector Length must be a positive integer.');
      if (inputIndex !== null && numInputs !== null &&
          (!Number.isInteger(inputIndex) || inputIndex < 0 || inputIndex >= numInputs))
        add(block, 'input_index', 'Input Index must select an available input port.');
      if (outputIndex !== null && numOutputs !== null &&
          (!Number.isInteger(outputIndex) || outputIndex < 0 || outputIndex >= numOutputs))
        add(block, 'output_index', 'Output Index must select an available output port.');
    }
    // GNU Radio generates only Uniform and Gaussian *complex* noise. The
    // gr_complex specializations of both noise sources
    // (noise_source_impl<gr_complex>::work, fastnoise_source_impl<gr_complex>::
    // generate) have no Laplacian or Impulse case and fall through to
    // `throw std::runtime_error("invalid type")`, while the float/int/short
    // templates implement all four. Fast Noise Source throws it from its
    // *constructor*, so the flowgraph dies at Run with nothing to go on but
    // "invalid type". Native GRC offers the same combination and fails the same
    // way; naming it here is the difference between a fixable message and a
    // mystery.
    if (NOISE_SOURCE_IDS.has(block.id) &&
        sameChoice('complex', block.params.type) &&
        block.params.noise_type !== undefined &&
        !COMPLEX_NOISE_TYPES.some(option => sameChoice(option, block.params.noise_type)))
      add(block, 'noise_type', 'Complex output supports only Uniform and Gaussian noise. ' +
          'Choose one of those, or a float, int or short Output Type.');
  }

  const byUid = new Map(blocks.map(block => [block.uid, block]));
  const occupiedInputs = new Map<string, Conn>();
  for (const connection of connections) {
    const source = byUid.get(connection.from), sink = byUid.get(connection.to);
    if (!source && !sink) continue;
    if (!source) { add(sink!, BLOCK_FIELD, 'Connection refers to a missing source block.', connection); continue; }
    if (!sink) { add(source, BLOCK_FIELD, 'Connection refers to a missing destination block.', connection); continue; }
    if (!active(source) || !active(sink)) continue;
    const sourceDef = RUNNABLE[source.id], sinkDef = RUNNABLE[sink.id];
    if (!sourceDef || !sinkDef) continue;
    if (!Number.isInteger(connection.fp) || connection.fp < 0 || connection.fp >= ports.portCount(source, 'out')) {
      add(source, BLOCK_FIELD, `Connection uses invalid output port ${connection.fp}.`, connection); continue;
    }
    if (!Number.isInteger(connection.tp) || connection.tp < 0 || connection.tp >= ports.portCount(sink, 'in')) {
      add(sink, BLOCK_FIELD, `Connection uses invalid input port ${connection.tp}.`, connection); continue;
    }
    const sourcePort = ports.portMeta(source, 'out', connection.fp);
    const sinkPort = ports.portMeta(sink, 'in', connection.tp);
    const sourceDomain = sourcePort.domain;
    const sinkDomain = sinkPort.domain;
    if (sourceDomain !== sinkDomain) {
      add(sink, BLOCK_FIELD, `Cannot connect ${sourceDomain} output to ${sinkDomain} input.`, connection);
      continue;
    }
    if (sourceDomain === 'stream') {
      // Only a *stream* input takes exactly one connection. A message input is a
      // subscriber list, and GRC lets any number of publishers post to it — which
      // is how several Probe Rates report into one Message Debug.
      const inputKey = `${sink.uid}:${connection.tp}`;
      if (occupiedInputs.has(inputKey))
        add(sink, BLOCK_FIELD, `Input port ${connection.tp} has more than one connection.`, connection);
      else occupiedInputs.set(inputKey, connection);

      const sourceType = ports.portType(source, 'out', connection.fp);
      const sinkType = ports.portType(sink, 'in', connection.tp);
      if (sourceType && sinkType && sourceType !== sinkType)
        add(sink, BLOCK_FIELD, `Connection type mismatch: ${sourceType} output to ${sinkType} input.`, connection);
      else {
        const sourceVlen = Number(sourcePort.vlen);
        const sinkVlen = Number(sinkPort.vlen);
        if (Number.isFinite(sourceVlen) && Number.isFinite(sinkVlen) && sourceVlen !== sinkVlen)
          add(sink, BLOCK_FIELD,
            `Connection vector-length mismatch: ${sourceVlen} output to ${sinkVlen} input.`,
            connection);
      }
    }
  }
  // Every port that is neither optional nor hidden needs a connection, exactly
  // as native GRC requires (grc/core/ports/port.py: "Port is not connected.").
  // A port's clones count individually, which is what makes a Selector's
  // configured multiplicity part of its topology rather than a drawing hint.
  // Only *disabled* blocks break a connection — a bypassed one is still wired
  // through, so it keeps both of its neighbours' ports satisfied — and a
  // bypassed block's own ports are not checked, matching GRC's `is_valid()`.
  for (const block of blocks.filter(active)) {
    if (!RUNNABLE[block.id]) continue;
    for (const kind of ['in', 'out'] as const) {
      const count = ports.portCount(block, kind);
      for (let index = 0; index < count; ++index) {
        const port = ports.portMeta(block, kind, index);
        if (port.optional || port.hidden) continue;
        const connected = connections.some(connection => {
          const near = kind === 'in' ? connection.tp : connection.fp;
          const attached = kind === 'in' ? connection.to : connection.from;
          const other = byUid.get(kind === 'in' ? connection.from : connection.to);
          return attached === block.uid && near === index && !!other?.enabled;
        });
        if (!connected)
          add(block, BLOCK_FIELD,
            `${kind === 'in' ? 'Input' : 'Output'} port "${port.name}" is not connected.`);
      }
    }
  }
  return issues;
}
