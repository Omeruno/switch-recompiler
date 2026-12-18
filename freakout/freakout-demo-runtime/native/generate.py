"""Generate native blocks, import bindings and DX9 shader bytecode."""
import argparse
from concurrent.futures import ProcessPoolExecutor
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tempfile

HOME = Path(__file__).resolve().parent
sys.path.insert(0, str(HOME.parent))

from lift_boot import emit
from trace_boot import Boot, GAME_EDITIONS, IMAGE_BASE, load_game_modules
from d3d_probe import ROOT_METHODS, DEVICE_METHODS, SURFACE_METHODS, TEXTURE_METHODS, BUFFER_METHODS
from input_probe import ROOT_METHODS as INPUT_ROOT, DEVICE_METHODS as INPUT_DEVICE
from video_probe import CONTROL, EVENTS, GRAPH, POSITION, WINDOW
from dx9_asm import assemble
from menu_audio_trace import MenuAudioTrace
from scene_demo import MenuInput, _KEYS, _DESCENT_KEYS
from unicorn.x86_const import UC_X86_REG_EIP

INTERFACES = (
    ('d3d_root', 'IDirect3D9', ROOT_METHODS),
    ('d3d_device', 'IDirect3DDevice9', DEVICE_METHODS),
    ('d3d_surface', 'IDirect3DSurface9', SURFACE_METHODS),
    ('d3d_texture', 'IDirect3DTexture9', TEXTURE_METHODS),
    ('d3d_vertex_buffer', 'IDirect3DVertexBuffer9', BUFFER_METHODS),
    ('d3d_index_buffer', 'IDirect3DIndexBuffer9', BUFFER_METHODS),
    ('di_root', 'IDirectInput8', INPUT_ROOT),
    ('di_device', 'IDirectInputDevice8', INPUT_DEVICE),
    ('video_graph', 'IGraphBuilder', GRAPH),
    ('video_events', 'IMediaEventEx', EVENTS),
    ('video_control', 'IMediaControl', CONTROL),
    ('video_position', 'IMediaPosition', POSITION),
    ('video_window', 'IVideoWindow', WINDOW),
)


def generate_header(boot, payload, out):
    rows = []
    for module in (boot.pe, boot.cpp):
        for group in module.DIRECTORY_ENTRY_IMPORT:
            for imp in group.imports:
                rows.append(f'    {{0x{imp.address:x}u, 0x{boot.get(imp.address):x}u}},')
    apis = [f'    {{{json.dumps(dll)}, {json.dumps(name)}}},' for dll, name in boot.apis.values()]
    data = '\n'.join((f'static const ImportBinding bindings[] = {{', *rows, '};',
                      'static const Import initial_imports[] = {', *apis, '};'))
    extras = []
    for key, dll, methods in INTERFACES:
        extras += [f'static const char *const {key}_names[] = {{',
                   *(f'    {json.dumps(item)},' for item in methods), '};',
                   f'const Methods {key} = {{"{dll}", {key}_names, sizeof {key}_names / sizeof *{key}_names}};']
    ctype = boot.crt.get_data(0x3a4d8, 512)
    lines = [f'static const uint8_t ctype_table[] = {{{", ".join(map(str, ctype))}}};']
    modules = (('FreakOut.exe', boot.pe), ('msvcp71.dll', boot.cpp), ('msvcr71.dll', boot.crt))
    for (name, module), raw in zip(modules, payload):
        digest = ', '.join(str(value) for value in hashlib.sha256(raw).digest())
        lines.append(f'    {{"{name}", 0x{module.OPTIONAL_HEADER.ImageBase:x}u, {len(raw)}u, {{{digest}}}}},')
    (out / 'game_data.inc').write_text(data + '\n' + lines[0] + '\nstatic const Module modules[] = {\n'
                                      + '\n'.join(lines[1:]) + '\n};\n', encoding='ascii')
    (out / 'exports.inc').write_text(
        f'static const uint32_t guest_qsort = 0x{boot.crt_guest["qsort"]:x}u;\n'
        f'static const uint32_t guest_setjmp3 = 0x{boot.crt_guest["_setjmp3"]:x}u;\n', encoding='ascii')
    (out / 'interfaces.inc').write_text('\n'.join(extras) + '\n', encoding='ascii')


def generate_shaders(assets, out):
    directory = assets / 'Data' / 'Common' / 'Shaders' / 'DX9'
    declarations, catalog = [], []
    for path in sorted(directory.iterdir()):
        if path.suffix.lower() not in ('.vsh', '.psh'):
            continue
        raw = path.read_bytes()
        label = f'shader_{len(catalog)}'
        shader = assemble(raw.decode('latin1'))
        tokens = ',\n    '.join(', '.join(f'0x{value:08x}u' for value in shader.tokens[i:i + 8])
                                for i in range(0, len(shader.tokens), 8))
        declarations.append(f'static const uint32_t {label}[] = {{\n    {tokens},\n}};')
        digest = ', '.join(str(value) for value in hashlib.sha256(raw).digest())
        catalog.append(f'    {{{json.dumps(path.relative_to(assets).as_posix())}, {label}, '
                       f'sizeof {label}, {len(raw)}, {{{digest}}}}},')
    if not catalog:
        raise ValueError(f'no D3D9 assembly shader sources found in {directory}')
    (out / 'shaders.inc').write_text('\n'.join((*declarations,
                                               'static const ShaderSource sources[] = {',
                                               *catalog, '};')) + '\n', encoding='ascii')


def load_menu_script(path):
    keys = {0x01: 0x1b, 0x1c: 0x0d, 0x39: 0x20, 0xc8: 0x26, 0xcb: 0x25, 0xcd: 0x27, 0xd0: 0x28}
    actions = {}
    last_frame = -1
    for line, text in enumerate(path.read_text().splitlines(), 1):
        if not text.strip():
            continue
        try:
            frame, scan, state = text.split()
            frame, scan, state = int(frame), int(scan, 16), int(state)
            if frame < 1 or frame <= last_frame or state not in (0, 1):
                raise ValueError
            actions[frame] = (keys[scan], scan, bool(state))
        except (ValueError, KeyError) as error:
            raise ValueError(f"{path}:{line} requires ascending frame, supported hex scan code, and 0 or 1") from error
        last_frame = frame
    if not actions:
        raise ValueError(f"{path} has no input events")
    return actions


def trace_menu(boot, race, reload_profile=False, navigate_steam_menu=False, input_script=None):
    if race or reload_profile:
        boot.d3d.vtables = {}
    actions = _DESCENT_KEYS if race else _KEYS
    if reload_profile:
        actions = {frame: event for frame, event in _KEYS.items() if frame <= 149 or frame in (263, 265)}
    if boot.edition == 'steam':
        actions = {frame + offset: (0x0d, 0x1c, offset == 0)
                   for frame in (192, 220, 260, 300, 325, 350, 440, 470, 500, 555, 585)
                   if frame + 3 < boot.present_limit
                   for offset in (0, 3)}
        if navigate_steam_menu:
            for frame, vk, scan in ((611, 0x25, 0xcb), (621, 0x27, 0xcd),
                                    (631, 0x28, 0xd0), (641, 0x26, 0xc8),
                                    (651, 0x1b, 0x01)):
                actions[frame] = (vk, scan, True)
                actions[frame + 3] = (vk, scan, False)
    if input_script:
        actions = input_script
    MenuInput(boot, MenuAudioTrace(boot), actions)

    def retain_recent_events(probe, _present, _draws):
        for events in (probe.events, boot.audio.events):
            if len(events) > 30000:
                del events[:-4096]

    boot.d3d.frame_sink = retain_recent_events
    address = IMAGE_BASE + boot.pe.OPTIONAL_HEADER.AddressOfEntryPoint
    try:
        for _ in range(16 if race else 10):
            boot.status = 'instruction limit'
            boot.cpu.emu_start(address, 0, count=900_000_000)
            if boot.status != 'instruction limit':
                break
            address = boot.cpu.reg_read(UC_X86_REG_EIP)
            if not address:
                boot.status = 'guest exited before the requested checkpoint'
                break
    finally:
        boot.close_files()


def trace_steam_saved_profile(payload, assets, profile, input_script=None):
    with tempfile.TemporaryDirectory(prefix='freakout-profile-trace-') as scratch:
        save = Path(scratch) / 'data/user/profile.pro'
        save.parent.mkdir(parents=True)
        shutil.copyfile(profile, save)
        boot = Boot(*payload, edition='steam', stop_at_winmain=False, assets=assets,
                    save_root=Path(scratch), isolated_saves=True, probe_audio=True,
                    present_limit=max(input_script) + 60 if input_script else 665,
                    frame_after_draw=True, drawn_frame_limit=4096,
                    guest_memory=0x20000000, trace_history=16384)
        trace_menu(boot, False, navigate_steam_menu=True, input_script=input_script)
        if not boot.status.startswith('frame boundary:'):
            raise RuntimeError(f'Steam saved-profile trace stopped at Present #{boot.d3d.present_count}: {boot.status}')
        if not any(event[0] == 'open' and event[1].lower().endswith('profile.pro') and event[3]
                   for event in boot.file_events):
            raise RuntimeError('Steam saved-profile trace did not open the profile')
        print(f'Steam saved-profile reference: reached Present #{boot.d3d.present_count}', flush=True)
        return boot.block_sizes


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('exe', type=Path)
    args.add_argument('pcrecomp', type=Path)
    args.add_argument('assets', type=Path)
    args.add_argument('--edition', choices=GAME_EDITIONS, default='demo')
    args.add_argument('--checkpoint', choices=('race', 'menu', 'startup', 'draw', 'texture'))
    args.add_argument('--out', type=Path)
    args.add_argument('--steam-menu-script', type=Path, action='append', default=[],
                      help='add a saved-profile route to the standard traces (repeatable)')
    args.add_argument('--steam-static-coverage', action='store_true',
                      help='expand reachable x86 control flow and write static-coverage.json')
    options = args.parse_args()
    steam = options.edition == 'steam'
    checkpoint = options.checkpoint or ('startup' if steam else 'menu')
    if steam and checkpoint not in ('startup', 'draw'):
        args.error('Steam supports the startup and draw checkpoints')
    if not steam and checkpoint == 'startup':
        args.error('the startup checkpoint is specific to the Steam edition')
    if options.steam_menu_script and (not steam or checkpoint != 'startup'):
        args.error('--steam-menu-script requires the Steam startup checkpoint')
    if options.steam_static_coverage and (not steam or checkpoint != 'startup'):
        args.error('--steam-static-coverage requires the Steam startup checkpoint')
    options.out = options.out or HOME / ('generated-steam' if steam else 'generated')
    try:
        payload = load_game_modules(options.exe, options.edition)
        input_scripts = [load_menu_script(path) for path in options.steam_menu_script]
    except (OSError, ValueError) as error:
        args.error(str(error))
    options.out.mkdir(parents=True, exist_ok=True)
    draw = checkpoint == 'draw'
    race = checkpoint == 'race'
    menu = checkpoint in ('menu', 'startup') or race
    assets = options.assets.resolve()
    with tempfile.TemporaryDirectory(prefix='freakout-trace-') as scratch:
        boot = Boot(*payload, edition=options.edition, stop_at_winmain=False, assets=assets,
                    save_root=Path(scratch), isolated_saves=steam, probe_audio=True,
                    present_limit=540 if steam and menu else 1220 if race else 270 if menu else 256 if draw else 12,
                    compressed_upload_limit=0 if menu or draw else 3,
                    frame_after_draw=menu or draw, drawn_frame_limit=4096 if menu else 1,
                    draw_after_worker=menu and not steam,
                    guest_memory=0x20000000 if menu else 0x08000000,
                    trace_history=16384 if menu else None,
                    instruction_limit=900_000_000 if draw else 88_000_000)
        generate_header(boot, payload, options.out)
        generate_shaders(assets, options.out)
        if menu:
            profile = boot.asset_path('Data/User/profile.pro') if steam else None
            if input_scripts and (not profile or not profile.is_file()):
                args.error('--steam-menu-script requires Data/User/profile.pro')
            if profile and profile.is_file():
                routes = [None, *input_scripts]
                with ProcessPoolExecutor(max_workers=min(3, len(routes))) as workers:
                    saved_traces = [workers.submit(trace_steam_saved_profile, payload, assets, profile, route)
                                    for route in routes]
                    trace_menu(boot, race)
                    for saved_trace in saved_traces:
                        for address, length in saved_trace.result().items():
                            boot.block_sizes[address] = max(boot.block_sizes.get(address, 0), length)
            else:
                trace_menu(boot, race)
            if not steam and boot.status.startswith('frame boundary:') and (Path(scratch) / 'data/user/profile.pro').is_file():
                reopened = Boot(*payload, stop_at_winmain=False, assets=assets, save_root=Path(scratch),
                                probe_audio=True, present_limit=300, frame_after_draw=True,
                                drawn_frame_limit=4096, guest_memory=0x20000000, trace_history=16384)
                trace_menu(reopened, False, reload_profile=True)
                if not reopened.status.startswith('frame boundary:'):
                    raise RuntimeError(f'x86 profile reopen did not reach frame 300: {reopened.status}')
                for address, length in reopened.block_sizes.items():
                    boot.block_sizes[address] = max(boot.block_sizes.get(address, 0), length)
        else:
            boot.run()
    call_count = sum(boot.api_calls.values())
    print(f'x86 reference: {boot.status}, {call_count} imports, {boot.file_bytes} bytes read',
          flush=True)
    stop = ('frame boundary:' if menu else 'drawn frame checkpoint:' if draw else 'texture checkpoint:')
    if not boot.status.startswith(stop):
        raise RuntimeError(f'x86 startup did not reach the checkpoint: {boot.status}')
    reference = {'status': boot.status, 'draws': boot.d3d.draw_count,
                 'threads': boot.thread.log, 'presents': boot.d3d.present_count, 'imports': call_count,
                 'backbuffer': boot.d3d.device_parameters[:2],
                 'api_counts': dict(boot.api_calls), 'bytes_read': boot.file_bytes,
                 'archive_reads': boot.file_reads, 'uploads': boot.d3d.uploads,
                 'd3d_api_counts': {key: value for key, value in boot.api_calls.items() if key.startswith('IDirect3D')},
                 'draw_events': [event for event in boot.d3d.events if event[0] in ('draw', 'geometry')],
                 'clear': [event for event in boot.d3d.events if event[0] == 'Clear']}
    (options.out / 'reference.json').write_text(json.dumps(reference, indent=2) + '\n')
    emit(boot, options.pcrecomp.resolve(), options.out, standalone=False, close_local_branches=menu or steam,
         native_memory=0x0c000000 if menu or steam else 0x08000000, static_coverage=options.steam_static_coverage)
    if steam:
        from x87 import configure
        configure(options.out)


if __name__ == '__main__':
    main()
