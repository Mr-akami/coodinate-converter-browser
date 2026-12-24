/*
 * CT-FLOW — the observable meaning of strict and default transforms: which
 * grids get fetched, what comes back, and what is refused.
 *
 * The fake module stands in for PROJ with a catalog: it knows which grids each
 * point wants, sees a mounted grid only after a refresh, refuses in strict mode
 * while one is missing, and approximates in ballpark mode.
 */

import { describe, expect, it } from 'vitest';

import { MissingGridError } from '../../src/errors.js';
import { createTransformFlow } from '../../src/worker/transform-flow.js';

interface HarnessOptions {
  /** Grids the accurate operation wants at a point, or null when none exists. */
  wants?: (x: number) => string[] | null;
  manifestGrids?: string[];
  failingGrids?: string[];
}

const ACCURATE = 1;
const APPROXIMATE = 2;

function harness(options: HarnessOptions = {}) {
  const { wants = () => [], manifestGrids = [], failingGrids = [] } = options;

  const mounted = new Set<string>();
  let visible = new Set<string>();
  const fetched: string[] = [];
  const signals: Array<AbortSignal | undefined> = [];
  let refreshes = 0;

  const refusalAt = (x: number, y: number): MissingGridError | null => {
    const grids = wants(x);
    if (grids === null) return new MissingGridError('ballpark only', { reason: 'ballpark_only' });
    const missing = grids.filter((name) => !visible.has(name));
    if (missing.length === 0) return null;
    return new MissingGridError('missing', {
      reason: 'missing_grid',
      missingGrids: missing.map((name) => ({ shortName: name, fullName: name, url: '' })),
      point: { x, y },
    });
  };
  const run = (x: number, y: number, allowBallpark: boolean): number => {
    const refusal = refusalAt(x, y);
    if (refusal && !allowBallpark) throw refusal;
    return refusal ? APPROXIMATE : ACCURATE;
  };

  const projModule = {
    setGridCatalog() {},
    gridsNeeded(_src: string, _dst: string, x: number) {
      return (wants(x) ?? []).map((name) => ({
        shortName: name, fullName: name, packageName: '', url: '',
        available: visible.has(name) ? 1 : 0,
      }));
    },
    missingGrids(_src: string, _dst: string, xyz: Float64Array) {
      for (let i = 0; i < xyz.length; i += 3) {
        const refusal = refusalAt(xyz[i], xyz[i + 1]);
        if (refusal) return refusal.reason === 'missing_grid' ? refusal : null;
      }
      return null;
    },
    transform(_src: string, _dst: string, x: number, y: number, _z: number, allowBallpark: boolean) {
      return { x, y, z: run(x, y, allowBallpark) };
    },
    transformMany(_src: string, _dst: string, xyz: Float64Array, allowBallpark: boolean) {
      const out = xyz.slice();
      for (let i = 0; i < xyz.length; i += 3) out[i + 2] = run(xyz[i], xyz[i + 1], allowBallpark);
      xyz.set(out);
      return xyz;
    },
    refreshAfterGridWrite() {
      refreshes += 1;
      visible = new Set(mounted);
    },
  };

  const gridProvider = {
    isMounted: (name: string) => mounted.has(name),
    async ensureGrid(name: string, opts: { signal?: AbortSignal } = {}) {
      signals.push(opts.signal);
      if (failingGrids.includes(name)) {
        throw new MissingGridError(`grid fetch failed: ${name}`, {
          reason: 'fetch_failed',
          missingGrids: [{ shortName: name, fullName: name, url: '' }],
        });
      }
      fetched.push(name);
      mounted.add(name);
    },
  };

  const manifest = {
    version: 'v1',
    projDb: { size: 0, sha256: '' },
    grids: Object.fromEntries(manifestGrids.map((name) => [name, { size: 1, sha256: 'x' }])),
  };

  return {
    fetched,
    signals,
    refreshes: () => refreshes,
    flow: createTransformFlow({ projModule, gridProvider, manifest } as never),
  };
}

const pair = { src: 'EPSG:4326', dst: 'EPSG:6677' };
const point = { ...pair, x: 139.7, y: 35.6, z: 0 };
/** West of 0 wants west.tif, east of it east.tif. */
const byRegion = (x: number) => [x < 0 ? 'west.tif' : 'east.tif'];

const refusal = async (promise: Promise<unknown>): Promise<MissingGridError> => {
  const error = await promise.then(() => null, (e: unknown) => e);
  expect(error).toBeInstanceOf(MissingGridError);
  return error as MissingGridError;
};

describe.each([{ allowBallpark: false }, { allowBallpark: true }])(
  'createTransformFlow — grids it can fetch (allowBallpark: $allowBallpark)',
  ({ allowBallpark }) => {
    it('fetches what the operation needs and answers accurately', async () => {
      const { flow, fetched, refreshes } = harness({
        wants: () => ['a.tif', 'b.tif'], manifestGrids: ['a.tif', 'b.tif'],
      });

      const result = await flow.transform({ ...point, allowBallpark });

      expect(result.z).toBe(ACCURATE);
      expect(fetched).toEqual(['a.tif', 'b.tif']);
      expect(refreshes()).toBe(1);
    });

    it('fetches a grid once however many calls need it', async () => {
      const { flow, fetched, refreshes } = harness({
        wants: () => ['a.tif'], manifestGrids: ['a.tif'],
      });

      await flow.transform({ ...point, allowBallpark });
      await flow.transform({ ...point, allowBallpark });

      expect(fetched).toEqual(['a.tif']);
      expect(refreshes()).toBe(1);
    });

    it('fetches the grids of every region a batch crosses', async () => {
      const { flow, fetched } = harness({
        wants: byRegion, manifestGrids: ['west.tif', 'east.tif'],
      });

      const xyz = Float64Array.of(-10, 1, 0, 10, 2, 0, -20, 3, 0);
      const result = await flow.transformMany({ ...pair, xyz, allowBallpark });

      expect([...result]).toEqual([-10, 1, ACCURATE, 10, 2, ACCURATE, -20, 3, ACCURATE]);
      expect(fetched).toEqual(['west.tif', 'east.tif']);
    });

    it('fetches for a nearby point that needs another grid than the last one', async () => {
      const { flow } = harness({ wants: byRegion, manifestGrids: ['west.tif', 'east.tif'] });

      await flow.transform({ ...point, x: 0.1, allowBallpark });
      const result = await flow.transform({ ...point, x: -0.1, allowBallpark });

      expect(result.z).toBe(ACCURATE);
    });

    it('hands the caller AbortSignal to the grid fetch', async () => {
      const { flow, signals } = harness({ wants: () => ['a.tif'], manifestGrids: ['a.tif'] });
      const controller = new AbortController();

      await flow.transform({ ...point, allowBallpark, signal: controller.signal });

      expect(signals).toEqual([controller.signal]);
    });
  },
);

describe('createTransformFlow — allowBallpark', () => {
  it.each([
    { label: 'the fetch fails', options: { wants: () => ['a.tif'], manifestGrids: ['a.tif'], failingGrids: ['a.tif'] } },
    { label: 'the Data Origin lacks the grid', options: { wants: () => ['a.tif'] } },
    { label: 'no accurate operation exists', options: { wants: () => null } },
  ])('approximates when $label', async ({ options }) => {
    const { flow, refreshes } = harness(options);

    expect((await flow.transform({ ...point, allowBallpark: true })).z).toBe(APPROXIMATE);
    expect(refreshes()).toBe(0);
  });
});

describe('createTransformFlow — strict mode', () => {
  it('refuses a grid the Data Origin does not ship and says so', async () => {
    const { flow } = harness({ wants: () => ['unshipped.tif'] });

    const error = await refusal(flow.transform({ ...point }));

    expect(error.reason).toBe('missing_grid');
    expect(error.missingGrids).toMatchObject([{ fullName: 'unshipped.tif', obtainable: false }]);
    expect(error.point).toEqual({ x: point.x, y: point.y });
  });

  it('propagates a fetch failure instead of falling back', async () => {
    const { flow } = harness({
      wants: () => ['a.tif'], manifestGrids: ['a.tif'], failingGrids: ['a.tif'],
    });

    expect((await refusal(flow.transform({ ...point }))).reason).toBe('fetch_failed');
  });

  it('reports ballpark_only when no accurate operation exists', async () => {
    const { flow } = harness({ wants: () => null });

    const error = await refusal(flow.transform({ ...point }));

    expect(error.reason).toBe('ballpark_only');
    expect(error.missingGrids).toEqual([]);
  });

  it('leaves the input alone when a batch is refused partway', async () => {
    const { flow } = harness({ wants: byRegion, manifestGrids: ['west.tif'] });
    const xyz = Float64Array.of(-10, 1, 0, 10, 2, 0);

    await refusal(flow.transformMany({ ...pair, xyz }));

    expect([...xyz]).toEqual([-10, 1, 0, 10, 2, 0]);
  });
});

describe('createTransformFlow — preloadGrids', () => {
  it('fetches every Manifest grid and reports progress', async () => {
    const names = ['a.tif', 'b.tif', 'c.tif', 'd.tif', 'e.tif', 'f.tif', 'g.tif'];
    const { fetched, refreshes, flow } = harness({ manifestGrids: names });
    const events: Array<{ done: number; total: number }> = [];

    const result = await flow.preloadGrids('all', { onProgress: (event) => events.push(event) });

    expect(result).toEqual({ fetched: 7 });
    expect(fetched).toEqual(names);
    expect(events).toEqual([{ done: 6, total: 7 }, { done: 7, total: 7 }]);
    expect(refreshes()).toBe(1);
  });

  it('does not fetch again what the given CRS pairs already have', async () => {
    const { fetched, flow } = harness({
      wants: () => ['a.tif', 'b.tif'],
      manifestGrids: ['a.tif', 'b.tif', 'other.tif'],
    });
    await flow.preloadGrids([{ src: 'EPSG:4326', dst: 'EPSG:6677', x: 1, y: 2 }]);
    expect(fetched).toEqual(['a.tif', 'b.tif']);
    fetched.length = 0;

    const result = await flow.preloadGrids([{ src: 'EPSG:4326', dst: 'EPSG:6677', x: 1, y: 2 }]);

    expect(result).toEqual({ fetched: 0 });
    expect(fetched).toEqual([]);
  });

  it('hands the caller AbortSignal to each grid fetch', async () => {
    const { flow, signals } = harness({ manifestGrids: ['a.tif', 'b.tif'] });
    const controller = new AbortController();

    await flow.preloadGrids('all', { signal: controller.signal });

    expect(signals).toEqual([controller.signal, controller.signal]);
  });

  it('reports an empty run without refreshing', async () => {
    const { refreshes, flow } = harness({ manifestGrids: [] });
    const events: Array<{ done: number; total: number }> = [];

    const result = await flow.preloadGrids('all', { onProgress: (event) => events.push(event) });

    expect(result).toEqual({ fetched: 0 });
    expect(events).toEqual([{ done: 0, total: 0 }]);
    expect(refreshes()).toBe(0);
  });

  it('rejects a spec that is neither "all" nor a list of CRS pairs', async () => {
    const { flow } = harness();

    await expect(flow.preloadGrids('some' as never)).rejects.toThrow(/spec must be/);
  });
});
