"""Find where code and data addresses of one build of main sit in another build of the same game.

Usage: port_sites.py <old main> <new main> <hex offset> [<hex offset> ...]
       port_sites.py <old main> <new main> --patches recomp/patches-upd.txt   (prints the table moved to the new build)

A code offset is found by its neighbourhood: the instruction words around it, with the fields that change when code
moves (branch targets, adrp pages, literal and page offsets) blanked, are looked up in the new text; the window grows
until exactly one place matches. Data moves with its segment, rodata is found by its bytes (port_data).
"""
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'recomp'))
from nso import Nso  # noqa: E402

# (opcode mask, opcode value, bits kept) of instructions whose immediate depends on where code or data sits.
MOVABLE = [
    (0x1f000000, 0x10000000, 0x9f00001f),  # adr, adrp
    (0x7c000000, 0x14000000, 0xfc000000),  # b, bl
    (0xff000010, 0x54000000, 0xff00001f),  # b.cond
    (0x7e000000, 0x34000000, 0xff00001f),  # cbz, cbnz
    (0x7e000000, 0x36000000, 0xfff8001f),  # tbz, tbnz
    (0x3b000000, 0x18000000, 0xff00001f),  # ldr literal
    (0x7f800000, 0x11000000, 0xffc003ff),  # add immediate (page offset after adrp)
    (0x3b000000, 0x39000000, 0xffc003ff),  # ldr / str unsigned offset
]


def masked(words):
    out = words.copy()
    for mask, value, keep in MOVABLE:
        hit = (words & mask) == value
        out[hit] &= keep
    return out


class Build:
    def __init__(self, path):
        self.nso = Nso(path)
        self.words = np.frombuffer(bytes(self.nso.image[:self.nso.text[1] & ~3]), '<u4')
        self.masked = masked(self.words)
        self.bytes = self.masked.tobytes()

    def find(self, pattern):
        """Word indexes where the masked pattern occurs (at most two: enough to tell unique from not)."""
        hits, at = [], 0
        while len(hits) < 2:
            at = self.bytes.find(pattern, at)
            if at < 0:
                break
            if at % 4 == 0:
                hits.append(at // 4)
            at += 1
        return hits


def port_code(old, new, off):
    """The new offset of the instruction at old offset `off`, or None when no window matches exactly once."""
    if off < 0 or off % 4 != 0 or off >= len(old.masked) * 4:
        return None
    i = off // 4
    for before, after in ((0, 8), (4, 8), (8, 16), (16, 32), (32, 64), (64, 128)):
        lo, hi = max(i - before, 0), min(i + after, len(old.masked))
        hits = new.find(old.masked[lo:hi].tobytes())
        if len(hits) == 1:
            return (hits[0] + i - lo) * 4
        if not hits:
            return None
    return None


def port_data(old, new, off):
    """The new offset of data at old offset `off`. Data and bss move with their segment when it kept its size (the
    words that differ are pointers into moved code); rodata is found by the 64 bytes from 16 before it."""
    o, n = old.nso, new.nso
    if off >= o.data[0]:
        same = o.data[1] == n.data[1] and o.bss_size == n.bss_size
        return off - o.data[0] + n.data[0] if same else None
    if off < 16 or off + 48 > len(o.image):
        return None
    window = bytes(o.image[off - 16:off + 48])
    lo, hi = n.rodata[0], n.rodata[0] + n.rodata[1]
    at = n.image.find(window, lo, hi)
    return at + 16 if at >= 0 and n.image.find(window, at + 1, hi) < 0 else None


def port(old, new, off):
    return port_code(old, new, off) if off < old.nso.text[1] else port_data(old, new, off)


def port_bl(old, new, word, site, at):
    """A bl replacement word lifted at old `site`, encoded at new `at` for its target's new place."""
    target = site + ((word & 0x3ffffff) ^ 0x2000000) * 4 - (0x2000000 * 4)
    moved = port_code(old, new, target)
    if moved is None:
        sys.exit(f'bl target {target:x} not found')
    return 0x94000000 | ((moved - at) // 4 & 0x3ffffff)


def port_patches(old, new, path):
    """The patch table at `path` with every site's offset, original word and bl replacement words moved to the new
    build (a bl original keeps its opcode but not its target)."""
    lines = []
    for line in Path(path).read_text().splitlines():
        code, sep, comment = line.partition('#')
        f = code.split()
        if f and f[0] == 'site' and len(f) >= 5:
            site = int(f[3], 16)
            at = port_code(old, new, site) if f[2] == 'main' else site
            if at is None:
                sys.exit(f'not found: {line}')
            word = np.array([int(f[4], 16)], '<u4')
            if masked(word)[0] != new.masked[at // 4]:
                sys.exit(f'original word differs at {at:x}: {line}')
            f[3], f[4] = f'{at:x}', f'{new.words[at // 4]:08x}'
            f[5:] = [f'{port_bl(old, new, int(w, 16), site, at):08x}' if w[0] != '@' and int(w, 16) >> 26 == 0x25 else w
                     for w in f[5:]]
            line = ' '.join(f) + (f'  {sep}{comment}' if sep else '')
        lines.append(line)
    return '\n'.join(lines) + '\n'


def main(argv):
    if len(argv) < 3 or (argv[2] == '--patches' and len(argv) < 4):
        sys.exit('usage: port_sites.py <old main> <new main> (<hex offset>... | --patches <file>)')
    old, new = Build(argv[0]), Build(argv[1])
    if argv[2] == '--patches':
        sys.stdout.write(port_patches(old, new, argv[3]))
        return
    for a in argv[2:]:
        at = port(old, new, int(a, 16))
        print(a, '->', 'not found' if at is None else f'{at:x}')


if __name__ == '__main__':
    main(sys.argv[1:])
