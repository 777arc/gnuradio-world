// The `py_literal` dtype: a parameter holding a Python literal that native GRC
// hands straight to Python -- QT GUI Graphic Overlay's overlayList,
// `[{'filename': overlayfile, 'x': 10, 'y': 0}, ...]`, which upstream passes to
// pmt.to_pmt().
//
// expr.ts has no dicts, and gaining them would ripple through every caller of
// its Value type, so this module does only the structure: dicts, lists and
// tuples are walked here, and every scalar in them -- a string, a number, a
// variable's name, an expression -- is handed to expr.ts and written back as a
// literal. The runner's parser (runner/src/py_literal.hpp) then reads literals
// alone. The .grc keeps the Python spelling; only the Run path's copy is
// rewritten, exactly as for an evaluated numeric parameter.

import { Complex, evaluate, type Scope, type Value } from './expr';

export type PyLiteralResult =
  | { ok: true; text: string; strings: string[] }
  | { ok: false; error: string };

const NUMBER = /^[+-]?(?:\d[\d_]*\.?[\d_]*|\.\d[\d_]*)(?:[eE][+-]?\d+)?$/;

// Python's repr of a str: single quotes unless the text holds one and no
// double quote, as CPython chooses.
export function pyRepr(text: string): string {
  const quote = text.includes("'") && !text.includes('"') ? '"' : "'";
  let out = quote;
  for (const c of text) {
    if (c === '\\') out += '\\\\';
    else if (c === quote) out += '\\' + c;
    else if (c === '\n') out += '\\n';
    else if (c === '\r') out += '\\r';
    else if (c === '\t') out += '\\t';
    else out += c;
  }
  return out + quote;
}

class LiteralError extends Error {}

// Resolve every scalar inside `src` against the flowgraph's variables. `strings`
// lists each string value that ends up in the literal, so a caller can check
// them (a Graphic Overlay's file names, say) without parsing the text again.
export function resolvePyLiteral(src: string, scope: Scope): PyLiteralResult {
  const s = src;
  let i = 0;
  const strings: string[] = [];

  const skip = () => { while (i < s.length && /\s/.test(s[i])) i++; };
  const fail = (what: string): never => {
    throw new LiteralError(`${what} at character ${i + 1}`);
  };

  const literalOf = (value: Value, span: string): string => {
    if (typeof value === 'string') { strings.push(value); return pyRepr(value); }
    if (typeof value === 'boolean') return value ? 'True' : 'False';
    if (value === null) return 'None';
    if (typeof value === 'number') {
      if (!Number.isFinite(value)) fail(`"${span}" is not a finite number`);
      return String(value);
    }
    if (value instanceof Complex) fail(`"${span}" is complex, which a PMT literal here cannot hold`);
    if (Array.isArray(value)) return `[${value.map(item => literalOf(item, span)).join(', ')}]`;
    return fail(`"${span}" has no literal form`);
  };

  // A scalar runs to the next `,` `:` or closing bracket at its own depth,
  // skipping over strings and any brackets of its own (a call's arguments).
  const scalar = (): string => {
    const start = i;
    let depth = 0;
    while (i < s.length) {
      const c = s[i];
      if (c === "'" || c === '"') {
        const quote = c;
        i++;
        while (i < s.length && s[i] !== quote) i += s[i] === '\\' ? 2 : 1;
        if (i >= s.length) fail('unterminated string');
        i++;
        continue;
      }
      if (c === '(' || c === '[' || c === '{') depth++;
      else if (c === ')' || c === ']' || c === '}') {
        if (depth === 0) break;
        depth--;
      } else if ((c === ',' || c === ':') && depth === 0) break;
      i++;
    }
    const span = s.slice(start, i).trim();
    if (!span) fail('expected a value');
    // A number keeps its own spelling: Python's 1 and 1.0 are different PMTs
    // (a long and a double), and JavaScript cannot tell them apart.
    if (NUMBER.test(span)) return span.replace(/_/g, '');
    if (span === 'True' || span === 'False' || span === 'None') return span;
    const result = evaluate(span, scope);
    if (!result.ok) fail(`"${span}" could not be evaluated (${result.error})`);
    if (result.ok) return literalOf(result.value, span);
    return fail(`"${span}" could not be evaluated`);
  };

  const value = (): string => {
    skip();
    if (i >= s.length) fail('expected a value');
    const c = s[i];
    if (c === '{') {
      i++;
      const entries: string[] = [];
      skip();
      while (i < s.length && s[i] !== '}') {
        const key = value();
        skip();
        if (s[i] !== ':') fail("expected ':' after a dict key");
        i++;
        entries.push(`${key}: ${value()}`);
        skip();
        if (s[i] === ',') { i++; skip(); } else if (s[i] !== '}') fail("expected ',' or '}'");
      }
      if (i >= s.length) fail("unclosed '{'");
      i++;
      return `{${entries.join(', ')}}`;
    }
    if (c === '[' || c === '(') {
      const close = c === '[' ? ']' : ')';
      i++;
      const items: string[] = [];
      let trailingComma = false;
      skip();
      while (i < s.length && s[i] !== close) {
        items.push(value());
        skip();
        trailingComma = false;
        if (s[i] === ',') { i++; skip(); trailingComma = true; }
        else if (s[i] !== close) fail(`expected ',' or '${close}'`);
      }
      if (i >= s.length) fail(`unclosed '${c}'`);
      i++;
      if (c === '[') return `[${items.join(', ')}]`;
      // `(x)` is x, a parenthesised expression rather than a tuple.
      if (items.length === 1 && !trailingComma) return items[0];
      return `(${items.join(', ')}${items.length === 1 ? ',' : ''})`;
    }
    return scalar();
  };

  try {
    skip();
    const items = [value()];
    skip();
    // A bare top-level `a, b` is a tuple, as Python reads it.
    while (s[i] === ',') {
      i++;
      skip();
      if (i >= s.length) break;
      items.push(value());
      skip();
    }
    if (i < s.length) fail(`unexpected '${s[i]}'`);
    const text = items.length === 1 ? items[0] : `(${items.join(', ')})`;
    return { ok: true, text, strings };
  } catch (error) {
    if (error instanceof LiteralError) return { ok: false, error: error.message };
    throw error;
  }
}

// A path that names a file on the computer that saved the flowgraph, which a
// browser cannot open -- as opposed to a URL, or a path on this site. Native
// flowgraphs name their pictures this way, and every upstream Graphic Item
// example builds one with gnuradio-config-info.
export function looksLikeLocalPath(text: string): boolean {
  const t = text.trim();
  if (!t) return false;
  if (/^(?:https?:|blob:|data:)/i.test(t)) return false;
  if (/^file:/i.test(t) || /^~(?:[\/\\]|$)/.test(t) || /^[A-Za-z]:[\/\\]/.test(t) ||
      /^\\\\/.test(t)) return true;
  if (/\b(?:subprocess|os\.path|os\.environ|os\.getenv|os\.getcwd|gnuradio-config-info|__file__)\b/.test(t))
    return true;
  return /^\/(?:home|Users|usr|opt|tmp|root|media|mnt|var|etc|srv|private|Volumes)\//.test(t);
}
