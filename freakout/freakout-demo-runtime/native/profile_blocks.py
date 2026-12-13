"""Instrument only translated x86 CALL/RET boundaries, preserving direct edges."""
import argparse
from pathlib import Path
import re

CALL = re.compile(r'(push32\(c, 0x[0-9A-Fa-f]+u\); )(?=(?:dispatch\(c, |FO_DIRECT\(L_[0-9A-Fa-f]+, )(0x[0-9A-Fa-f]+u|_ct)\);)')
RET = 'c->eip = rd32(c->esp);'
HEADER = """
extern unsigned fo_trace_active;
void fo_trace_call(uint32_t address, uint32_t sp);
void fo_trace_return(uint32_t sp);
"""


def instrument(body):
    if HEADER in body:
        raise ValueError('already instrumented, regenerate blocks first')
    body, calls = CALL.subn(r'\1if (__builtin_expect(fo_trace_active, 0)) fo_trace_call(\2, c->esp); ', body)
    returns = body.count(RET)
    body = body.replace(RET, 'if (__builtin_expect(fo_trace_active, 0)) fo_trace_return(c->esp);\n    ' + RET)
    return body.replace('#include "cpu.h"', '#include "cpu.h"\n' + HEADER, 1), calls, returns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    directory = parser.parse_args().directory
    paths = sorted(directory.glob('blocks-part-*.c'))
    if not paths:
        parser.error('expected --steam-static-coverage output')
    edits = {path: instrument(path.read_text()) for path in paths}
    calls = sum(r[1] for r in edits.values())
    returns = sum(r[2] for r in edits.values())
    if not calls or not returns:
        parser.error('unrecognized PCRecomp output')
    for path, (body, _, _) in edits.items():
        path.write_text(body)
    print(f'Profile sites: {calls} calls and {returns} returns')


if __name__ == '__main__':
    main()
