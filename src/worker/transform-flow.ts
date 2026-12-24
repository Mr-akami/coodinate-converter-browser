/*
 * The transform and preload flow, owned by the worker.
 *
 * PROJ knows which operation it would run at each point if every grid the Data
 * Origin ships were on disk (see setGridCatalog). The flow asks it which grids
 * are missing for that, fetches them, and asks again until nothing it can
 * supply is missing. A batch crossing regions therefore gets every region's
 * grids, not only the first point's.
 *
 * Refusing is the default. A caller that asks for a transform and gets a
 * number back should be able to trust it, and a ballpark result can be tens of
 * metres out with nothing in the return value to say so. `allowBallpark` opts
 * into cs2cs behaviour, where an unavailable grid falls through.
 */

import { MissingGridError } from '../errors.js';
import type {
  Coordinate, CrsInfo, CrsKinds, EnumeratedGrid, GridProvider, Manifest,
  OperationInfo, PairSpec, ProjModule,
} from '../types.js';

const PRELOAD_BATCH_SIZE = 6;

function basenameOf(path: string | undefined): string {
  if (!path || typeof path !== 'string') return '';
  const slash = Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
  return slash >= 0 ? path.slice(slash + 1) : path;
}

function nameFromUrl(url: string | undefined): string {
  if (!url || typeof url !== 'string') return '';
  const slash = url.lastIndexOf('/');
  if (slash < 0) return '';
  const tail = url.slice(slash + 1);
  const query = tail.indexOf('?');
  return query >= 0 ? tail.slice(0, query) : tail;
}

// PROJ reports fullName as an absolute path when the grid is on disk and as
// "" when it is not, so the Manifest name comes from whichever field has it.
function resolveGridName(grid: EnumeratedGrid): string {
  return basenameOf(grid.fullName) || nameFromUrl(grid.url) || grid.shortName || '';
}

export interface TransformFlow {
  transform(request: {
    src: string; dst: string; x: number; y: number; z: number;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<Coordinate>;
  transformMany(request: {
    src: string; dst: string; xyz: Float64Array;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<Float64Array>;
  describe(request: {
    src: string; dst: string; x?: number; y?: number;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<OperationInfo>;
  preloadGrids(
    spec: 'all' | PairSpec[],
    options?: {
      onProgress?: (event: { done: number; total: number }) => void;
      signal?: AbortSignal;
    },
  ): Promise<{ fetched: number }>;
  listCrs(request: {
    lon: number; lat: number; kinds?: CrsKinds; authorities?: string[] | null;
  }): CrsInfo[];
}

export function createTransformFlow({ projModule, gridProvider, manifest }: {
  projModule: ProjModule;
  gridProvider: GridProvider;
  manifest: Manifest;
}): TransformFlow {
  // Node reading a local directory has no Manifest: every grid PROJ knows
  // counts there, and what is missing is permanent.
  const catalog = Object.keys(manifest.grids ?? {});
  if (catalog.length > 0) projModule.setGridCatalog(catalog);

  /**
   * Fetch the grids `missing` names. False when none of them can be supplied,
   * so asking PROJ again would change nothing.
   */
  async function fetchMissing(
    missing: MissingGridError, strict: boolean, signal?: AbortSignal,
  ): Promise<boolean> {
    const names = (missing.missingGrids ?? [])
      .map((grid) => grid.fullName)
      .filter((name) => manifest.grids[name] && !gridProvider.isMounted(name));

    let fetched = 0;
    for (const name of names) {
      try {
        await gridProvider.ensureGrid(name, { signal });
        fetched += 1;
      } catch (err) {
        // Default mode keeps cs2cs behaviour: PROJ falls back without the grid.
        if (strict) throw err;
      }
    }
    if (fetched > 0) projModule.refreshAfterGridWrite();
    return fetched > 0;
  }

  /*
   * "A grid is missing" and "a grid is missing and you cannot get it" are
   * different problems with different fixes, retry the fetch or add the file
   * to the Data Origin, so the error says which. Node, reading a local
   * directory, has no Manifest, so anything missing there is permanent.
   */
  function describeRefusal(err: MissingGridError, src: string, dst: string): MissingGridError {
    if (err.reason === 'ballpark_only') {
      return new MissingGridError(`no accurate operation exists from ${src} to ${dst}`, {
        reason: 'ballpark_only', missingGrids: [],
      });
    }
    const missingGrids = (err.missingGrids ?? []).map((grid) => ({
      ...grid, obtainable: Boolean(manifest.grids[grid.fullName]),
    }));
    const names = missingGrids.map((grid) => grid.fullName).join(', ');
    return new MissingGridError(
      missingGrids.some((grid) => grid.obtainable)
        ? `missing grid(s): ${names}`
        : `missing grid(s) the data origin does not carry: ${names}`,
      { reason: err.reason, missingGrids, point: err.point },
    );
  }

  /*
   * Fetch what the points need, then run. Strict finds out by running, since
   * the module refuses with the grids it lacks; ballpark never refuses, so it
   * has to ask first or it would quietly approximate with a grid it could have
   * fetched.
   */
  async function withGrids<T>({ src, dst, xyz, allowBallpark, signal, run }: {
    src: string; dst: string; xyz: Float64Array;
    allowBallpark: boolean; signal?: AbortSignal; run: () => T;
  }): Promise<T> {
    if (allowBallpark) {
      if (catalog.length === 0) return run();
      let missing = projModule.missingGrids(src, dst, xyz);
      while (missing && (await fetchMissing(missing, false, signal))) {
        missing = projModule.missingGrids(src, dst, xyz);
      }
      return run();
    }
    while (true) {
      try {
        return run();
      } catch (err) {
        if (!(err instanceof MissingGridError)) throw err;
        if (!(await fetchMissing(err, true, signal))) throw describeRefusal(err, src, dst);
      }
    }
  }

  function transform({ src, dst, x, y, z, allowBallpark = false, signal }: {
    src: string; dst: string; x: number; y: number; z: number;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<Coordinate> {
    return withGrids({
      src, dst, xyz: Float64Array.of(x, y, z), allowBallpark, signal,
      run: () => projModule.transform(src, dst, x, y, z, allowBallpark),
    });
  }

  /** Many points in one call; `xyz` is written in place once all succeed. */
  async function transformMany({ src, dst, xyz, allowBallpark = false, signal }: {
    src: string; dst: string; xyz: Float64Array;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<Float64Array> {
    if (!(xyz instanceof Float64Array)) {
      throw new TypeError('transformMany: xyz must be a Float64Array');
    }
    if (xyz.length % 3 !== 0) {
      throw new RangeError('transformMany: xyz length must be a multiple of 3');
    }
    return withGrids({
      src, dst, xyz, allowBallpark, signal,
      run: () => projModule.transformMany(src, dst, xyz, allowBallpark),
    });
  }

  async function describe({ src, dst, x = NaN, y = NaN, allowBallpark = true, signal }: {
    src: string; dst: string; x?: number; y?: number;
    allowBallpark?: boolean; signal?: AbortSignal;
  }): Promise<OperationInfo> {
    // Describing is a question, not a transform, so it fetches grids first:
    // otherwise it would report the operation available before the fetch and
    // a caller would act on a stale answer.
    const point = Number.isFinite(x) && Number.isFinite(y) ? [x, y, 0] : [];
    return withGrids({
      src, dst, xyz: Float64Array.from(point), allowBallpark: true, signal,
      run: () => projModule.describe(src, dst, x, y, allowBallpark),
    });
  }

  function resolvePreloadNames(spec: 'all' | PairSpec[]): string[] {
    if (spec === 'all') return Object.keys(manifest.grids);
    if (!Array.isArray(spec)) {
      throw new Error('preloadGrids: spec must be "all" or an array of {src,dst,x?,y?}');
    }

    const names = new Set<string>();
    for (const pair of spec) {
      // A pair without a point asks PROJ for the grids of the operation it
      // would pick with no coordinate to go on; NaN is how the C side says so.
      const enumerated = projModule.gridsNeeded(
        pair.src, pair.dst, pair.x ?? NaN, pair.y ?? NaN,
      );
      for (const grid of enumerated) {
        const name = resolveGridName(grid);
        if (name && !grid.available) names.add(name);
      }
    }
    return [...names];
  }

  async function preloadGrids(
    spec: 'all' | PairSpec[],
    options: {
      onProgress?: (event: { done: number; total: number }) => void;
      signal?: AbortSignal;
    } = {},
  ): Promise<{ fetched: number }> {
    const { onProgress, signal } = options;
    const names = resolvePreloadNames(spec);
    if (names.length === 0) {
      if (onProgress) onProgress({ done: 0, total: 0 });
      return { fetched: 0 };
    }

    const total = names.length;
    let done = 0;
    for (let start = 0; start < names.length; start += PRELOAD_BATCH_SIZE) {
      const batch = names.slice(start, start + PRELOAD_BATCH_SIZE);
      await Promise.all(batch.map((name) => gridProvider.ensureGrid(name, { signal })));
      done += batch.length;
      if (onProgress) onProgress({ done, total });
    }
    projModule.refreshAfterGridWrite();
    return { fetched: done };
  }

  /*
   * The coordinate systems usable at a point, most local first.
   *
   * Ordering by area matters more than it looks: at any populated point the
   * database offers a world-wide system and a local one, and the local one is
   * almost always the right answer. Sorting here rather than in each caller
   * means every caller gets that for free.
   */
  function listCrs({ lon, lat, kinds = {}, authorities = null }: {
    lon: number; lat: number; kinds?: CrsKinds; authorities?: string[] | null;
  }): CrsInfo[] {
    const bits = (kinds.horizontal === false ? 0 : 1)
      | (kinds.vertical ? 2 : 0)
      | (kinds.threeDimensional ? 4 : 0);

    const list = projModule.listCrs(
      lon, lat, bits, authorities && authorities.length ? authorities.join(',') : null,
    );

    return list.sort((a, b) => {
      const areaA = a.areaSquareDegrees ?? Number.POSITIVE_INFINITY;
      const areaB = b.areaSquareDegrees ?? Number.POSITIVE_INFINITY;
      if (areaA !== areaB) return areaA - areaB;
      return a.id.localeCompare(b.id);
    });
  }

  return { transform, transformMany, describe, listCrs, preloadGrids };
}
