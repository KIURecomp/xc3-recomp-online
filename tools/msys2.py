"""Where MSYS2 is: its UCRT64 bin folder holds the Windows toolchain (clang, lld, ninja, glslc, spirv-val) and the DLLs
the game links against. MSYS2_ROOT names the install; else a ucrt64/bin folder on PATH with clang in it does; else it is
C:\\msys64, the MSYS2 installer's default. Other clangs and ninjas on PATH are never picked up."""
import os
import shutil
from pathlib import Path


def _root():
    if os.environ.get('MSYS2_ROOT'):
        return Path(os.environ['MSYS2_ROOT'])
    for folder in map(Path, os.environ.get('PATH', '').split(os.pathsep)):
        if [p.lower() for p in folder.parts[-2:]] == ['ucrt64', 'bin'] and (folder / 'clang.exe').is_file():
            return folder.parent.parent
    return Path(r'C:\msys64')


ROOT = _root()
UCRT = ROOT / 'ucrt64' / 'bin'


def clang_env():
    """The C compiler a test builds with (CC, else clang) and the environment to run it in: on Windows with UCRT first
    on PATH, so MSYS2's clang and DLLs are the ones found."""
    env = dict(os.environ)
    if os.name == 'nt':
        env['PATH'] = str(UCRT) + os.pathsep + env.get('PATH', '')
    return env.get('CC') or shutil.which('clang', path=env['PATH']) or 'clang', env
