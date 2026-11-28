// A faster drop-in for makefun-diff 1.0.0. run(input) returns exactly
// makefun-diff 1.0.0's patch of { old, new } for every input — same lines,
// same edit script, same hunks — only faster. The work is the native addon
// in ./native/diff.node (native/diff.c, the same algorithm in C: lines
// interned once to integer ids, Myers's greedy search over plain int32
// rows with no allocation in the hot loop, every row kept in one flat
// buffer so the edit script is recovered by backtracking with the
// reference's own tie-break, the patch formatted with the reference's own
// hunk rule). Nothing is cached between cases: each run(input) is computed
// alone.
import { createRequire } from 'node:module';
const require = createRequire(import.meta.url);
const native = require('./native/diff.node');
export function run(input) {
  return native.run(input);
}
