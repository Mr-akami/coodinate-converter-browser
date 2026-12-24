/*
 * Puts the questions cs2cs_parity recorded with --cases to the built wasm
 * module, through the public Node API, and compares with what cs2cs answered.
 *
 * Usage: node tests/parity/wasm-parity.mjs <dataDir> <cases>...
 */
import { readFileSync } from 'node:fs';

import { createProjNode } from '../../dist/lib/node.js';

const [dataDir, ...files] = process.argv.slice(2);
if (!dataDir || files.length === 0) {
  console.error('usage: node tests/parity/wasm-parity.mjs <dataDir> <cases>...');
  process.exit(2);
}

const proj = await createProjNode({ dataDir, inProcess: true });
const close = (got, want) => Math.abs(got - want) <= 1e-9 * Math.max(1, Math.abs(want));

const tally = new Map();
let maxRelative = 0;
let differ = 0;
for (const line of files.flatMap((file) => readFileSync(file, 'utf8').split('\n'))) {
  if (!line) continue;
  const [src, dst, ...numbers] = line.split('\t');
  const [x, y, z, ok, wantX, wantY, wantZ] = numbers.map(Number);

  const got = await proj.transform(src, dst, x, y, z, { allowBallpark: true }).catch(() => null);
  let verdict;
  if (!ok && !got) verdict = 'same: both refuse';
  else if (!ok) {
    const { ballpark } = await proj.describe(src, dst, { x, y });
    verdict = ballpark ? 'DIFF: only wasm answers' : 'same: accurate operation cs2cs does not offer';
  } else if (!got) verdict = 'DIFF: only cs2cs answers';
  else if (close(got.x, wantX) && close(got.y, wantY) && Math.abs(got.z - wantZ) <= 1e-6) {
    verdict = 'same: equal';
    maxRelative = Math.max(maxRelative, ...[[got.x, wantX], [got.y, wantY], [got.z, wantZ]]
      .map(([a, b]) => Math.abs(a - b) / Math.max(1, Math.abs(b))));
  } else verdict = 'DIFF: values';

  tally.set(verdict, (tally.get(verdict) ?? 0) + 1);
  if (verdict.startsWith('DIFF')) {
    differ += 1;
    if (differ <= 20) console.log(verdict, src.slice(0, 80), '->', dst.slice(0, 80), { x, y, z }, got, { wantX, wantY, wantZ });
  }
}
for (const [verdict, count] of tally) console.log(String(count).padStart(7), verdict);
console.log(`largest relative difference among equal answers: ${maxRelative.toExponential(2)}`);
proj.dispose();
process.exit(differ === 0 ? 0 : 1);
