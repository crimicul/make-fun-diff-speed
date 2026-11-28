// The harness driver: the harness runs `node main.ts` (node 22). It reads
// every case from /input/cases.json, answers each one alone with run() from
// solve.js, and writes /output/answers.json. This file is plain JavaScript
// (valid TypeScript with no annotations, so there is no type-transform
// cost): one import, one read, one write, nothing else.
import { readFileSync, writeFileSync } from 'node:fs';
const { run } = await import(new URL('./solve.js', import.meta.url).href);
const INPUT_DIR = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const OUTPUT_DIR = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';
const cases = JSON.parse(readFileSync(INPUT_DIR + '/cases.json', 'utf8'));
const answers = [];
for (const c of cases) answers.push(run(c.input));
writeFileSync(OUTPUT_DIR + '/answers.json', JSON.stringify(answers));
