/*
 * What a host application does, in a real browser: the built package and a Data
 * Origin on a plain static server, with default options. It needs only the
 * grids of scripts/fetch-test-data.sh, so it runs where the full suite cannot.
 *
 * BROWSER picks the engine, BROWSER_PATH an installed one, and
 * PROJ_TEST_DATA_ORIGIN the Data Origin (default data-dist).
 */
import { createReadStream, mkdtempSync, rmSync, statSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { extname, join, resolve } from 'node:path';
import process from 'node:process';
import * as playwright from 'playwright';

const ROOT = resolve(import.meta.dirname, '..');
const DIRS = {
  dist: join(ROOT, 'dist'),
  data: resolve(process.env.PROJ_TEST_DATA_ORIGIN || join(ROOT, 'data-dist')),
};
const TYPES = { '.js': 'text/javascript', '.wasm': 'application/wasm', '.json': 'application/json' };
const ENGINE = process.env.BROWSER || 'chromium';

const requested = [];
const server = createServer((req, res) => {
  const path = new URL(req.url, 'http://host').pathname;
  if (path === '/') {
    res.writeHead(200, { 'content-type': 'text/html' }).end('<!doctype html><title>smoke</title>');
    return;
  }
  requested.push(path);
  const [, dir, ...rest] = path.split('/');
  const file = DIRS[dir] && join(DIRS[dir], ...rest);
  if (!file || !statSync(file, { throwIfNoEntry: false })?.isFile()) {
    res.writeHead(404).end();
    return;
  }
  res.writeHead(200, { 'content-type': TYPES[extname(file)] ?? 'application/octet-stream' });
  createReadStream(file).pipe(res);
});
await new Promise((ready) => server.listen(0, '127.0.0.1', ready));

const profile = mkdtempSync(join(tmpdir(), 'proj-smoke-'));
const context = await playwright[ENGINE].launchPersistentContext(profile, {
  executablePath: process.env.BROWSER_PATH,
  ...(ENGINE === 'chromium' ? { args: ['--no-sandbox'] } : {}),
});

/* Expected values from cs2cs. Colorado and Alaska need different NADCON5 grids. */
const visit = () => context.newPage().then(async (page) => {
  await page.goto(`http://127.0.0.1:${server.address().port}/`);
  const result = await page.evaluate(async () => {
    const { createProj } = await import('/dist/lib/index.js');
    const proj = await createProj({ dataBaseUrl: '/data' });
    const geoid = await proj.transform('EPSG:4979', 'EPSG:5773', -177.15960923, -44.67266175, 122);
    const regions = await proj.transformMany('EPSG:4267', 'EPSG:6318', new Float64Array([
      -104.9903, 39.7392, 0, -149.9003, 61.2181, 0,
    ]));
    proj.dispose();
    return [geoid.z, ...regions];
  });
  await page.close();
  return result;
});
const WANT = [116.7621206594, -104.9908374461, 39.7391891511, 0, -149.9024917895, 61.2175392970, 0];

let failed = false;
function check(label, ok, detail) {
  console.log(`${ok ? 'ok  ' : 'FAIL'} [${ENGINE}] ${label}${ok ? '' : `: ${JSON.stringify(detail)}`}`);
  if (!ok) failed = true;
}
const matches = (got) => got.length === WANT.length && got.every((v, i) => Math.abs(v - WANT[i]) < 1e-8);

try {
  const first = await visit();
  check('a geoid height, and one batch over two regions, match cs2cs', matches(first), first);

  requested.length = 0;
  const second = await visit();
  check('a second visit gives the same', matches(second), second);
  const fetched = requested.filter((path) => path.startsWith('/data/v/'));
  check('and fetches no data again', fetched.length === 0, fetched);
} catch (err) {
  check('runs', false, String(err));
} finally {
  await context.close();
  server.close();
  rmSync(profile, { recursive: true, force: true });
}
process.exit(failed ? 1 : 0);
