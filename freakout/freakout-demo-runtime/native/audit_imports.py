"""List imported symbols and the static evidence for their Switch runtime bindings."""
import argparse
from collections import defaultdict
from pathlib import Path
import re
import sys

import pefile

NATIVE = Path(__file__).resolve().parent
sys.path.insert(0, str(NATIVE.parent))
from trace_boot import DATA_IMPORTS


def audit(assets):
    images = {name: pefile.PE(str(assets / name)) for name in
              ('FreakOut.exe', 'msvcp71.dll', 'msvcr71.dll', 'fmod.dll')}
    cpp_exports = {export.name.decode('ascii') for export in
                   images['msvcp71.dll'].DIRECTORY_ENTRY_EXPORT.symbols
                   if export.name and not export.forwarder}
    sources = '\n'.join(path.read_text() for path in (NATIVE / 'source').glob('*.c'))
    literals = set(re.findall(r'"([^"\\\n]+)"', sources))

    for image, pe in images.items():
        mode = 'bound by the port' if image in ('FreakOut.exe', 'msvcp71.dll') else 'original DLL dependency inventory'
        print(f'{image} ({mode})')
        for dll in pe.DIRECTORY_ENTRY_IMPORT:
            owner = dll.dll.decode('ascii')
            groups = defaultdict(list)
            for entry in dll.imports:
                symbol = entry.name.decode('ascii') if entry.name else f'#{entry.ordinal}'
                if owner.lower() == 'msvcp71.dll' and symbol in cpp_exports:
                    kind = 'guest export'
                elif symbol in DATA_IMPORTS:
                    kind = 'guest data'
                elif symbol in literals:
                    kind = 'native name match'
                else:
                    kind = 'review needed'
                groups[kind].append(symbol)
            counts = ', '.join(f'{len(names)} {kind}' for kind, names in groups.items())
            print(f'  {owner}: {counts}')
            for symbol in groups.get('review needed', ()):
                print(f'    {symbol}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('assets', type=Path)
    audit(parser.parse_args().assets)
