"""Check multiplayer networking, party rules and MMO controls without game files."""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / 'runtime'


def main():
    work = ROOT / 'build' / 'test' / 'mp'
    work.mkdir(parents=True, exist_ok=True)
    exe = work / ('mp_check.exe' if os.name == 'nt' else 'mp_check')
    env = dict(os.environ)
    if os.name == 'nt':
        ucrt = Path(env.get('MSYS2_ROOT', r'C:\msys64')) / 'ucrt64/bin'
        env['PATH'] = str(ucrt) + os.pathsep + env['PATH']
    cc = env.get('CC') or shutil.which('clang', path=env['PATH']) or 'clang'
    backend = 'win32.c' if os.name == 'nt' else 'linux.c'
    srcs = [ROOT / 'tests' / 'mp_check.c'] + [RT / f for f in ('mp_party.c', 'mp_wire.c', 'mp_relay.c', 'mp_client.c', 'input_mmo.c', 'input_map.c')]
    srcs += [RT / 'platform' / backend, RT / 'platform/common.c']
    libs = ['-lws2_32', '-lbcrypt', '-lpdh', '-lpsapi', '-lshell32', '-luser32', '-lwinmm', '-ladvapi32', '-lole32'] \
        if os.name == 'nt' else ['-lpthread', '-lm', '-lSDL3']
    # Detect MSVC CRT target via -dumpmachine rather than path substring (e.g. non-C: MSYS2 or LLVM clang)
    machine = subprocess.check_output([cc, '-dumpmachine'], env=env, text=True).strip().lower()
    compat = ['--rtlib=compiler-rt', '-Dstrtok_r=strtok_s', '-Dstrcasecmp=_stricmp', '-Dstrncasecmp=_strnicmp', '-D_CRT_SECURE_NO_WARNINGS'] \
        if os.name == 'nt' and 'msvc' in machine else []
    extra = os.environ.get('CFLAGS', '').split()
    subprocess.check_call([cc, '-std=gnu11', '-O1', '-Wall', '-I', str(RT), *compat, *extra, *map(str, srcs), '-o', str(exe),
                           *libs], env=env)
    return subprocess.run([str(exe)], env=env, timeout=60).returncode


if __name__ == '__main__':
    sys.exit(main())
