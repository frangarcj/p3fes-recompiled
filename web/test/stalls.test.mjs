// Things that used to wait forever (or burn hours) must now progress, time out or fail loudly.
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { Writable } from 'node:stream';
import { haveGame, has, tmpDir, fileBlob } from './helpers.mjs';
import { buildFakeDisc } from './fakedisc.mjs';
import * as stubMovies from './stub-movies.mjs';
import { buildPackage } from '../lib/pipeline.js';
import { openFolderDisc } from '../lib/disc.js';
import { createBgmPool } from '../lib/bgm-pool.js';
import { convertAdxToWav } from '../lib/adx.js';
import { STRINGS } from '../lib/i18n.js';

const skip = !haveGame || process.platform !== 'darwin' || !has('python3') ? 'needs game-mac/, macOS hdiutil and python3' : false;
const never = () => new Promise(() => {});
const within = (p, ms, what) => Promise.race([p, new Promise((_, rej) => setTimeout(() => rej(new Error('STALLED: ' + what)), ms))]);

function walk(dir, base = dir) {
  const out = [];
  for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
    const p = path.join(dir, e.name);
    if (e.isDirectory()) out.push(...walk(p, base)); else out.push(path.relative(base, p).split(path.sep).join('/'));
  }
  return out;
}
async function openFake(dir) {
  const { folder } = await buildFakeDisc(dir, { withIso: false });
  const items = await Promise.all(walk(folder).map(async (rel) => ({ path: 'disc/' + rel, blob: await fileBlob(path.join(folder, rel)) })));
  return openFolderDisc(items, 'disc');
}
function build(disc, zip, o) {
  return buildPackage({ disc, sink: Writable.toWeb(fs.createWriteStream(zip)), onLog: () => {}, ...o });
}
const conv = (convert, extra = {}) => ({ ...stubMovies, createMovieConverter: async () => ({ mode: 'st', convert, terminate() { this.ended = true; }, ...extra }) });

test('movieMode "none" never even creates a converter', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    let created = 0;
    const movies = { ...stubMovies, createMovieConverter: async () => { created++; return stubMovies.createMovieConverter(); } };
    const s = await build(disc, path.join(dir, 'a.zip'), { movies, movieMode: 'none' });
    assert.equal(created, 0);
    assert.deepEqual(s.movies.converted, []);
    assert.equal(s.bgm.tracks, 3);
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

test('converter whose load never answers: "skip movies" lets the build finish', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    const skipAc = new AbortController();
    const events = [];
    const movies = { ...stubMovies, createMovieConverter: () => never() };
    let moviesStepSeen = false;
    const p = build(disc, path.join(dir, 'a.zip'), {
      movies, movieMode: 'all', skipSignal: skipAc.signal, onEvent: (e) => events.push(e),
      onStep: (s) => { if (s.id === 'movies' && !moviesStepSeen) { moviesStepSeen = true; setTimeout(() => skipAc.abort(), 200); } },
    });
    const s = await within(p, 20000, 'build with a converter that never loads');
    assert.deepEqual(s.movies.converted, []);
    assert.ok(s.movies.failed.length >= 5);
    assert.equal(s.movies.stopped.reason, 'user');
    assert.ok(events.some((e) => e.type === 'movies-stopped' && e.reason === 'user'));
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

test('converter that fails to start: reported at once (before the copy), everything else still built', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    const order = [];
    const movies = { ...stubMovies, createMovieConverter: async () => { throw new Error('Could not load ffmpeg.wasm core: nope'); } };
    const s = await within(build(disc, path.join(dir, 'a.zip'), {
      movies, movieMode: 'all',
      onStep: (e) => order.push('step:' + e.id), onEvent: (e) => order.push('event:' + e.type + ':' + (e.reason || '')),
    }), 20000, 'build with a failing converter');
    assert.deepEqual(s.movies.converted, []);
    assert.equal(s.movies.stopped.reason, 'unavailable');
    assert.ok(order.indexOf('event:movies-stopped:unavailable') < order.indexOf('step:bgm'), order.join(' '));
    assert.equal(s.bgm.tracks, 3);
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

test('a conversion that hangs forever: skip abandons it', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    const skipAc = new AbortController();
    let calls = 0, ended = false;
    const movies = conv(() => { calls++; setTimeout(() => skipAc.abort(), 100); return never(); }, { terminate() { ended = true; } });
    const s = await within(build(disc, path.join(dir, 'a.zip'), { movies, movieMode: 'all', skipSignal: skipAc.signal }), 20000, 'hanging conversion');
    assert.equal(calls, 1);
    assert.ok(ended, 'converter terminated');
    assert.equal(s.movies.stopped.reason, 'user');
    assert.deepEqual(s.movies.converted, []);
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

test('a conversion that hangs forever: the per-movie ceiling stops the movie step', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    let calls = 0;
    const s = await within(build(disc, path.join(dir, 'a.zip'), { movies: conv(() => { calls++; return never(); }), movieMode: 'all', movieTimeoutMs: 300 }), 20000, 'ceiling');
    assert.equal(calls, 1);
    assert.equal(s.movies.stopped.reason, 'timeout');
    assert.equal(s.movies.failed.length, 6); // every requested movie is reported as left out
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

test('repeated failures stop the movie step instead of retrying all of them (3 min each in a real stall)', { skip, timeout: 120000 }, async () => {
  const dir = tmpDir('p3fes-stall-');
  try {
    const disc = await openFake(dir);
    let calls = 0;
    const s = await build(disc, path.join(dir, 'a.zip'), { movies: conv(async () => { calls++; throw new Error('ffmpeg.wasm stalled'); }), movieMode: 'all' });
    assert.equal(calls, 3);
    assert.equal(s.movies.stopped.reason, 'failures');
    assert.equal(s.movies.failed.length, 6);
    // a success in between resets the counter
    let n = 0;
    const s2 = await build(disc, path.join(dir, 'b.zip'), { movies: conv(async () => { if (++n % 3 === 0) return new Uint8Array([1, 2, 3]); throw new Error('x'); }), movieMode: 'all' });
    assert.equal(s2.movies.stopped, null);
    assert.equal(s2.movies.converted.length, 2);
  } finally { fs.rmSync(dir, { recursive: true, force: true }); }
});

// ---- BGM pool ---------------------------------------------------------------------------
async function sampleAdx() {
  // a real track from the extracted disc
  const { openCvm } = await import('../lib/cvm.js');
  const { gameMac } = await import('./helpers.mjs');
  const { inner, files } = await openCvm(await fileBlob(path.join(gameMac, 'BGM.CVM')));
  const e = files.find((f) => f.path === '/0501.ADX');
  return new Uint8Array(await inner.slice(e.offset, e.offset + e.size).arrayBuffer());
}
class FakeWorker { // answers like bgm-worker.js
  constructor() { queueMicrotask(() => {}); }
  postMessage({ id, adx }) { setTimeout(() => { const { wav } = convertAdxToWav(new Uint8Array(adx)); this.onmessage({ data: { id, wav: wav.buffer } }); }, 1); }
  terminate() { this.dead = true; }
}
class BrokenWorker { // script fails to load: an async error event, never an answer
  constructor() { setTimeout(() => this.onerror?.({ message: 'Failed to load module script' }), 5); }
  postMessage() {}
  terminate() {}
}
class SilentWorker { constructor() {} postMessage() {} terminate() { this.dead = true; } }

test('BGM pool: workers answer', { skip }, async () => {
  const adx = await sampleAdx();
  const pool = createBgmPool({ size: 2, WorkerCtor: FakeWorker });
  const wav = await pool.convert(adx);
  assert.ok(Buffer.from(wav).equals(Buffer.from(convertAdxToWav(adx).wav)));
  assert.equal(pool.stats.inlineJobs, 0);
  pool.terminate();
});

test('BGM pool: workers whose script fails to load no longer hang the conversion', { skip }, async () => {
  const adx = await sampleAdx();
  const logs = [];
  const pool = createBgmPool({ size: 3, WorkerCtor: BrokenWorker, onLog: (m) => logs.push(m) });
  // jobs posted before AND after the error events
  const early = pool.convert(adx);
  await new Promise((r) => setTimeout(r, 30));
  const late = pool.convert(adx);
  const [a, b] = await within(Promise.all([early, late]), 5000, 'BGM jobs on broken workers');
  assert.ok(Buffer.from(a).equals(Buffer.from(b)));
  assert.equal(pool.stats.workerFailures, 3);
  assert.equal(pool.inline, true);
  assert.ok(logs.length >= 1);
});

test('BGM pool: a worker that never answers is dropped after the timeout and the job is redone', { skip }, async () => {
  const adx = await sampleAdx();
  const pool = createBgmPool({ size: 1, WorkerCtor: SilentWorker, jobTimeoutMs: 100 });
  const wav = await within(pool.convert(adx), 5000, 'BGM job on a silent worker');
  assert.ok(Buffer.from(wav).equals(Buffer.from(convertAdxToWav(adx).wav)));
  assert.equal(pool.stats.workerFailures, 1);
});

test('BGM pool: a conversion error (corrupt track) is reported, not retried forever', { skip }, async () => {
  const pool = createBgmPool({ size: 1, WorkerCtor: class { postMessage({ id }) { setTimeout(() => this.onmessage({ data: { id, error: 'bad ADX' } }), 1); } terminate() {} } });
  await assert.rejects(() => within(pool.convert(new Uint8Array(100)), 5000, 'error path'), /bad ADX/);
});

// ---- texts ------------------------------------------------------------------------------
test('i18n: both languages have the same keys, and every key used by the page exists', () => {
  const en = Object.keys(STRINGS.en).sort(), es = Object.keys(STRINGS.es).sort();
  assert.deepEqual(es, en);
  assert.deepEqual(Object.keys(STRINGS.es.stepNames), Object.keys(STRINGS.en.stepNames));
  const webRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..');
  const app = fs.readFileSync(path.join(webRoot, 'app.js'), 'utf8');
  const html = fs.readFileSync(path.join(webRoot, 'index.html'), 'utf8');
  const used = new Set();
  for (const m of app.matchAll(/\bt\(\s*'([A-Za-z0-9]+)'/g)) used.add(m[1]);
  for (const m of app.matchAll(/(?:key|vars):\s*'([A-Za-z0-9]+)'/g)) used.add(m[1]);
  for (const m of app.matchAll(/(?:addNotice|setStatus)\(\s*'(?:[a-z]*',\s*')?([A-Za-z0-9]+)'/g)) used.add(m[1]);
  for (const m of html.matchAll(/data-i18n="([A-Za-z0-9]+)"/g)) used.add(m[1]);
  for (const k of used) assert.ok(en.includes(k), 'missing i18n key ' + k);
  // placeholders agree between languages
  for (const k of en) {
    if (typeof STRINGS.en[k] !== 'string') continue;
    const ph = (s) => [...s.matchAll(/\{(\w+)\}/g)].map((m) => m[1]).sort().join(',');
    assert.equal(ph(STRINGS.es[k]), ph(STRINGS.en[k]), 'placeholders of ' + k);
  }
});
