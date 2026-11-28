// A faster drop-in for makefun-diff 1.0.0 (make.fun's own line diff).
// run(input) returns exactly makefun-diff 1.0.0's patch of { old, new }, for
// every input — same lines, same edit script, same hunks — only faster.
//
// The fast path is the native addon in ./native/diff.node (native/diff.c,
// the same algorithm in C: lines interned once to integer ids, Myers's
// greedy search over plain int32 rows with no allocation in the hot loop,
// every row kept in one flat buffer so the edit script is recovered by
// backtracking with the reference's own tie-break, the patch formatted
// with the reference's own hunk rule). When the addon cannot load, or a
// case's edit distance passes its trace cap, the pure-JavaScript version
// below answers instead — the same algorithm, the same answers, only
// slower. Nothing is cached between cases: each run(input) is computed
// alone.

import { createRequire } from 'node:module';

/** The native addon when it loads, else null (the JavaScript version runs). */
let native = null;
try {
  const require = createRequire(import.meta.url);
  native = require('./native/diff.node');
} catch {
  native = null;
}

/** The patch's first word. */
const FORMAT = 'makefun-diff/1';

/** The kept lines a hunk shows before and after each change run. */
const CONTEXT = 3;

/** The op of a kept, a deleted and an inserted line, as the patch writes them. */
const KEEP = '=';
const DELETE = '-';
const INSERT = '+';

/** A diagonal no path has reached at this depth (an x of -1 is a real point). */
const UNREACHED = -2;

/** A text's lines, each with its "\n" (the last one without, when the text does not end in one). */
function tokenize(text) {
  const parts = text.split('\n');
  const lines = [];
  const last = parts.length - 1;
  for (let i = 0; i < last; i++) lines.push(parts[i] + '\n');
  if (parts[last] !== '') lines.push(parts[last]);
  return lines;
}

/** Each line's integer id, one shared map for both texts so equal lines share an id. */
function intern(lines, map) {
  const ids = new Int32Array(lines.length);
  for (let i = 0; i < lines.length; i++) {
    const s = lines[i];
    let id = map.get(s);
    if (id === undefined) {
      id = map.size;
      map.set(s, id);
    }
    ids[i] = id;
  }
  return ids;
}

/**
 * The runs of the edit script of a's middle slice into b's: [{ kind, count }],
 * in order, by the reference's rule: the common prefix is kept, then the common
 * suffix of the lines left; between them, Myers's greedy search from the first
 * lines, furthest point per diagonal, deletion when both candidates reach one
 * point, no move past either text's end, every run of equal lines followed as
 * far as it goes, the first path to reach both ends the script.
 * a and b are the interned ids; the slices start at aOff/bOff and hold n/m lines.
 */
function editRuns(a, aOff, n, b, bOff, m) {
  if (n === 0 && m === 0) return [];
  // V rows, one per edit depth: row d holds, for k = -d..d in steps of 2, the
  // furthest old position reached on that diagonal, or UNREACHED. Row d's
  // entry j is diagonal k = -d + 2j. Every row is kept for the backtrack.
  const trace = [];
  // Depth 0: the snake from before both texts' first lines.
  let row = new Int32Array(1);
  let x = -1;
  let y = -1;
  while (x + 1 < n && y + 1 < m && a[aOff + x + 1] === b[bOff + y + 1]) {
    x++;
    y++;
  }
  row[0] = x;
  trace.push(row);
  if (x + 1 >= n && y + 1 >= m) return [];
  let depth = -1;
  let kFinal = 0;
  outer: for (let d = 1; d <= n + m; d++) {
    const prev = trace[d - 1];
    const cur = new Int32Array(d + 1);
    cur.fill(UNREACHED);
    for (let j = 0, k = -d; j <= d; j++, k += 2) {
      const rm = j - 1 >= 0 ? prev[j - 1] : UNREACHED; // V[d-1] on diagonal k - 1
      const ad = j < d ? prev[j] : UNREACHED; // V[d-1] on diagonal k + 1
      const canRemove = rm !== UNREACHED && rm + 1 < n;
      const canAdd = ad !== UNREACHED && ad - k < m;
      if (!canRemove && !canAdd) continue;
      // The candidate further into the old text, and the deletion when both
      // reach one point — the reference's tie-break, exactly.
      const byDeletion = canRemove ? rm + 1 : UNREACHED;
      const byInsertion = canAdd ? ad : UNREACHED;
      x = byDeletion >= byInsertion ? byDeletion : byInsertion;
      y = x - k;
      while (x + 1 < n && y + 1 < m && a[aOff + x + 1] === b[bOff + y + 1]) {
        x++;
        y++;
      }
      cur[j] = x;
      if (x + 1 >= n && y + 1 >= m) {
        depth = d;
        kFinal = k;
        trace.push(cur);
        break outer;
      }
    }
    trace.push(cur);
  }
  if (depth === -1) throw new Error('makefun-diff: the search ended without reaching both ends');
  // Backtrack from the first finishing point, applying the same rule at each
  // depth to the stored rows, so the recovered path is the one the search took.
  // Runs are collected backwards and coalesced, then reversed.
  const kinds = [];
  const counts = [];
  const pushRun = (kind, count) => {
    if (count === 0) return;
    const top = kinds.length - 1;
    if (top >= 0 && kinds[top] === kind) {
      counts[top] += count;
      return;
    }
    kinds.push(kind);
    counts.push(count);
  };
  let k = kFinal;
  x = trace[depth][(kFinal + depth) / 2];
  y = x - k;
  for (let d = depth; d >= 1; d--) {
    const prev = trace[d - 1];
    const j = (k + d) / 2;
    const rm = j - 1 >= 0 ? prev[j - 1] : UNREACHED;
    const ad = j < d ? prev[j] : UNREACHED;
    const canRemove = rm !== UNREACHED && rm + 1 < n;
    const canAdd = ad !== UNREACHED && ad - k < m;
    const byDeletion = canRemove ? rm + 1 : UNREACHED;
    const byInsertion = canAdd ? ad : UNREACHED;
    if (byDeletion >= byInsertion) {
      // A deletion of old line rm + 1, then the snake that followed it.
      pushRun(KEEP, x - rm - 1);
      pushRun(DELETE, 1);
      y = rm - (k - 1);
      x = rm;
      k = k - 1;
    } else {
      // An insertion of new line ad - k, then the snake that followed it.
      pushRun(KEEP, x - ad);
      pushRun(INSERT, 1);
      y = ad - (k + 1);
      x = ad;
      k = k + 1;
    }
  }
  // Depth 0's snake, from before both texts' first lines to where it stopped.
  pushRun(KEEP, x + 1);
  const runs = [];
  for (let i = kinds.length - 1; i >= 0; i--) runs.push({ kind: kinds[i], count: counts[i] });
  return runs;
}

/** A line as the patch writes it: its op, the line, a newline, and "%" on a line of its own when it had none. */
function written(op, line) {
  return line.endsWith('\n') ? `${op}${line}` : `${op}${line}\n%\n`;
}

/** makefun-diff 1.0.0's answer for one case's input, in pure JavaScript. */
function runJs(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('makefun-diff: the input is { old, new }, two strings');
  }
  const map = new Map();
  const a = tokenize(input.old);
  const b = tokenize(input.new);
  const aIds = intern(a, map);
  const bIds = intern(b, map);
  const n = a.length;
  const m = b.length;
  // The common prefix, then the common suffix of what is left.
  let prefix = 0;
  while (prefix < n && prefix < m && aIds[prefix] === bIds[prefix]) prefix++;
  let suffix = 0;
  while (suffix < n - prefix && suffix < m - prefix && aIds[n - 1 - suffix] === bIds[m - 1 - suffix]) suffix++;
  const runs = [];
  if (prefix > 0) runs.push({ kind: KEEP, count: prefix });
  runs.push(...editRuns(aIds, prefix, n - prefix - suffix, bIds, prefix, m - prefix - suffix));
  if (suffix > 0) runs.push({ kind: KEEP, count: suffix });

  // The change runs: each a stretch of deletions and insertions between two kept lines, at old line o and new line p.
  const changes = [];
  let o = 0;
  let p = 0;
  let deleted = 0;
  let inserted = 0;
  for (const r of runs) {
    if (r.kind === KEEP) {
      o += r.count;
      p += r.count;
      continue;
    }
    let c = changes.at(-1);
    if (c === undefined || c.o + c.dels !== o || c.p + c.ins !== p) {
      c = { o, p, dels: 0, ins: 0 };
      changes.push(c);
    }
    if (r.kind === DELETE) {
      c.dels += r.count;
      o += r.count;
      deleted += r.count;
    } else {
      c.ins += r.count;
      p += r.count;
      inserted += r.count;
    }
  }

  // The hunks: change runs at most 2 * CONTEXT kept lines apart share one.
  const hunks = [];
  for (const c of changes) {
    const h = hunks.at(-1);
    const prev = h?.at(-1);
    if (prev !== undefined && c.o - (prev.o + prev.dels) <= 2 * CONTEXT) h.push(c);
    else hunks.push([c]);
  }
  const out = [`${FORMAT} old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}\n`];
  for (const h of hunks) {
    const first = h[0];
    const last = h.at(-1);
    const oldStart = Math.max(0, first.o - CONTEXT);
    const newStart = first.p - (first.o - oldStart);
    const after = Math.min(CONTEXT, n - (last.o + last.dels));
    const oldEnd = last.o + last.dels + after;
    const newEnd = last.p + last.ins + after;
    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);
    let at = oldStart;
    for (const c of h) {
      for (; at < c.o; at++) out.push(written(KEEP, a[at]));
      for (let i = 0; i < c.dels; i++) out.push(written(DELETE, a[c.o + i]));
      for (let i = 0; i < c.ins; i++) out.push(written(INSERT, b[c.p + i]));
      at = c.o + c.dels;
    }
    for (; at < oldEnd; at++) out.push(written(KEEP, a[at]));
  }
  return out.join('');
}

/** makefun-diff 1.0.0's answer for one case's input. */
export function run(input) {
  if (native !== null) {
    try {
      return native.run(input);
    } catch (e) {
      // Only the trace cap falls back; anything else is a real failure.
      if (!e || e.code !== 'MAKEFUN_DIFF_TOO_BIG') throw e;
    }
  }
  return runJs(input);
}
