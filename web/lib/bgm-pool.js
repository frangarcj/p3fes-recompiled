// Pool of BGM conversion workers. Never lets a conversion hang: a worker that fails to load,
// crashes or does not answer in time is dropped and its job is redone on the calling thread;
// without Web Workers (Node tests, very old browsers) everything runs on the calling thread.
import { convertAdxToWav } from './adx.js';

/**
 * @param {object} [o]
 * @param {number} [o.size]          worker count (default hardwareConcurrency - 1, at most 6)
 * @param {string|URL} [o.workerUrl]
 * @param {Function} [o.WorkerCtor]  injectable Worker constructor (tests)
 * @param {number} [o.jobTimeoutMs=90000]  a worker silent for this long on one track is dropped
 * @param {(msg:string)=>void} [o.onLog]
 */
export function createBgmPool({ size, workerUrl, WorkerCtor, jobTimeoutMs = 90000, onLog } = {}) {
  const hc = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 4;
  const n = Math.max(1, Math.min(size || hc - 1, 6));
  const Ctor = WorkerCtor || (typeof Worker !== 'undefined' ? Worker : null);
  const workers = []; // { w, alive, pending: Map<id, {resolve, reject, timer}> }
  const stats = { workerFailures: 0, inlineJobs: 0 };
  const loggedWhy = new Set();
  let nextId = 1;
  let rr = 0;

  const convertInline = (adx) => new Promise((resolve, reject) => setTimeout(() => {
    stats.inlineJobs++;
    try { resolve(convertAdxToWav(adx).wav); } catch (e) { reject(e); }
  }, 0));

  function failWorker(slot, why) {
    if (!slot.alive) return;
    slot.alive = false;
    stats.workerFailures++;
    try { slot.w.terminate(); } catch { /* ignore */ }
    if (!loggedWhy.has(why)) { loggedWhy.add(why); onLog?.(`BGM worker dropped (${why}); its tracks are converted on the main thread`); }
    for (const [id, p] of slot.pending) { slot.pending.delete(id); clearTimeout(p.timer); p.reject(Object.assign(new Error(why), { workerFailure: true })); }
  }

  if (Ctor) {
    try {
      const url = workerUrl || new URL('./bgm-worker.js', import.meta.url);
      for (let i = 0; i < n; i++) {
        const slot = { w: new Ctor(url, { type: 'module' }), alive: true, pending: new Map() };
        slot.w.onmessage = (ev) => {
          const { id, wav, error } = ev.data || {};
          const p = slot.pending.get(id);
          if (!p) return;
          slot.pending.delete(id);
          clearTimeout(p.timer);
          if (error) p.reject(new Error(error)); else p.resolve(new Uint8Array(wav));
        };
        // Script failed to load / uncaught exception / structured-clone failure: without these
        // handlers jobs posted to a dead worker would wait forever.
        slot.w.onerror = (ev) => failWorker(slot, 'worker error: ' + ((ev && ev.message) || 'script could not be loaded'));
        slot.w.onmessageerror = () => failWorker(slot, 'worker message could not be decoded');
        workers.push(slot);
      }
    } catch (e) {
      workers.forEach((s) => { try { s.w.terminate(); } catch { /* ignore */ } });
      workers.length = 0;
      onLog?.(`BGM workers unavailable (${e && e.message}); converting on the main thread`);
    }
  }

  return {
    get size() { const a = workers.filter((s) => s.alive).length; return a || 1; },
    get inline() { return !workers.some((s) => s.alive); },
    stats,
    convert(adx /* Uint8Array */) {
      const alive = workers.filter((s) => s.alive);
      if (!alive.length) return convertInline(adx);
      const slot = alive[rr++ % alive.length];
      const id = nextId++;
      const job = new Promise((resolve, reject) => {
        const timer = setTimeout(() => failWorker(slot, `no answer for ${jobTimeoutMs / 1000} s`), jobTimeoutMs);
        slot.pending.set(id, { resolve, reject, timer });
        // Copy (no transfer list): if the worker dies the bytes are still here for the retry.
        try { slot.w.postMessage({ id, adx: adx.byteOffset === 0 && adx.byteLength === adx.buffer.byteLength ? adx.buffer : adx.slice().buffer }); }
        catch (e) { slot.pending.delete(id); clearTimeout(timer); failWorker(slot, 'postMessage failed: ' + (e && e.message)); reject(Object.assign(new Error('postMessage failed'), { workerFailure: true })); }
      });
      return job.catch((e) => {
        if (e && e.workerFailure) return convertInline(adx);
        throw e;
      });
    },
    terminate() {
      for (const s of workers) {
        s.alive = false;
        try { s.w.terminate(); } catch { /* ignore */ }
        for (const [id, p] of s.pending) { s.pending.delete(id); clearTimeout(p.timer); p.reject(new Error('cancelled')); }
      }
    },
  };
}
