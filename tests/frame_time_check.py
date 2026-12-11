"""Check the XC3 3.0.0 Class portrait and particle clocks with the installed game and Unicorn."""
import struct
import sys
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_S0, UC_ARM64_REG_SP, UC_ARM64_REG_W0,
                                 UC_ARM64_REG_X0, UC_ARM64_REG_X8, UC_ARM64_REG_X19, UC_ARM64_REG_X20)

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
from nso import Nso
from patches import adrp, load


def branch(start, end):
    return 0x14000000 | ((end - start) // 4 & 0x3ffffff)


def check(main, table, realtime):
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    scratch = table.page + 0x2000
    app, particle, emitter, stack = (scratch + offset for offset in (0, 0x2000, 0x3000, 0x5000))
    cpu.mem_map(0, stack + 0x1000)
    cpu.mem_write(0, bytes(main.image[:main.text[1]]))
    cpu.reg_write(UC_ARM64_REG_SP, stack)
    cpu.reg_write(UC_ARM64_REG_X20, particle)

    def write(pc, *words):
        cpu.mem_write(pc, struct.pack(f'<{len(words)}I', *words))

    def run(start, end):
        cpu.emu_start(start, end, count=100)
        assert cpu.reg_read(UC_ARM64_REG_PC) == end, hex(start)

    portraits = [(0x6ff924, 0x6ff998, 0x6ff9a0, 0x40), (0x731284, 0x731300, 0x731310, 0x98)]
    sites = [0xf440, 0x2b7a4]
    if realtime:
        sites += [0xf3dc, 0xf3e8, 0xf400, 0xf438]
    for start, reset, end, _ in portraits:
        sites += [start, start + 12, start + 20, reset]
        write(start + 24, branch(start + 24, reset))  # skip the draw calls
        write(reset + 4, branch(reset + 4, end))
    for index, site in enumerate(sites):
        _, patch, original = table.sites['main'][site]
        assert main.u32(site) == original, hex(site)
        stub = table.page + 0x1000 + index * 64
        words = [adrp(stub, table.page, word[1]) if isinstance(word, tuple) else word for word in patch]
        write(site, branch(site, stub))
        write(stub, *words, branch(stub + 4 * len(words), site + 4))

    # In whole-vsync mode the guest reads the display timer. Return the chosen interval from the patch page.
    write(0x1280d14, adrp(0x1280d14, table.page, 8), 0xbd400500, 0xd65f03c0)
    rates = (30, 60, 120, 144, 240, 360, 0) if realtime else (30, 60)
    for rate in rates:
        intervals = [1 / rate] * rate if rate else [1 / 45, 1 / 90] * 30
        for speed in (1.0, 0.0, 0.5):
            cpu.mem_write(particle + 0x440, bytes(4))
            cpu.mem_write(emitter + 0x1dc, struct.pack('<f', 1.0))
            cpu.mem_write(emitter + 0x80, struct.pack('<f', speed or 1.0))
            cpu.mem_write(app + 0x10c8, struct.pack('<I', 8))  # nine console frames per portrait
            for _, _, _, timer in portraits:
                cpu.mem_write(app + timer, bytes(4))
            advances = [0, 0]
            for dt in intervals:
                cpu.mem_write(table.page, struct.pack('<ffi', dt * 30, dt, round(1 / dt)))
                cpu.reg_write(UC_ARM64_REG_X19, app)
                cpu.reg_write(UC_ARM64_REG_W0, 2 if rate == 30 else 1)
                run(0xf3d8, 0xf444)
                for index, (start, _, end, timer) in enumerate(portraits):
                    before = int.from_bytes(cpu.mem_read(app + timer, 4), 'little')
                    cpu.reg_write(UC_ARM64_REG_X0, app)
                    run(start - 4, end)
                    advances[index] += int.from_bytes(cpu.mem_read(app + timer, 4), 'little') < before
                cpu.reg_write(UC_ARM64_REG_S0, 0x3f800000 if speed else 0)
                run(0x2b7a4, 0x2b7a8)
                cpu.reg_write(UC_ARM64_REG_X19, emitter)
                cpu.reg_write(UC_ARM64_REG_X8, emitter)
                run(0x11322d4, 0x113230c)
                cpu.reg_write(UC_ARM64_REG_S0, int.from_bytes(cpu.mem_read(stack, 4), 'little'))
                run(0x10ed574, 0x10ed5bc)
            elapsed, = struct.unpack('<f', cpu.mem_read(particle + 0x444, 4))
            assert abs(elapsed - sum(intervals) * speed) < 2e-5, (realtime, rate, speed, elapsed)
            for index, (_, _, _, timer) in enumerate(portraits):
                remainder = int.from_bytes(cpu.mem_read(app + timer, 4), 'little') / 65536
                frames = 9 * advances[index] + remainder
                assert 0 <= remainder < 9, (timer, remainder)
                assert abs(frames - 30 * sum(intervals)) < 0.003, (rate, timer, frames)


if __name__ == '__main__':
    main = Nso(ROOT / 'build/extracted/upd/exefs/main')
    table = load(ROOT / 'recomp/patches-upd.txt', [('main', 0, main.size)])
    for realtime in (True, False):
        check(main, table, realtime)
    print('frame_time_check: 27 timing cases passed')
