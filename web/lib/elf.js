// Executable check for SLUS_216.21.
//
// The Vita port runs code that was statically recompiled from the ORIGINAL executable, so the
// instruction bytes in the ELF on the disc are never executed: the file is only loaded for its
// data (strings, tables, ...). A disc patched with a fan translation can therefore be accepted as
// long as the code did not change. The ELF has a single RWX PT_LOAD segment (code and data
// together), so the code is identified by address range instead of by segment flags: the
// recompiled functions (p3fes/p3fes_map.csv, 14643 functions) cover [0x100008, 0x5A1D4C)
// without a gap, and no text strings live in that range.
//
// Reference values were computed from the original NTSC-U executable (whole-file SHA-1
// 3929cd7c02be944f25ec6b924e5f1eab9bc5e9cb, CRC32 9B2AF129).

export const ELF_SHA1 = '3929cd7c02be944f25ec6b924e5f1eab9bc5e9cb';
export const ELF_ENTRY = 0x100008;
export const CODE_START = 0x100008;
export const CODE_END = 0x5a1d4c;
export const CODE_SHA1 = '7a05a1b207791f1f5a76b67ac7efa99ae1898539';
export const CODE_BLOCK = 4096;
// First 8 bytes of the SHA-1 of every CODE_BLOCK-sized block of the code range (the last one is
// shorter), base64. Only used to tell "a few blocks patched" from "another game or region" and
// to say where the first difference is.
const CODE_BLOCK_HASHES_B64 = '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';
const BLOCKS = Math.ceil((CODE_END - CODE_START) / CODE_BLOCK);

let refBlocks = null;
function referenceBlocks() {
  if (!refBlocks) {
    const bin = atob(CODE_BLOCK_HASHES_B64);
    refBlocks = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) refBlocks[i] = bin.charCodeAt(i);
  }
  return refBlocks;
}

const hex = (digest) => [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, '0')).join('');
export async function sha1Hex(bytes) { return hex(await crypto.subtle.digest('SHA-1', bytes)); }

/** Parse the ELF header and the PT_LOAD table. Returns null when this is not a 32-bit LE MIPS executable. */
export function parseElf(bytes) {
  if (bytes.length < 52 || bytes[0] !== 0x7f || bytes[1] !== 0x45 || bytes[2] !== 0x4c || bytes[3] !== 0x46) return null;
  if (bytes[4] !== 1 || bytes[5] !== 1) return null;
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const type = dv.getUint16(16, true), machine = dv.getUint16(18, true);
  if (type !== 2 || machine !== 8) return null;
  const entry = dv.getUint32(24, true), phoff = dv.getUint32(28, true);
  const phentsize = dv.getUint16(42, true), phnum = dv.getUint16(44, true);
  if (phnum > 0 && (phentsize < 32 || phoff + phnum * phentsize > bytes.length)) return null;
  const loads = [];
  for (let i = 0; i < phnum; i++) {
    const o = phoff + i * phentsize;
    if (dv.getUint32(o, true) !== 1) continue; // PT_LOAD
    loads.push({ offset: dv.getUint32(o + 4, true), vaddr: dv.getUint32(o + 8, true), filesz: dv.getUint32(o + 16, true), memsz: dv.getUint32(o + 20, true), flags: dv.getUint32(o + 24, true) });
  }
  return { entry, loads };
}

/** The bytes of the code range as loaded by the runtime, or null when the file does not hold all of it. */
export function codeImage(bytes, elf = parseElf(bytes)) {
  if (!elf) return null;
  for (const s of elf.loads) {
    if (s.vaddr <= CODE_START && CODE_END <= s.vaddr + s.filesz) {
      const a = s.offset + (CODE_START - s.vaddr);
      const b = a + (CODE_END - CODE_START);
      if (b <= bytes.length) return bytes.subarray(a, b);
    }
  }
  return null;
}

/**
 * Classify an executable.
 *  - 'original'       whole file identical to the NTSC-U executable
 *  - 'data-modified'  code range identical, something else differs (translated text, tables, ...)
 *  - 'code-modified'  a few code blocks differ (a patch that edits instructions)
 *  - 'foreign'        not an ELF of this shape, or most of the code differs (another game / region)
 * Returns { status, sha1, codeSha1, diffBlocks, totalBlocks, firstDiffAddress }.
 */
export async function classifyElf(bytes) {
  const sha1 = await sha1Hex(bytes);
  if (sha1 === ELF_SHA1) return { status: 'original', sha1, codeSha1: CODE_SHA1, diffBlocks: 0, totalBlocks: BLOCKS, firstDiffAddress: null };
  const elf = parseElf(bytes);
  const code = codeImage(bytes, elf);
  if (!code) return { status: 'foreign', sha1, codeSha1: null, diffBlocks: BLOCKS, totalBlocks: BLOCKS, firstDiffAddress: null };
  const codeSha1 = await sha1Hex(code);
  if (codeSha1 === CODE_SHA1 && elf.entry === ELF_ENTRY) return { status: 'data-modified', sha1, codeSha1, diffBlocks: 0, totalBlocks: BLOCKS, firstDiffAddress: null };
  const ref = referenceBlocks();
  let diff = 0, first = null;
  for (let i = 0; i < BLOCKS; i++) {
    const d = new Uint8Array(await crypto.subtle.digest('SHA-1', code.subarray(i * CODE_BLOCK, Math.min(code.length, (i + 1) * CODE_BLOCK))));
    let same = true;
    for (let k = 0; k < 8; k++) if (d[k] !== ref[i * 8 + k]) { same = false; break; }
    if (!same) { diff++; if (first === null) first = CODE_START + i * CODE_BLOCK; }
  }
  if (diff === 0 && elf.entry !== ELF_ENTRY) { diff = 1; first = null; } // only the entry point moved
  return { status: diff * 5 > BLOCKS ? 'foreign' : 'code-modified', sha1, codeSha1, diffBlocks: diff, totalBlocks: BLOCKS, firstDiffAddress: first };
}
