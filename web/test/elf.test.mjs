// Executable check: whole-file SHA-1, code-range SHA-1, data-modified / code-modified / foreign.
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import crypto from 'node:crypto';
import { gameMac, haveGame } from './helpers.mjs';
import { ELF_SHA1, CODE_START, CODE_END, CODE_SHA1, CODE_BLOCK, parseElf, codeImage, classifyElf } from '../lib/elf.js';
import { verifyElf, DiscError } from '../lib/disc.js';

const skip = haveGame ? false : 'needs game-mac/';
const real = () => new Uint8Array(fs.readFileSync(path.join(gameMac, 'SLUS_216.21')));
const sha1 = (b) => crypto.createHash('sha1').update(b).digest('hex');
const discOf = (bytes) => ({ elf: new Blob([bytes]) });
// file offset of a virtual address of the original executable (one RWX segment, offset 0x80 at 0x100000)
const off = (va) => va - 0x100000 + 0x80;

test('constants: whole-file SHA-1 and code-range SHA-1 match game-mac/SLUS_216.21', { skip }, () => {
  const b = real();
  assert.equal(sha1(b), ELF_SHA1);
  // independent of elf.js: slice the range by hand
  assert.equal(sha1(b.subarray(off(CODE_START), off(CODE_END))), CODE_SHA1);
  const elf = parseElf(b);
  assert.equal(elf.entry, 0x100008);
  assert.equal(elf.loads.length, 2);
  assert.equal(elf.loads[0].flags & 1, 1, 'code lives in an executable segment');
  assert.equal(sha1(codeImage(b)), CODE_SHA1);
});

test('the code range is pure code: no text strings inside it, all text after it', { skip }, () => {
  const b = real();
  let run = 0, firstText = -1;
  for (let i = off(0x100000); i < b.length; i++) {
    const c = b[i];
    if (c >= 32 && c < 127) { if (++run >= 12) { firstText = i - run + 1 - off(0x100000) + 0x100000; break; } } else run = 0;
  }
  assert.ok(firstText >= CODE_END, `first 12-char ASCII run at 0x${firstText.toString(16)} must be after 0x${CODE_END.toString(16)}`);
});

test('original -> original; text/data edits and appended bytes -> data-modified', { skip }, async () => {
  const b = real();
  assert.equal((await classifyElf(b)).status, 'original');
  const t = b.slice(); t[off(0x5cdb80) + 3] ^= 0xff; // a string
  const r = await classifyElf(t);
  assert.equal(r.status, 'data-modified');
  assert.equal(r.codeSha1, CODE_SHA1);
  assert.notEqual(r.sha1, ELF_SHA1);
  const last = b.slice(); last[b.length - 100] ^= 1; // section table / tail
  assert.equal((await classifyElf(last)).status, 'data-modified');
  const appended = new Uint8Array(b.length + 7); appended.set(b);
  assert.equal((await classifyElf(appended)).status, 'data-modified');
  const edge = b.slice(); edge[off(CODE_END)] ^= 1; // first byte after the code range
  assert.equal((await classifyElf(edge)).status, 'data-modified');
});

test('code edits -> code-modified with the number of blocks and the first address', { skip }, async () => {
  const b = real();
  const one = b.slice(); one[off(0x200010)] ^= 1;
  const r = await classifyElf(one);
  assert.equal(r.status, 'code-modified');
  assert.equal(r.diffBlocks, 1);
  assert.equal(r.firstDiffAddress, CODE_START + Math.floor((0x200010 - CODE_START) / CODE_BLOCK) * CODE_BLOCK);
  const first = b.slice(); first[off(CODE_START)] ^= 1;
  assert.equal((await classifyElf(first)).firstDiffAddress, CODE_START);
  const last = b.slice(); last[off(CODE_END) - 1] ^= 1; // last byte of the (short) final block
  const rl = await classifyElf(last);
  assert.equal(rl.status, 'code-modified'); assert.equal(rl.diffBlocks, 1);
  const three = b.slice(); for (const a of [0x110000, 0x300000, 0x500000]) three[off(a)] ^= 1;
  assert.equal((await classifyElf(three)).diffBlocks, 3);
  const entry = b.slice(); entry[24] ^= 4; // e_entry moved
  assert.equal((await classifyElf(entry)).status, 'code-modified');
});

test('mostly different code / not an ELF / truncated -> foreign', { skip }, async () => {
  const b = real();
  const other = b.slice(); for (let a = CODE_START; a < CODE_END; a += CODE_BLOCK * 3) other[off(a)] ^= 1; // a third of the blocks
  assert.equal((await classifyElf(other)).status, 'foreign');
  assert.equal((await classifyElf(new Uint8Array(1000))).status, 'foreign');
  assert.equal((await classifyElf(crypto.randomBytes(5000))).status, 'foreign');
  assert.equal((await classifyElf(b.slice(0, 0x300000))).status, 'foreign', 'truncated: code range missing');
  const wrongMachine = b.slice(); wrongMachine[18] = 3;
  assert.equal((await classifyElf(wrongMachine)).status, 'foreign');
});

test('a re-laid-out ELF (segment moved in the file, extra padding) with the same code is data-modified', { skip }, async () => {
  const b = real();
  const pad = 0x1000;
  const moved = new Uint8Array(b.length + pad);
  moved.set(b.subarray(0, 0x80), 0);               // header + program headers
  moved.set(b.subarray(0x80), 0x80 + pad);          // everything else shifted
  const dv = new DataView(moved.buffer);
  const phoff = dv.getUint32(28, true), n = dv.getUint16(44, true), sz = dv.getUint16(42, true);
  for (let i = 0; i < n; i++) { const o = phoff + i * sz; dv.setUint32(o + 4, dv.getUint32(o + 4, true) + pad, true); }
  dv.setUint32(32, dv.getUint32(32, true) + pad, true);
  const r = await classifyElf(moved);
  assert.equal(r.status, 'data-modified');
  assert.equal(r.codeSha1, CODE_SHA1);
});

test('verifyElf: results and errors through the disc object', { skip }, async () => {
  const b = real();
  const ok = await verifyElf(discOf(b));
  assert.equal(ok.status, 'original'); assert.equal(ok.sha1, ELF_SHA1); assert.equal(ok.codeSha1, CODE_SHA1);
  const t = b.slice(); t[off(0x5cdb80)] ^= 1;
  assert.equal((await verifyElf(discOf(t))).status, 'data-modified');
  const c = b.slice(); c[off(0x200010)] ^= 1;
  await assert.rejects(() => verifyElf(discOf(c)), (e) => e instanceof DiscError && e.code === 'code-modified' && e.detail.diffBlocks === 1);
  await assert.rejects(() => verifyElf(discOf(crypto.randomBytes(4000))), (e) => e instanceof DiscError && e.code === 'bad-elf');
});
