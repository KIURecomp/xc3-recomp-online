"""Check XC3 3.0.0's event queue and deferred IDs against native code and the production hook."""
import ctypes
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM, UC_PROT_ALL
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_X8, UC_ARM64_REG_X10, UC_ARM64_REG_X19, UC_ARM64_REG_X21, UC_ARM64_REG_X26, UC_ARM64_REG_X27

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
from nso import Nso
from patches import load
from layout import write


def defer_hook():
    work = ROOT / 'build/test/event-queue'
    write([('main', 0, 0)], work)
    source = work / 'defer.c'
    export = '__declspec(dllexport)' if os.name == 'nt' else '__attribute__((visibility("default")))'
    source.write_text(f'#include "world.c"\n{export} void defer(void *owner, uint32_t id) {{\n'
                      '    Cpu c = {0}; c.x[19] = (uintptr_t)owner; c.x[26] = id; defer_entity_hook(&c);\n}\n')
    env = dict(os.environ)
    if os.name == 'nt':
        ucrt = Path(env.get('MSYS2_ROOT', r'C:\msys64')) / 'ucrt64/bin'
        env['PATH'] = str(ucrt) + os.pathsep + env['PATH']
    cc = env.get('CC') or shutil.which('clang', path=env['PATH']) or 'clang'
    library = work / ('defer.dll' if os.name == 'nt' else 'defer.so')
    subprocess.run([cc, '-O1', '-shared', '-fPIC', '-fvisibility=hidden', '-fno-unwind-tables',
                    '-fno-asynchronous-unwind-tables', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                    '-I', ROOT / 'runtime', '-I', work, source, '-o', library], check=True, env=env)
    callback = ctypes.CDLL(str(library)).defer
    callback.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    callback.restype = None
    return callback


def main():
    main = Nso(ROOT / 'build/extracted/upd/exefs/main')
    image = main.image
    site = 0xd6af94
    table = load(ROOT / 'recomp/patches-upd.txt', [('main', 0, main.size)])
    sites = table.for_module('main', 0)
    words = sites[site][1]
    start = site + 4 - 4 * len(words)
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(0xd6a000, 0x2000)
    cpu.mem_write(0xd6a000, bytes(image[0xd6a000:0xd6c000]))
    cpu.mem_write(start, struct.pack(f'<{len(words)}I', *words))
    owner = 0x10000
    stored = (ctypes.c_uint8 * 0x1000)()
    cpu.mem_map_ptr(owner, len(stored), UC_PROT_ALL, ctypes.addressof(stored))
    cpu.reg_write(UC_ARM64_REG_X19, owner)
    cpu.reg_write(UC_ARM64_REG_X21, 74)
    cpu.reg_write(UC_ARM64_REG_X26, 0x40000)
    cpu.reg_write(UC_ARM64_REG_X27, 1)
    record = struct.pack('<QII', 0x40000, 1, 74)

    def update(count, eligible):
        cpu.mem_write(owner, bytes([0xa5]) * 0x1000)
        cpu.mem_write(owner + 0xf68, struct.pack('<Q', count))
        before = cpu.mem_read(owner, 0x1000)
        cpu.reg_write(UC_ARM64_REG_X8, 0x30020)  # end of the native lookup
        cpu.reg_write(UC_ARM64_REG_X10, 0x30010 if eligible else 0x30020)
        cpu.emu_start(start, 0xd6b01c, count=len(words) + 1)
        append = eligible and count < 64
        assert cpu.reg_read(UC_ARM64_REG_PC) == (0xd6af9c if append else 0xd6b01c), (count, eligible)
        if append:
            cpu.emu_start(0xd6af9c, 0xd6afc0)
            offset = 0x768 + count * 32
            before[offset:offset + len(record)] = record
            struct.pack_into('<Q', before, 0xf68, count + 1)
        assert cpu.mem_read(owner, 0x1000) == before, (count, eligible)

    for count in range(65):
        for eligible in (False, True):
            update(count, eligible)
    defer = defer_hook()
    for address in (0xd6a894, 0xd6a89c):
        assert main.u32(address) == table.sites['main'][address][2]
        cpu.mem_write(address, struct.pack('<I', *sites[address][1]))
    callback = table.page + 0xde8
    cpu.mem_map(table.page, 0x1000)
    cpu.mem_write(callback, struct.pack('<I', 0xd65f03c0))  # return to the native append
    cpu.hook_add(UC_HOOK_CODE, lambda uc, *_: defer(stored, uc.reg_read(UC_ARM64_REG_X26)), begin=callback, end=callback)
    cases = 0
    for count in range(129):
        for entity in {0x2ee3, 1, count // 2, count}:
            before = bytearray([0xa5] * 0x1000)
            struct.pack_into(f'<{count}I', before, 0x4a0, *range(1, count + 1))
            struct.pack_into('<Q', before, 0x6a0, count)
            cpu.mem_write(owner, bytes(before))
            cpu.reg_write(UC_ARM64_REG_X26, entity)
            cpu.emu_start(0xd6a88c, 0xd6a8a4)
            if count < 128 and entity not in range(1, count + 1):
                struct.pack_into('<I', before, 0x4a0 + count * 4, entity)
                struct.pack_into('<Q', before, 0x6a0, count + 1)
            assert cpu.mem_read(owner, len(before)) == before, (count, entity)
            cases += 1
    print(f'event_queue_check: 130 input and {cases} deferred queue cases passed')


if __name__ == '__main__':
    main()
