#!/usr/bin/env python3
"""One command to measure a Mac build: what the game thread costs in several scenes, and whether the sound keeps its pace.

    measure.py                              build-mac-stacks against the saved original
    measure.py --builds build-mac-runtime   another build (several: a,b)
    measure.py --save original              keep the result as a reference, in measure_<name>.json
    measure.py --against last               compare with another saved result

  - Instructions of the game thread per second, from the kernel's counters: exact, repeatable, and independent of what
    else the Mac is doing, so the scenes run side by side.
  - ALWAYS compared with the ORIGINAL code, not only with the previous step: a regression that doubled the lounge went
    unseen for a day because only steps were compared.
  - The sound of the opening movie, decoded by the game's own code, against the track of the disc, not an older build
    (the older build was wrong too). Needs game-mac/native_movies/P3CTOP2.mp4.

Every scene takes the ~50 s that the game needs to boot and load, plus the window. JOBS at once (default 6)."""
import argparse, concurrent.futures, json, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
SCENES = 'lounge,dialogue,battle,shop,tartarus'


def scene(build, name, out, window):
    env = dict(os.environ, MAC_BUILD=build, P3FES_SCEN_CHILD='1', COUNTERS='1', SAMPLE_SECONDS=str(window),
               PS2X_EE_FIBER_DIAG='1')
    subprocess.run(['sh', HERE + '/scenarios.sh', name, out], env=env, cwd=ROOT, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    log = open(f'{out}/{name}.log', errors='replace').read()
    try:
        threads = json.load(open(f'{out}/{name}.counters'))['threads']
    except (OSError, ValueError):
        return {'error': 'no counters: did it start? see ' + log[-300:]}
    game = [t for t in threads if t['name'] == 'GameThread']
    fps = re.findall(r'^\[speed\].*?([\d.]+) game frames/s', log, re.M)
    visits = re.findall(r'checkpoints/s=(\d+)', log)
    return {'minstr': round(game[0]['minstr_s'], 1) if game else None, 'fps': float(fps[-1]) if fps else None,
            'checkpoints': int(visits[-1]) if visits else None,
            'unwinds': len(re.findall(r'unwinds=[1-9]', log.split('[speed]')[-2])) if log.count('[speed]') > 1 else None}


def movie(build, out):
    ref = ROOT + '/game-mac/native_movies/P3CTOP2.mp4'
    if not os.path.exists(ref):
        return {'error': 'no ' + ref}
    subprocess.run(['cc', '-O3', '-ffast-math', '-o', out + '/align', HERE + '/sound_align.c'], check=True)
    subprocess.run(['ffmpeg', '-v', 'error', '-y', '-t', '60', '-i', ref, '-ac', '2', '-ar', '48000', '-f', 's16le',
                    out + '/ref.raw'], check=True)
    env = dict(os.environ, MAC_BUILD=build, SFX='1'); env.pop('SAMPLE_AT', None)
    subprocess.run(['sh', HERE + '/mac_run.sh', out, 'movie', '62', 'PS2X_PAD_SCRIPT=0:NONE:0.1', 'P3FES_NATIVE_MOVIES=0'],
                   env=env, cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    text = subprocess.run([out + '/align', out + '/ref.raw', out + '/movie.spu2.raw'], capture_output=True, text=True).stdout
    lag = [float(m[2]) for m in re.finditer(r'corr ([\d.]+)\s+rec-ref\s+(-?[\d.]+)', text) if float(m[1]) > 0.8]
    lag = [x for x in lag if 5 < x < 40]
    return {'drift': round(max(lag) - min(lag), 3), 'points': len(lag)} if len(lag) >= 5 else {'error': 'no sound recognised'}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--builds', default='build-mac-stacks')
    p.add_argument('--scenes', default=SCENES)
    p.add_argument('--window', type=int, default=8, help='seconds counted')
    p.add_argument('--no-sound', action='store_true')
    p.add_argument('--save', help='save the result under this name (one build)')
    p.add_argument('--against', default='original')
    a = p.parse_args()
    builds, scenes, results = a.builds.split(','), a.scenes.split(','), {}
    if a.save and len(builds) != 1:
        p.error('--save takes one build')
    for b in builds:
        if not os.path.exists(f'{ROOT}/{b}/ps2xRuntime/ps2EntryRunner'):
            p.error('no such build: ' + b)
    with tempfile.TemporaryDirectory(prefix='p3fes-measure-') as tmp, \
            concurrent.futures.ThreadPoolExecutor(int(os.environ.get('JOBS', 6))) as pool:
        jobs = {}
        for b in builds:
            out = f'{tmp}/{b}'
            os.makedirs(out)
            if not a.no_sound:
                jobs[b, 'movie sound'] = pool.submit(movie, b, out)
            for s in scenes:
                jobs[b, s] = pool.submit(scene, b, s, out, a.window)
        for (b, s), job in jobs.items():
            results.setdefault(b, {})[s] = job.result()
    saved = f'{HERE}/measure_{a.against}.json'
    ref = json.load(open(saved)) if os.path.exists(saved) else {}
    bad = 0
    for b in builds:
        print(f'{b}, against "{a.against}"' if ref else f'{b} (nothing saved as "{a.against}")')
        for s, r in results[b].items():
            if 'error' in r:
                print(f'  {s:12} {r["error"]}'); bad += 1
            elif s == 'movie sound':
                ok = r['drift'] < 0.05; bad += not ok
                print(f'  {s:12} {"keeps pace with the disc" if ok else "FALLS BEHIND"}: drift {r["drift"]:.3f} s')
            else:
                old = ref.get(s, {}).get('minstr')
                change = f'{100 * (r["minstr"] / old - 1):+6.1f} %' if old else ''
                worse = bool(old and r['minstr'] > old * 1.02); slow = s != 'title' and r['fps'] < 28.5; bad += worse or slow
                print(f'  {s:12} {r["minstr"]:8.1f} M instr/s {change:9} {r["fps"]:5.1f} fps'
                      + (f'  {r["checkpoints"]} checkpoints/s' if r['checkpoints'] else '')
                      + ('  WORSE' if worse else '') + ('  SLOW' if slow else ''))
    if a.save:
        json.dump(results[builds[0]], open(f'{HERE}/measure_{a.save}.json', 'w'), indent=1)
        print('saved as', a.save)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
