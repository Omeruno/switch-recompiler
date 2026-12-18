"""Install the Steam runtime's masked x87 conversions after lifting."""
import re
from pathlib import Path


def configure(directory):
    header = directory / "cpu.h"
    text = header.read_text()
    if "#define FO_X87_RC" in text:
        raise ValueError("use fresh generated blocks")
    if text.count('sw |= 0x4700u;') != 1 or text.count('uint32_t fpu_sw;') != 1:
        raise ValueError("unexpected x87 runtime")
    text = text.replace('sw |= 0x4700u;', 'sw |= 0x4500u;')
    text = text.replace('uint32_t fpu_sw;', 'uint32_t fo_control;\n    uint32_t fpu_sw;')
    # The conversion must be checked before the C cast, including on AArch64,
    # whose saturating integer conversion does not give x87 integer indefinite.
    begin, end = text.index('static inline void   wri32('), text.index('/* fcom/fcomp:')
    helpers = (Path(__file__).parent / 'x87_helpers.h').read_text()
    header.write_text(text[:begin] + helpers + '\n' + text[end:])
    sites = 0
    for part in directory.glob('blocks*.c'):
        body = part.read_text()
        body, count = re.subn(r'\bwri(16|32|64)\(', r'fo_wri\1(c, ', body)
        body = body.replace('nearbyint(*fst(c, 0))', 'fo_round(c, *fst(c, 0))')
        sites += count
        part.write_text(body)
    print(f'x87 integer stores: {sites}')


if __name__ == '__main__':
    import sys
    configure(Path(sys.argv[1]))
