// Service-worker download sink: what the page does when the browser does not take the data.
import test from 'node:test';
import assert from 'node:assert/strict';

// Minimal browser stand-ins; the service worker is played by the test through the MessagePort.
function installDom({ withSw = true, answer }) {
  const frames = [];
  const sw = {
    postMessage(msg, ports) { if (msg.type === 'open') answer(ports[0], msg); },
  };
  const reg = { active: sw, installing: null, waiting: null };
  Object.defineProperty(globalThis, 'navigator', { value: withSw ? { serviceWorker: { register: async () => reg } } : {}, configurable: true, writable: true });
  globalThis.document = { createElement: () => { const f = { remove() { f.removed = true; } }; frames.push(f); return f; }, body: { appendChild() {} } };
  return frames;
}
const sinkMod = () => import('../lib/sink.js?' + Math.random());
const bytes = (n) => new Uint8Array(n).fill(1);

test('no service worker (private window): SinkError no-sw, not a TypeError', async () => {
  installDom({ withSw: false, answer() {} });
  const { openServiceWorkerSink, SinkError } = await sinkMod();
  await assert.rejects(() => openServiceWorkerSink('x.zip'), (e) => e instanceof SinkError && e.code === 'no-sw');
});

test('the browser never starts the download: SinkError download-not-started after the timeout, iframe removed', async () => {
  let held;
  const frames = installDom({ answer(port) { held = port; /* the "browser" never asks for data */ } });
  const { openServiceWorkerSink, SinkError } = await sinkMod();
  await assert.rejects(() => openServiceWorkerSink('x.zip', { startTimeoutMs: 80 }), (e) => e instanceof SinkError && e.code === 'download-not-started');
  assert.ok(frames[0].removed);
  held.close();
});

test('the browser takes one chunk then stops: onStall fires, and clears when it resumes', async () => {
  let swPort;
  installDom({ answer(port) { swPort = port; port.onmessage = () => {}; port.postMessage({ type: 'pull' }); } });
  const { openServiceWorkerSink } = await sinkMod();
  const stalls = [];
  const sink = await openServiceWorkerSink('x.zip', { stallAfterMs: 60, onStall: (s) => stalls.push(s.seconds) });
  const w = sink.writable.getWriter();
  const received = [];
  swPort.onmessage = (e) => { if (e.data.type === 'chunk') received.push(e.data.buf.byteLength); };
  await w.write(bytes(10));                  // uses the credit of the first pull
  const second = w.write(bytes(20));         // no credit: waits like a download that is not consumed
  await new Promise((r) => setTimeout(r, 300));
  assert.ok(stalls.length >= 1 && stalls[0] >= 0, 'onStall reported while waiting');
  assert.deepEqual(received, [10]);
  swPort.postMessage({ type: 'pull' });      // the browser resumes
  await second;
  await new Promise((r) => setTimeout(r, 30)); // MessagePort delivery
  assert.equal(stalls[stalls.length - 1], 0, 'stall cleared');
  assert.deepEqual(received, [10, 20]);
  swPort.postMessage({ type: 'pull' });
  await w.close();
  swPort.close();
});

test('the browser cancels the download (user cancels in the download list): write fails loudly', async () => {
  let swPort;
  installDom({ answer(port) { swPort = port; port.postMessage({ type: 'pull' }); } });
  const { openServiceWorkerSink, SinkError } = await sinkMod();
  const sink = await openServiceWorkerSink('x.zip');
  const w = sink.writable.getWriter();
  await w.write(bytes(5));
  const pending = w.write(bytes(5));
  swPort.postMessage({ type: 'cancel' });
  await assert.rejects(() => pending, (e) => e instanceof SinkError && e.code === 'download-cancelled');
  await w.abort().catch(() => {}); // releases the keep-alive timer
  swPort.close();
});
