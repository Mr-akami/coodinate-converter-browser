/*
 * The store on a browser without createWritable, as Safari was before 26. The
 * fake keeps the property that matters there: a handle left open locks the file.
 */

import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import { createOpfsStore } from '../../src/worker/opfs-store.js';
import { writeVerifiedFile } from '../../src/worker/verified-write.js';

const notFound = () => Object.assign(new Error('absent'), { name: 'NotFoundError' });

function fileHandle() {
  const bytes: number[] = [];
  let locked = false;
  return {
    async getFile() {
      return new Blob([Uint8Array.from(bytes)]);
    },
    async createSyncAccessHandle() {
      if (locked) throw new Error('locked');
      locked = true;
      return {
        truncate: (size: number) => { bytes.length = size; },
        write: (chunk: Uint8Array, { at }: { at: number }) => {
          chunk.forEach((byte, i) => { bytes[at + i] = byte; });
          return chunk.length;
        },
        flush() {},
        close: () => { locked = false; },
      };
    },
  };
}

function directory(): any {
  const entries = new Map<string, any>();
  const open = (make: () => any) => async (name: string, { create = false } = {}) => {
    if (!entries.has(name)) {
      if (!create) throw notFound();
      entries.set(name, make());
    }
    return entries.get(name);
  };
  return {
    getDirectoryHandle: open(directory),
    getFileHandle: open(fileHandle),
    async removeEntry(name: string) {
      if (!entries.delete(name)) throw notFound();
    },
  };
}

describe('createOpfsStore without createWritable', () => {
  beforeEach(() => {
    const root = directory();
    vi.stubGlobal('navigator', { storage: { getDirectory: async () => root } });
  });
  afterEach(() => vi.unstubAllGlobals());

  it('stores a file and replaces a longer one', async () => {
    const store = await createOpfsStore('proj-data');
    const encode = (text: string) => new TextEncoder().encode(text);

    for (const chunks of [['a longer ', 'first body'], ['short', 'er']]) {
      await writeVerifiedFile({
        store, path: 'v1/grids/a.tif', source: chunks.map(encode), expected: null,
      });
    }

    expect(await store.readText('v1/grids/a.tif')).toBe('shorter');
    expect(await store.isPublished('v1/grids/a.tif')).toBe(true);
  });

  it('can retry after a download broke off', async () => {
    const store = await createOpfsStore('proj-data');
    async function* broken() {
      yield Uint8Array.of(1, 2, 3);
      throw new Error('connection lost');
    }
    const write = (source: any) => writeVerifiedFile({
      store, path: 'v1/proj.db', source, expected: null,
    });

    await expect(write(broken())).rejects.toThrow('connection lost');
    expect(await store.isPublished('v1/proj.db')).toBe(false);

    await write([Uint8Array.of(9)]);
    expect(await store.isPublished('v1/proj.db')).toBe(true);
  });
});
