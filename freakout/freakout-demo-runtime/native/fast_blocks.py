"""Thread the Steam block budget and address maps through the ARM64 ABI."""
import re
from pathlib import Path
import sys

PROTO = re.compile(r'^void L_([0-9A-F]{8})\(CPU \*c\);$', re.M)
BLOCK = re.compile(r'^void L_([0-9A-F]{8})\(CPU \*restrict c\) \{', re.M)
DIRECT = re.compile(r'\bdispatch(?:_jmp)?\(c, (0x[0-9a-fA-F]+u)\);')
ARGS = 'CPU *restrict c, uint8_t *fo_low, uint8_t *fo_crt, unsigned fo_left'


def replace_one(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f'expected one {old!r}, regenerate clean blocks')
    return s.replace(old, new)


def transform(chunk, valid):
    head = chunk[:chunk.index('extern unsigned fo_block_budget;')]
    body = chunk[BLOCK.search(chunk).start():]
    if re.search(r'c->eip(?! = )|\bfo_(low|crt|left)\b', body):
        raise ValueError('block requires live EIP or has conflicting identifiers')
    declared = set(re.findall(r'FO_DIRECT\(L_([0-9A-F]{8}),', body))
    if not declared.issubset(valid):
        raise ValueError('linked edge bypasses an observation point')
    links = 0

    def link(match):
        nonlocal links
        target = match[1][2:-1].upper()
        if target not in valid:
            return match[0]
        declared.add(target)
        links += 1
        return f'FO_DIRECT(L_{target}, {match[1]});'

    body = DIRECT.sub(link, body)
    body = BLOCK.sub(lambda m: f'unsigned L_{m[1]}({ARGS}) {{', body)
    body = body.replace('return;', 'return fo_left;')
    # Indirect calls may fall through to the closing brace. Preserve the
    # dispatch() write and return the unspent part of the current quantum.
    body = body.replace('\n}', '\n    return fo_left;\n}')
    prototypes = ''.join(f'unsigned L_{pc}({ARGS});\n' for pc in sorted(declared))
    return head + '#include "fast_memory.h"\n' + prototypes + body, links


def configure(directory):
    header = (directory / 'cpu.h').read_text()
    if '#define FO_STEAM_EDITION 1' not in header:
        raise ValueError('requires Steam CPU header')
    hooks = {f'{int(re.search(r"#define " + key + r" (0x[0-9a-fA-F]+)u", header)[1], 16):08X}'
             for key in ('FO_WINMAIN', 'FO_SKIN_DEFORM', 'FO_SKIN_MATRICES')}
    main = directory / 'blocks.c'
    text = main.read_text()
    ids = set(PROTO.findall(text))
    parts = sorted(directory.glob('blocks-part-*.c'))
    edits, found, links = {}, set(), 0
    for part in parts:
        source = part.read_text()
        found.update(BLOCK.findall(source))
        edits[part], n = transform(source, ids - hooks)
        links += n
    if not links or not ids or found != ids or '0x7C420000u' not in text:
        raise ValueError('unexpected Steam block table or runtime mapping')
    text = PROTO.sub(lambda m: f'unsigned L_{m[1]}({ARGS});', text)
    text = replace_one(text, 'void (*BlockRunner)(CPU *);',
                       'unsigned (*BlockRunner)(CPU *, uint8_t *, uint8_t *, unsigned);')
    text = replace_one(text, 'unsigned fo_block_budget;', '')
    text = replace_one(text, 'for (fo_block_budget = 2048;', 'for (unsigned fo_block_budget = 2048;')
    text = replace_one(text, '--fo_block_budget;\n        block(c);',
                       'fo_block_budget = block(c, guest, runtime, fo_block_budget - 1);')
    (directory / 'fast_memory.h').write_bytes(Path(__file__).with_name('fast_memory.h').read_bytes())
    for path, source in edits.items():
        path.write_text(source)
    main.write_text(text)
    print(f'ABI: {len(ids)} blocks, {links} new direct edges, hooks {sorted(hooks)}')


if __name__ == '__main__':
    configure(Path(sys.argv[1]))
