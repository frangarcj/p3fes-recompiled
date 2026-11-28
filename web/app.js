import { STRINGS, detectLang, saveLang, format } from './lib/i18n.js';
import { openIsoDisc, openFolderDisc, verifyElf, listBgmTracks, listMovies, DiscError } from './lib/disc.js';
import { buildPackage } from './lib/pipeline.js';
import { hasFilePicker, hasServiceWorkerSink, openFileSink, openServiceWorkerSink, SinkError } from './lib/sink.js';

const $ = (id) => document.getElementById(id);
const params = new URLSearchParams(location.search);
let lang = detectLang();
let disc = null;           // selected disc
let discInfo = null;       // { tracks, movies }
let moviesMod = null;      // optional converter module
let running = false;
let abort = null;
let lastError = null;      // { key, vars } | { raw }
let statusState = null;    // for re-rendering on language change
let elfStatus = 'original'; // 'original' | 'data-modified' (executable of the selected disc)
let notices = [];          // [{ key, vars }] shown while/after a build
let skipAbort = null;      // aborting it = "stop converting movies, finish the rest"
let converterState = null; // { kind: 'loading', mb } | { kind: 'ready', mode } | { kind: 'failed' }
let lastActivity = 0;      // performance.now() of the last sign of life (progress, bytes, log line)
let sinkStalled = 0;       // seconds the browser has not taken data (service-worker download), 0 = fine
let watchdog = 0;

const ZIP_NAME = 'p3fes-vita-data.zip';

// On GitHub Pages (OWNER.github.io/REPO/) the releases are those of the repository that serves this page.
{
  const pagesOwner = /^([a-z0-9-]+)\.github\.io$/i.exec(location.hostname)?.[1];
  const pagesRepo = location.pathname.split('/')[1];
  if (pagesOwner && pagesRepo) $('releasesLink').href = `https://github.com/${pagesOwner}/${pagesRepo}/releases`;
}

// ---------------------------------------------------------------- i18n
const t = (key, vars) => format(STRINGS[lang][key] ?? STRINGS.en[key] ?? key, vars);

function applyLang() {
  document.documentElement.lang = lang;
  for (const el of document.querySelectorAll('[data-i18n]')) el.textContent = t(el.dataset.i18n);
  $('langBtn').textContent = t('langToggle');
  $('modeAllText').textContent = t('modeAll');
  $('modeEarlyText').textContent = t('modeEarly', { n: moviesMod?.EARLY_MOVIES?.length ?? 5 });
  $('moviesHelp').textContent = t({ all: 'modeAllHelp', early: 'modeEarlyHelp', none: 'modeNoneHelp' }[movieMode()]);
  renderNotices(); renderSide();
  $('startHelp').textContent = useServiceWorker() ? t('startHelpSw') : t('startHelpFile');
  renderStatus();
  renderSteps();
  if (lastError) renderError();
}
const movieMode = () => (document.querySelector('input[name="movieMode"]:checked') || { value: 'all' }).value;
for (const r of document.querySelectorAll('input[name="movieMode"]')) r.addEventListener('change', () => applyLang());
$('langBtn').addEventListener('click', () => { lang = lang === 'en' ? 'es' : 'en'; saveLang(lang); applyLang(); });

// ---------------------------------------------------------------- helpers
const fmtBytes = (n) => (n >= 1e9 ? (n / 1073741824).toFixed(2) + ' GB' : (n / 1048576).toFixed(0) + ' MB');
function fmtTime(sec) {
  if (!isFinite(sec) || sec < 0) return '...';
  sec = Math.round(sec);
  const h = Math.floor(sec / 3600), m = Math.floor((sec % 3600) / 60), s = sec % 60;
  return h ? `${h} h ${String(m).padStart(2, '0')} min` : m ? `${m} min ${String(s).padStart(2, '0')} s` : `${s} s`;
}
const useServiceWorker = () => params.get('sink') === 'sw' || !hasFilePicker();

function show(id, on) { $(id).hidden = !on; }
function logLine(msg, level) {
  lastActivity = performance.now();
  const pre = $('log');
  const ts = new Date().toLocaleTimeString();
  pre.textContent += `[${ts}] ${level === 'error' ? 'ERROR ' : level === 'warn' ? 'WARNING ' : ''}${msg}\n`;
  const lines = pre.textContent.split('\n');
  if (lines.length > 600) pre.textContent = lines.slice(-500).join('\n');
  pre.scrollTop = pre.scrollHeight;
}

// ---------------------------------------------------------------- status of the selected game
function setStatus(kind, key, vars) { statusState = { kind, key, vars }; renderStatus(); }
function renderStatus() {
  const el = $('gameStatus');
  if (!statusState) { el.textContent = ''; el.className = 'status'; return; }
  el.className = 'status ' + (statusState.kind || '');
  el.textContent = statusState.raw ?? t(statusState.key, statusState.vars);
  if (statusState.extra) el.textContent += ' ' + t(statusState.extra.key, statusState.extra.vars);
}

function errorKeyFor(e) {
  if (e instanceof SinkError) {
    if (e.code === 'no-sw') return { key: 'errNoSink' };
    if (e.code === 'download-not-started' || e.code === 'sw-timeout') return { key: 'errDownloadNotStarted' };
    if (e.code === 'download-cancelled') return { key: 'errDownloadCancelled' };
  }
  if (e instanceof DiscError) {
    if (e.code === 'not-iso') return { key: 'errNotIso' };
    if (e.code === 'bad-elf') return { key: 'errBadElf' };
    if (e.code === 'code-modified') {
      const d = e.detail || {};
      return { key: 'errCodeModified', vars: { n: d.diffBlocks ?? '?', total: d.totalBlocks ?? '?', addr: d.firstDiffAddress ? d.firstDiffAddress.toString(16).toUpperCase() : '?' } };
    }
    if (e.code === 'missing') return { key: 'errMissing', vars: { name: e.detail } };
    if (e.code === 'no-elf') return { key: 'errNoElf' };
  }
  return { key: 'errGeneric', vars: { msg: (e && e.message) || String(e) } };
}

async function selectDisc(opener) {
  disc = null; discInfo = null;
  show('options', false); show('build', false); show('done', false); show('error', false);
  setStatus('', 'checking');
  try {
    const d = await opener();
    const elf = await verifyElf(d);
    elfStatus = elf.status;
    const [tracks, movies] = await Promise.all([listBgmTracks(d), listMovies(d)]);
    disc = d;
    discInfo = { tracks: tracks.length, movies: movies.length };
    statusState = elf.status === 'original'
      ? { kind: 'ok', key: 'gameOk', extra: { key: 'gameInfo', vars: { tracks: tracks.length, movies: movies.length } } }
      : { kind: 'warn', key: 'gameModified', extra: { key: 'gameInfo', vars: { tracks: tracks.length, movies: movies.length } } };
    renderStatus();
    show('options', true); show('build', true);
    $('startBtn').focus();
  } catch (e) {
    const k = errorKeyFor(e);
    statusState = { kind: 'err', key: k.key, vars: k.vars };
    renderStatus();
    console.error(e);
  }
}

// ---------------------------------------------------------------- input handling
$('isoBtn').addEventListener('click', async () => {
  if (window.showOpenFilePicker) {
    try {
      const [h] = await window.showOpenFilePicker({ types: [{ description: 'PS2 disc image', accept: { 'application/octet-stream': ['.iso', '.bin', '.img'] } }] });
      return selectDisc(async () => openIsoDisc(await h.getFile()));
    } catch (e) { if (e && e.name === 'AbortError') return; }
  }
  $('isoInput').click();
});
$('isoInput').addEventListener('change', (e) => {
  const f = e.target.files[0]; e.target.value = '';
  if (f) selectDisc(() => openIsoDisc(f));
});

async function collectDirectory(handle) {
  const items = [];
  async function walk(dir, prefix, depth) {
    for await (const [name, h] of dir.entries()) {
      if (h.kind === 'file') items.push({ path: prefix + name, blob: await h.getFile() });
      else if (depth === 0 ? name.toUpperCase() === 'LIB31' : depth > 0 && depth < 6) await walk(h, prefix + name + '/', depth + 1);
    }
  }
  await walk(handle, handle.name + '/', 0);
  return items;
}
$('folderBtn').addEventListener('click', async () => {
  if (window.showDirectoryPicker) {
    try {
      const h = await window.showDirectoryPicker();
      return selectDisc(async () => openFolderDisc(await collectDirectory(h), h.name));
    } catch (e) { if (e && e.name === 'AbortError') return; }
  }
  $('folderInput').click();
});
function fromFileInput(e) {
  const files = [...e.target.files]; e.target.value = '';
  if (!files.length) return;
  selectDisc(async () => openFolderDisc(files.map((f) => ({ path: f.webkitRelativePath || f.name, blob: f })), 'folder'));
}
$('folderInput').addEventListener('change', fromFileInput);
$('filesBtn').addEventListener('click', () => $('filesInput').click());
$('filesInput').addEventListener('change', fromFileInput);

const drop = $('drop');
['dragenter', 'dragover'].forEach((n) => drop.addEventListener(n, (e) => { e.preventDefault(); drop.classList.add('over'); }));
['dragleave', 'drop'].forEach((n) => drop.addEventListener(n, (e) => { e.preventDefault(); drop.classList.remove('over'); }));
drop.addEventListener('drop', (e) => {
  const f = e.dataTransfer?.files?.[0];
  if (f) selectDisc(() => openIsoDisc(f));
});

// ---------------------------------------------------------------- progress rendering
const STEP_IDS = ['verify', 'copy', 'bgm', 'movies', 'finish'];
let curStep = -1;
let stepInfo = null;      // latest progress for current step
let stepStart = 0;
let samples = [];         // [time, done] for ETA
let byteSamples = [];     // [time, bytesWritten]
let bytesWritten = 0;
let raf = 0;

function renderSteps() {
  const ol = $('stepList');
  ol.textContent = '';
  STEP_IDS.forEach((id, i) => {
    const li = document.createElement('li');
    li.textContent = STRINGS[lang].stepNames[id];
    if (i < curStep) li.className = 'done'; else if (i === curStep) li.className = 'active';
    ol.appendChild(li);
  });
}

function scheduleRender() { if (!raf) raf = requestAnimationFrame(() => { raf = 0; renderProgress(); }); }

function renderProgress() {
  if (curStep < 0 || curStep >= STEP_IDS.length) return;
  const now = performance.now();
  $('stepText').textContent = `${t('stepOf', { i: curStep + 1, n: STEP_IDS.length })}: ${STRINGS[lang].stepNames[STEP_IDS[curStep]]}`;
  let frac = 0, detail = '', eta = NaN;
  if (stepInfo && stepInfo.total > 0) {
    frac = Math.min(1, stepInfo.done / stepInfo.total);
    if (stepInfo.unit === 'bytes' && stepInfo.step === 'copy') detail = `${fmtBytes(stepInfo.done)} / ${fmtBytes(stepInfo.total)}`;
    else if (stepInfo.step === 'movies') detail = `${t('itemsDone', { a: stepInfo.item ?? 0, b: stepInfo.items ?? 0 })}${stepInfo.file ? ' (' + stepInfo.file + ')' : ''}`;
    else detail = t('itemsDone', { a: stepInfo.done, b: stepInfo.total });
    const recent = samples.filter(([ts]) => now - ts < 15000);
    if (recent.length >= 2) {
      const [t0, d0] = recent[0]; const [t1, d1] = recent[recent.length - 1];
      const rate = (d1 - d0) / ((t1 - t0) / 1000);
      if (rate > 0) eta = (stepInfo.total - stepInfo.done) / rate;
    }
  }
  if (stepInfo && stepInfo.step === 'movies' && stepInfo.waiting === 'converter') detail = t('moviesWaiting');
  $('barFill').style.width = (frac * 100).toFixed(1) + '%';
  $('bar').setAttribute('aria-valuenow', (frac * 100).toFixed(0));
  $('detailText').textContent = detail;
  const rb = byteSamples.filter(([ts]) => now - ts < 5000);
  let speed = 0;
  if (rb.length >= 2) speed = (rb[rb.length - 1][1] - rb[0][1]) / ((rb[rb.length - 1][0] - rb[0][0]) / 1000) / 1048576;
  $('speedText').textContent = speed > 0 ? t('speed', { v: speed.toFixed(speed >= 100 ? 0 : 1) }) : '';
  $('etaText').textContent = isFinite(eta) ? t('eta', { t: fmtTime(eta) }) : '';
}

function onStep(s) {
  curStep = s.index; stepInfo = null; samples = []; stepStart = performance.now();
  renderSteps(); scheduleRender();
  logLine(`Step ${s.index + 1}/${s.count}: ${s.id}`);
}
function onProgress(p) {
  stepInfo = p;
  const now = performance.now();
  lastActivity = now;
  samples.push([now, p.done]);
  if (samples.length > 400) samples.splice(0, samples.length - 300);
  scheduleRender();
}
function onBytes(n) {
  bytesWritten += n;
  const now = performance.now();
  lastActivity = now;
  const last = byteSamples[byteSamples.length - 1];
  if (!last || now - last[0] > 250) byteSamples.push([now, bytesWritten]);
  if (byteSamples.length > 200) byteSamples.splice(0, 100);
}

// ---------------------------------------------------------------- notices, converter status, stall hints
function addNotice(key, vars) {
  if (notices.some((n) => n.key === key && JSON.stringify(n.vars) === JSON.stringify(vars))) return;
  notices.push({ key, vars });
  renderNotices();
}
function renderNotices() {
  const ul = $('notices');
  ul.textContent = '';
  for (const n of notices) { const li = document.createElement('li'); li.textContent = t(n.key, n.vars); ul.appendChild(li); }
  show('noticeBox', notices.length > 0);
}
function renderSide() {
  const el = $('sideText');
  if (!converterState) { el.textContent = ''; return; }
  el.textContent = converterState.kind === 'loading' ? t('converterLoading', { mb: converterState.mb })
    : converterState.kind === 'ready' ? t('converterReady', { mode: t(converterState.mode === 'mt' ? 'converterModeMt' : 'converterModeSt') })
    : t('converterFailed');
}
function onEvent(ev) {
  lastActivity = performance.now();
  if (ev.type === 'elf') {
    if (ev.status !== 'original') addNotice('noticeModified');
  } else if (ev.type === 'movies-core') {
    converterState = { kind: 'loading', mb: (ev.bytes / 1048576).toFixed(1) }; renderSide();
  } else if (ev.type === 'movies-ready') {
    converterState = { kind: 'ready', mode: ev.mode }; renderSide();
  } else if (ev.type === 'movies-stopped') {
    if (ev.reason === 'unavailable') { converterState = { kind: 'failed' }; renderSide(); addNotice('noticeMoviesUnavailable', { detail: ev.detail || '?' }); }
    else if (ev.reason === 'user') addNotice('noticeMoviesUser', { n: ev.remaining });
    else if (ev.reason === 'timeout') addNotice('noticeMoviesTimeout', { n: ev.remaining, detail: ev.detail || '?' });
    else if (ev.reason === 'failures') addNotice('noticeMoviesFailures', { n: ev.remaining, detail: ev.detail || '?' });
  }
}
// A step that shows no sign of life for 30 s gets an explanation (and, for movies, the way out).
function checkStall() {
  const note = $('stallNote');
  const quiet = (performance.now() - lastActivity) / 1000;
  if (sinkStalled > 0) { note.textContent = t('stallSink', { s: sinkStalled }); note.hidden = false; return; }
  if (curStep < 0 || quiet < 30) { note.hidden = true; return; }
  const id = STEP_IDS[curStep];
  note.textContent = id === 'movies' ? t('stallMovies', { s: Math.round(quiet) }) : t('stallGeneric', { s: Math.round(quiet), step: STRINGS[lang].stepNames[id] });
  note.hidden = false;
}

// ---------------------------------------------------------------- build
async function loadMovies() {
  if (moviesMod !== null) return;
  try { moviesMod = await import('./lib/movies.js'); } catch { moviesMod = false; }
}

$('startBtn').addEventListener('click', async () => {
  if (running || !disc) return;
  // Open the sink first: showSaveFilePicker needs the click's user activation.
  let sink;
  try {
    sink = useServiceWorker() ? await openServiceWorkerSink(ZIP_NAME, { onStall: ({ seconds }) => { sinkStalled = seconds; checkStall(); } }) : await openFileSink(ZIP_NAME);
  } catch (e) {
    if (e && e.name === 'AbortError') return;
    lastError = e instanceof SinkError ? errorKeyFor(e) : { key: 'tooOldSw', vars: { msg: e.message } };
    show('error', true); renderError();
    return;
  }
  running = true;
  lastError = null;
  abort = new AbortController();
  show('error', false); show('done', false); show('pick', false); show('options', false); show('needs', false); show('build', false);
  show('progress', true);
  $('log').textContent = ''; $('errLog').textContent = '';
  $('cancelBtn').disabled = false; $('cancelBtn').textContent = t('cancel');
  bytesWritten = 0; byteSamples = []; curStep = -1;
  notices = []; renderNotices(); converterState = null; renderSide(); sinkStalled = 0;
  lastActivity = performance.now();
  clearInterval(watchdog); watchdog = setInterval(checkStall, 2000);
  window.addEventListener('beforeunload', warnUnload);
  await loadMovies();
  const mode = moviesMod ? movieMode() : 'none';
  skipAbort = new AbortController();
  const skipBtn = $('skipMoviesBtn');
  skipBtn.hidden = mode === 'none'; skipBtn.disabled = false; skipBtn.textContent = t('skipMovies');
  if (moviesMod === false) logLine('Movie module not available; movies will be skipped.', 'error');
  try {
    const summary = await buildPackage({
      disc, movieMode: mode, movies: moviesMod || null, sink: sink.writable,
      signal: abort.signal, skipSignal: skipAbort.signal, onStep, onProgress, onBytes, onLog: logLine, onEvent,
    });
    curStep = STEP_IDS.length; renderSteps();
    show('progress', false);
    $('doneSummary').textContent = t('doneSummary', { size: fmtBytes(summary.bytesWritten), tracks: summary.bgm.tracks, movies: summary.movies.converted.length });
    const skipped = summary.movies.failed;
    $('doneSkipped').hidden = !skipped.length && mode !== 'none';
    if (skipped.length) $('doneSkipped').textContent = t('doneSkipped', { list: skipped.join(', ') });
    else if (mode === 'none') $('doneSkipped').textContent = t('doneNoMovies');
    $('doneModified').hidden = summary.elf.status === 'original';
    $('doneModified').textContent = t('doneModified');
    show('done', true);
    logLine(`Finished: ${summary.bytesWritten} bytes.`);
  } catch (e) {
    show('progress', false);
    if (abort.signal.aborted) {
      statusState = { kind: '', key: 'cancelled' };
      show('pick', true); show('needs', true); show('options', true); show('build', true);
      renderStatus();
    } else {
      console.error(e);
      lastError = errorKeyFor(e);
      $('errLog').textContent = $('log').textContent + '\n' + (e && e.stack || e);
      show('pick', true); show('needs', true);
      show('error', true); renderError();
    }
  } finally {
    running = false;
    clearInterval(watchdog); $('stallNote').hidden = true;
    $('skipMoviesBtn').hidden = true;
    window.removeEventListener('beforeunload', warnUnload);
  }
});

function warnUnload(e) { e.preventDefault(); e.returnValue = ''; }
function renderError() { $('errText').textContent = t(lastError.key, lastError.vars); }

$('skipMoviesBtn').addEventListener('click', () => {
  if (!skipAbort || skipAbort.signal.aborted) return;
  $('skipMoviesBtn').disabled = true; $('skipMoviesBtn').textContent = t('skippingMovies');
  skipAbort.abort();
});
$('cancelBtn').addEventListener('click', () => {
  if (!abort) return;
  $('cancelBtn').disabled = true; $('cancelBtn').textContent = t('cancelling');
  abort.abort();
});
$('againBtn').addEventListener('click', () => {
  show('done', false); show('pick', true); show('needs', true); show('options', !!disc); show('build', !!disc);
});

// ---------------------------------------------------------------- init
if (typeof ReadableStream === 'undefined' || typeof Blob === 'undefined' || !Blob.prototype.slice) {
  statusState = { kind: 'err', key: 'unsupported' };
}
loadMovies().then(() => { $('moviesMissing').hidden = !!moviesMod; if (!moviesMod) { for (const r of document.querySelectorAll('input[name="movieMode"]')) { r.checked = r.value === 'none'; r.disabled = r.value !== 'none'; } } applyLang(); });
applyLang();
