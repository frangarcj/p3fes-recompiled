# P3FES Vita data builder (static web tool)

A single-page tool, hosted on GitHub Pages (`.github/workflows/pages.yml`), that turns the user's
own Persona 3 FES NTSC-U disc (`SLUS-21621`) into one ZIP to extract at the root of `ux0:` on a
PS Vita. Everything runs in the browser; the page makes no network requests with user data and has
no analytics. No game data is stored in this repository.

## Output (`data/p3fes/...` inside the ZIP)

| entry | source |
| --- | --- |
| `SLUS_216.21` | disc; whole-file SHA-1 `3929cd7c02be944f25ec6b924e5f1eab9bc5e9cb`, or (translated discs) the same code with other data, see "Executable check" |
| `SYSTEM.CNF`, `LIB31/**`, `BGM.CVM`, `BTL.CVM`, `DATA.CVM` | copied as they are |
| `native_bgm/<STEM>.wav` | every ADX of `BGM.CVM` (223), JS port of `prepare_bgm.py` |
| `native_movies/<STEM>.mp4` | SFD movies of `DATA.CVM`, via `lib/movies.js` (other module) |
| `runtime.cfg` | fixed text (see `lib/pipeline.js`) |
| `p3fes-assets.json` | tool/recipe versions, converted movies, executable SHA-1 and status (`source.slus_21621_sha1`, `slus_21621_status` = `original` or `data-modified`, `slus_21621_code_sha1`), why movie conversion stopped (`movies.stopped`) |

No memory card is shipped (the runtime creates `memcards/Mcd001.ps2` itself).
Total size is about 6 GB (4.57 GB game data + 1.60 GB WAV + ~0.3 GB movies).

## Layout

```
index.html style.css app.js      UI (EN/ES), progress, cancel, error and install screens
sw.js                            download-streaming service worker (Firefox/Safari fallback)
lib/iso9660.js lib/cvm.js        ISO9660 + CRI ROFS(CVM) readers over Blob.slice
lib/disc.js                      finds the needed files in an ISO / folder / loose files
lib/elf.js                       executable check: whole-file SHA-1, code-range SHA-1, per-block table
lib/adx.js                       ADX -> WAV (byte-identical to prepare_bgm.py + ffmpeg)
lib/bgm-pool.js bgm-worker.js    Web Worker pool for the conversion
lib/pipeline.js                  verify -> copy -> BGM -> movies -> manifest, as a streamed ZIP
lib/sink.js                      File System Access sink / service-worker sink
lib/movies.js                    (not in this module set) movie converter, contract below
vendor/client-zip/               client-zip 2.5.0 (MIT), zip64 + streaming, STORE only
test/                            node --test suites (see below)
```

### Movie module contract

```js
export const EARLY_MOVIES;                 // stems always converted
export async function createMovieConverter({ onLog }); // -> { convert(stem, sfdBytes, onProgress), terminate() }
// optional: export const MOVIE_RECIPE_VERSION  (written to p3fes-assets.json)
```

`lib/movies.js` is loaded with a dynamic `import()`: if it is missing the page still works and the
movies are left out (the option is disabled and a note is shown).

## Executable check (`lib/elf.js`)

The port runs code statically recompiled from the ORIGINAL executable, so the instruction bytes in the
ELF on the disc are never executed; the file is loaded for its data only. The ELF has one RWX
`PT_LOAD` segment (code and data together), so "executable segments" cannot separate them; the code is
the address range `0x100008..0x5A1D4C` (the 14643 recompiled functions of `p3fes/p3fes_map.csv`, no gap,
no text strings inside; all strings start at `0x5CDB80`). Cases:

| result | meaning | what the page does |
| --- | --- | --- |
| `original` | whole-file SHA-1 matches | as before |
| `data-modified` | code range identical (and entry point), other bytes differ | accepted with a visible warning; `source.slus_21621_status` says so |
| `code-modified` | a few 4 KiB code blocks differ | rejected, says how many blocks and where |
| `foreign` | not a MIPS ELF, code range missing, or > 20 % of the blocks differ | rejected as "not the NTSC-U disc" |

The range is read through the program headers (by virtual address), so a re-laid-out file still works.
**The runtime must agree**: see the note in the report about `PS2Runtime::loadELF` keying the game
overrides on the whole-file CRC32 `0x9B2AF129`; a data-modified ELF only runs correctly once the runtime
also accepts the CRC32 of the code range (`0x14056C10`).

## Stalls and movies

Every asynchronous step either progresses, times out, or fails loudly:

* ffmpeg.wasm core: downloaded with progress and a 30 s no-data limit per file, `ffmpeg.load()` bounded to 90 s,
  a multi-thread core that cannot start is replaced by the single-thread one, the converter is prepared at the
  start of the build (in parallel with the copy) so a failure shows in the first minute.
* a movie that logs nothing for 90 s is restarted (single-thread retry), one run is capped at 25 min, and
  3 failures in a row stop the movie step (each stall used to cost minutes per movie).
* BGM workers: a worker that cannot load, crashes or is silent for 90 s is dropped and its tracks are
  converted on the main thread.
* service-worker download: if the browser stops taking data (prompt, blocked download) the page says so;
  no service worker (private window) and a download the browser never starts are reported as errors.
* the page shows the converter state, and after 30 s without any sign of life explains the situation; while
  movies are pending a "Skip movie conversion" button finishes the build without them.
* options: convert all movies (default) / only the first 5 / none. Without an `.mp4` the runtime's
  `p3fes_native_movie::request()` fails (the `fopen` of `native_movies/<STEM>.mp4`) and the guest's own
  Sofdec path plays the movie; it does not crash. Its speed on the Vita is not verified.

## Output streaming

The ZIP is never built in memory. Chromium writes it straight to the file chosen with
`showSaveFilePicker`. Browsers without that API stream the same bytes through `sw.js` as a normal
download (`./__p3fes_dl__/<id>/p3fes-vita-data.zip`); `?sink=sw` forces this path.

## Tests

```
cd web && node --test test/*.test.mjs   # needs ../game-mac, python3, ffmpeg, macOS hdiutil
```

Environment: `P3FES_ISO_SPARSE` (cached sparse image of the real disc, built from the `.7z` with
`7z x -so` pipes; `P3FES_DISC_7Z` points at the archive), `P3FES_TEST_TMP` (scratch folder).
Tests skip themselves when their inputs are missing.
