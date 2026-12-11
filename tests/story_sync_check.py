"""Exercise the game's multiplayer callbacks without game files."""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
from layout import FIRST_BASE, write


def main():
    env = dict(os.environ)
    if os.name == 'nt':
        ucrt = Path(env.get('MSYS2_ROOT', r'C:\msys64')) / 'ucrt64/bin'
        env['PATH'] = str(ucrt) + os.pathsep + env['PATH']
    cc = env.get('CC') or shutil.which('clang', path=env['PATH']) or 'clang'
    (ROOT / 'build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / 'build', prefix='story-check-') as temp:
        work = Path(temp)
        write([('main', FIRST_BASE, 0)], work)
        for name, sources in [('story_sync_check', ()), ('tutorial_action_check', ('mp_wire.c',)),
                              ('chain_outcome_check', ('mp_game.c',)), ('animation_playback_check', ('mp_game.c',)),
                              ('scripted_battle_check', ('mp_game.c', 'world.c'))]:
            exe = work / (name + '.exe' if os.name == 'nt' else name)
            subprocess.run([cc, '-O1', '-ffunction-sections', '-fdata-sections', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
                            '-Wl,--gc-sections', '-I', ROOT / 'runtime', '-I', work, ROOT / 'tests' / (name + '.c'),
                            ROOT / 'runtime/mp_party.c', *(ROOT / 'runtime' / src for src in sources), '-o', exe], env=env, check=True)
            subprocess.run([exe], env=env, check=True)


if __name__ == '__main__':
    main()
