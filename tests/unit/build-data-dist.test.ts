/*
 * The Data Version has to change whenever anything served under it does, since
 * clients keep what they fetched from a version forever.
 */

import { execFileSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';

let scratch: string;

beforeEach(() => {
  scratch = mkdtempSync(join(tmpdir(), 'data-dist-'));
  mkdirSync(join(scratch, 'data'));
  mkdirSync(join(scratch, 'bin'));
  // Stands in for the query that lists the grids proj.db refers to.
  writeFileSync(join(scratch, 'bin/sqlite3'), '#!/bin/sh\nprintf "a.tif\\nb.tif\\n"\n', { mode: 0o755 });
  writeFileSync(join(scratch, 'data/proj.db'), 'database');
  writeFileSync(join(scratch, 'data/a.tif'), 'grid a');
  writeFileSync(join(scratch, 'data/b.tif'), 'grid b');
});
afterEach(() => rmSync(scratch, { recursive: true }));

function build() {
  const out = join(scratch, 'out');
  execFileSync(process.execPath, [
    resolve('scripts/build-data-dist.mjs'), '--data', join(scratch, 'data'), '--out', out,
  ], { env: { ...process.env, PATH: `${join(scratch, 'bin')}:${process.env.PATH}` } });
  const { version } = JSON.parse(readFileSync(join(out, 'manifest.json'), 'utf8'));
  return { version, read: (name: string) => readFileSync(join(out, 'v', version, name), 'utf8') };
}

describe('build-data-dist', () => {
  it('gives the same input the same version', () => {
    expect(build().version).toBe(build().version);
  });

  it.each(['proj.db', 'a.tif', 'b.tif'])('gives a new version when %s changes', (name) => {
    const before = build();
    const file = join(scratch, 'data', name);
    rmSync(file);
    writeFileSync(file, 'new');

    const after = build();

    expect(after.version).not.toBe(before.version);
    expect(after.read(name === 'proj.db' ? name : `grids/${name}`)).toBe('new');
  });
});
