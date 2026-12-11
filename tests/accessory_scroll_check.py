"""Exercise the accessory menu's native row and viewport restoration."""
import struct
import sys
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X19

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
from patches import load


def main():
    sites = load(ROOT / 'recomp/patches-upd.txt', [('main', 0, 0)]).sites['main']
    cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    cpu.mem_map(0x1000, 0x5000)
    owner, rows = 0x2000, 0x4000
    cpu.mem_write(owner + 0x1ef8, struct.pack('<Q', rows))
    cpu.reg_write(UC_ARM64_REG_X19, owner)

    def run(addresses):
        words = [word for address in addresses for word in sites[address][1]]
        cpu.mem_write(0x1000, struct.pack(f'<{len(words)}I', *words))
        cpu.ctl_remove_cache(0x1000, 0x1100)
        cpu.emu_start(0x1000, 0x1000 + 4 * len(words))

    for selected, scroll, count, expected in [(15, 13, 20, (15, 13)), (15, 13, 15, (0, 0)), (-1, 0, 3, (0, 0)), (0, 3, 0, (0, 0))]:
        cpu.mem_write(rows + 0x14, struct.pack('<iiiI', selected, scroll, 1, count))
        cpu.reg_write(UC_ARM64_REG_X0, rows)
        run((0x8647d0, 0x8647d4))
        assert (cpu.reg_read(UC_ARM64_REG_X1), cpu.reg_read(UC_ARM64_REG_X2)) == expected

    cpu.mem_write(rows + 0x14, struct.pack('<ii', 15, 13))
    run((0x862660,))
    assert cpu.mem_read(rows + 0x14, 8) == bytes(8)


if __name__ == '__main__':
    main()
    print('accessory_scroll_check: 5 cases passed')
