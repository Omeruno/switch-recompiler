"""Read the original level script needed by Lua's loose-file interface."""
from io import BytesIO
from pathlib import PurePosixPath
import struct
import zlib


_HEADER = struct.Struct('<3I')
_ENTRY = struct.Struct('<2I')
_SIZE = struct.Struct('<I')


def _archive_path(name):
    if ':' in name:
        return None
    path = PurePosixPath(name.replace('\\', '/'))
    return None if path.is_absolute() or '..' in path.parts else path.as_posix()


def _path_key(path):
    raw = path.encode('latin1').upper()
    return zlib.crc32(b''.join(struct.pack('<i', byte if byte < 128 else byte - 256) for byte in raw))


def _file_key(assets, path):
    key = _path_key(path)
    filemap = assets / 'filemap.txt'
    if not filemap.is_file():
        return key
    with filemap.open(encoding='latin1') as source:
        for line in source:
            number = line.rstrip('\r\n')
            if not number.isascii() or not number.isdecimal() or int(number) != key:
                continue
            alias = _archive_path(source.readline().rstrip('\r\n'))
            if not alias or not alias.lower().startswith('data2/'):
                raise ValueError('invalid level script filemap record')
            return _path_key(alias)
    return key


def open_level_script(assets, name, mode):
    path = _archive_path(name)
    if assets is None or path is None or not path.lower().endswith('.lua') or mode not in ('r', 'rb'):
        return None
    if not (assets / 'Data2.bnd').is_file():
        return None
    key = _file_key(assets, path)
    with (assets / 'Data2.bnd').open('rb') as archive:
        total = archive.seek(0, 2)
        archive.seek(0)
        if total < _HEADER.size:
            raise ValueError('invalid Data2.bnd header')
        _, version, count = _HEADER.unpack(archive.read(_HEADER.size))
        index_size = count * _ENTRY.size
        index_at = total - index_size
        if version != 0x0001D0BE or not 0 < count <= 65536 or index_at < _HEADER.size:
            raise ValueError('invalid Data2.bnd header')
        archive.seek(index_at)
        offsets = [offset for entry_key, offset in _ENTRY.iter_unpack(archive.read(index_size))
                   if entry_key == key]
        if not offsets:
            return None
        if len(offsets) != 1 or not _HEADER.size <= offsets[0] <= index_at - _SIZE.size:
            raise ValueError('invalid or missing level script archive record')
        archive.seek(offsets[0])
        size, = _SIZE.unpack(archive.read(_SIZE.size))
        if not 0 < size <= min(index_at - archive.tell(), 1024 * 1024):
            raise ValueError('invalid level script size')
        data = archive.read(size)
        if len(data) != size:
            raise ValueError('incomplete level script')
    if mode == 'r':
        data = data.replace(b'\r\n', b'\n')
    return BytesIO(data)
