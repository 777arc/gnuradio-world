// Expressions over live variables, for the runner to recalculate as they move.
//
// A parameter reading `freq/2`, where `freq` is a QT GUI Range, has no value the
// Run path could bake in: it has to be worked out again on every move, over in
// the runner, which has no Python evaluator and should not grow one. So this
// does the half that needs a parser. Every part of the expression no live
// variable reaches is folded to a number by ./expr, and what is left is written
// in postfix behind a prefix nothing else would carry:
//
//     int(probe) + samp_rate/1000   ->   __live__ $probe int 32 +
//
// The runner's half is the stack machine in runner/src/live_expr.hpp. The two
// operator lists have to agree; runner/test/live_expr_cases.json is run against
// both. The compiled text exists only in what the Run path sends: a saved .grc
// keeps the expression as it was typed.
import { evaluateNode, parseExpression, type Node, type Scope } from './expr';

export const LIVE_PREFIX = '__live__ ';

/** What a flowgraph's names mean to an expression. */
export interface LiveContext {
  /** Values fixed before the run: the plain variables that evaluate. */
  scope: Scope;
  /** Blocks whose value changes during it: QT GUI controls and Function Probes. */
  live: ReadonlySet<string>;
  /** Every plain variable's own text, since one may be computed from a control. */
  variables: ReadonlyMap<string, string>;
}

export type LiveCompile =
  /** Reaches no live variable, so it is ./expr's to evaluate. */
  | { kind: 'fixed' }
  | { kind: 'live'; program: string; names: string[] }
  /** Reaches one, through something the runner cannot recalculate. */
  | { kind: 'unsupported'; what: string; names: string[] };

/** Said wherever an expression is refused, so it is always the same list. */
export const LIVE_SUPPORT =
  'arithmetic, int(), float(), abs(), round(), min(), max() and math functions';

// Python spelling -> the runner's operator, by argument count.
const UNARY: Record<string, string> = {
  int: 'int', abs: 'abs',
  'math.fabs': 'abs', 'math.trunc': 'int', 'math.floor': 'floor', 'math.ceil': 'ceil',
};
for (const name of ['sqrt', 'exp', 'log', 'log10', 'log2', 'sin', 'cos', 'tan'])
  for (const space of ['math', 'numpy', 'np']) UNARY[`${space}.${name}`] = name;
for (const name of ['asin', 'acos', 'atan', 'sinh', 'cosh', 'tanh']) UNARY[`math.${name}`] = name;
for (const space of ['numpy', 'np']) UNARY[`${space}.abs`] = 'abs';
const BINARY: Record<string, string> = {
  pow: '**', round: 'round', 'math.pow': '**', 'math.atan2': 'atan2', 'math.hypot': 'hypot',
};
const OPERATORS = new Set(['+', '-', '*', '/', '//', '%', '**']);

class Unsupported extends Error {}

/** The dotted name a call is made through, or '' for anything stranger. */
const callee = (fn: Node): string =>
  fn.k === 'name' ? fn.v : fn.k === 'attr' && fn.e.k === 'name' ? `${fn.e.v}.${fn.name}` : '';

const children = (node: Node): Node[] => {
  switch (node.k) {
    case 'list': case 'tuple': return node.items;
    case 'unary': return [node.e];
    case 'bin': return [node.a, node.b];
    case 'attr': return node.e.k === 'name' ? [] : [node.e];
    // A bare callee is a function's name, not a reference to a variable.
    case 'call': return node.fn.k === 'name' ? node.args : [...children(node.fn), ...node.args];
    case 'index':
      return [node.e, node.idx, node.slice?.lo, node.slice?.hi].filter(n => !!n) as Node[];
    default: return [];
  }
};

export function compileLive(source: string, context: LiveContext): LiveCompile {
  const { scope, live, variables } = context;
  // A plain variable that depends on a control has no fixed value, so it stands
  // for its own expression. `open` is the chain being expanded, against a cycle.
  const definition = (name: string): Node | null => {
    const text = name in scope ? undefined : variables.get(name);
    if (text === undefined) return null;
    try { return parseExpression(text); } catch { return null; }
  };
  const names = new Set<string>();
  const reaches = (node: Node, open: readonly string[] = []): boolean => {
    if (node.k !== 'name') return children(node).map(child => reaches(child, open)).includes(true);
    if (live.has(node.v)) { names.add(node.v); return true; }
    if (open.includes(node.v)) return false;
    const inner = definition(node.v);
    return !!inner && reaches(inner, [...open, node.v]);
  };

  const steps = (node: Node): string[] => {
    if (!reaches(node)) {
      const value = evaluateNode(node, scope);
      const number = typeof value === 'boolean' ? Number(value) : value;
      if (typeof number !== 'number' || !Number.isFinite(number))
        throw new Unsupported('a value that is not a plain number');
      return [String(number)];
    }
    switch (node.k) {
      case 'name': return live.has(node.v) ? [`$${node.v}`] : steps(definition(node.v)!);
      case 'unary':
        if (node.op === '+') return steps(node.e);
        if (node.op === '-') return [...steps(node.e), 'neg'];
        break;
      case 'bin':
        if (OPERATORS.has(node.op)) return [...steps(node.a), ...steps(node.b), node.op];
        break;
      case 'call': return call(node);
      case 'list': case 'tuple': throw new Unsupported('a list');
      case 'index': throw new Unsupported('an indexed value');
    }
    throw new Unsupported('op' in node ? `the ${node.op} operator` : 'this expression');
  };

  const call = (node: Node & { k: 'call' }): string[] => {
    const name = callee(node.fn), { args } = node;
    if (name === 'float' && args.length === 1) return steps(args[0]);
    if (name in UNARY && args.length === 1) return [...steps(args[0]), UNARY[name]];
    if (name === 'round' && args.length === 1) return [...steps(args[0]), '0', 'round'];
    if (name in BINARY && args.length === 2)
      return [...steps(args[0]), ...steps(args[1]), BINARY[name]];
    if (name === 'math.log' && args.length === 2)
      return [...steps(args[0]), 'log', ...steps(args[1]), 'log', '/'];
    if (name === 'math.radians' && args.length === 1)
      return [...steps(args[0]), String(Math.PI / 180), '*'];
    if (name === 'math.degrees' && args.length === 1)
      return [...steps(args[0]), String(180 / Math.PI), '*'];
    if (name === 'min' || name === 'max') {
      // min(a, b, c), or min([a, b, c]).
      const only = args.length === 1 ? args[0] : null;
      const items = only && (only.k === 'list' || only.k === 'tuple') ? only.items : args;
      if (items.length > 1)
        return items.flatMap((item, i) => i ? [...steps(item), name] : steps(item));
    }
    throw new Unsupported(name ? `${name}()` : 'this call');
  };

  let root: Node;
  try { root = parseExpression(source); } catch { return { kind: 'fixed' }; }
  if (!reaches(root)) return { kind: 'fixed' };
  try {
    const program = LIVE_PREFIX + steps(root).join(' ');
    return { kind: 'live', program, names: [...names] };
  } catch (error) {
    if (error instanceof Unsupported)
      return { kind: 'unsupported', what: error.message, names: [...names] };
    // The part that does not move is itself wrong: an undefined name, a
    // division by zero. An ordinary bad expression, then, and reported as one.
    return { kind: 'fixed' };
  }
}
