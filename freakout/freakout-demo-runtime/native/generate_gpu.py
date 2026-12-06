"""Compile the live renderer's built-in shaders and the game's DX9 programs."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from dx9_asm import assemble
from dx9_glsl import commands, register_type, translate


def passthrough():
    lines = ['#version 460', 'layout(location=0) in vec4 position;']
    for i in range(10):
        lines.append(f'layout(location={i + 1}) in vec4 value{i};')
        lines.append(f'layout(location={i}) out vec4 varying{i};')
    lines += ['void main() {', '    gl_Position = position;']
    lines += [f'    varying{i} = value{i};' for i in range(10)]
    return '\n'.join((*lines, '}'))


def fixed():
    return """#version 460
layout(location=0) in vec4 tint;
layout(location=2) in vec4 uv;
layout(location=0) out vec4 color;
layout(binding=0) uniform sampler2D image0;
layout(binding=1) uniform sampler2D image1;
layout(std140,binding=0) uniform Combiner {
    uvec4 stage[2];
    vec4 factor;
};

vec4 argument(uint mode, vec4 current, vec4 texel)
{
    vec4 value = current;
    switch (mode & 15u) {
    case 0u: value = tint; break;
    case 2u: value = texel; break;
    case 3u: value = factor; break;
    }
    if ((mode & 32u) != 0u) value = value.aaaa;
    if ((mode & 16u) != 0u) value = 1.0 - value;
    return value;
}

vec4 combine(uint code, vec4 current, vec4 texel)
{
    vec4 first = argument(code >> 8u, current, texel);
    vec4 second = argument(code >> 16u, current, texel);
    switch (code & 255u) {
    case 2u: return first;
    case 3u: return second;
    case 4u: return first * second;
    case 5u: return 2.0 * first * second;
    case 6u: return 4.0 * first * second;
    case 7u: return first + second;
    default: return current;
    }
}

vec4 apply_stage(uvec4 state, vec4 current, vec4 texel)
{
    return clamp(vec4(combine(state.x, current, texel).rgb,
                      combine(state.y, current, texel).a), 0.0, 1.0);
}

void main()
{
    vec4 current = tint;
    if (stage[0].x != 0u)
        current = apply_stage(stage[0], current, stage[0].z != 0u ? texture(image0, uv.xy) : vec4(1.0));
    if (stage[1].x != 0u)
        current = apply_stage(stage[1], current, stage[1].z != 0u ? texture(image1, uv.zw) : vec4(1.0));
    color = current;
}
"""


def compile_program(uam, temporary, stage, code):
    source, output = temporary / 'shader.glsl', temporary / 'shader.dksh'
    source.write_text(code)
    subprocess.run([uam, '-s', stage, '-o', str(output), str(source)], check=True)
    blob = output.read_bytes()
    if not blob.startswith(b'DKSH'):
        raise ValueError('uam produced an invalid shader file')
    return blob


def generate(assets, output, uam):
    shader_dir = assets / 'Data/Common/Shaders/DX9'
    shaders = [path for path in sorted(shader_dir.iterdir()) if path.suffix.lower() in ('.vsh', '.psh')]
    programs = [(-3, 'passthrough', 'vert', passthrough()),
                (-1, 'fixed-function combiner', 'frag', fixed())]
    for i, path in enumerate(shaders):
        shader = assemble(path.read_text(encoding='latin1'))
        if shader.kind == 'v':
            programs.append((i, path.name, 'vert', translate(shader, native_vertex=True)))
        elif not any(token & 65535 == 31 and register_type(words[1]) == 10 and
               (words[0] >> 27 & 15) != 2 for token, words in commands(shader)):
            programs.append((i, path.name, 'frag', translate(shader)))
    declarations, catalog, indices = [], [], []
    with tempfile.TemporaryDirectory(prefix='freakout-gpu-') as scratch:
        for i, (source, name, stage, code) in enumerate(programs):
            blob = compile_program(uam, Path(scratch), stage, code)
            rows = [', '.join(f'0x{byte:02x}' for byte in blob[at:at + 16]) for at in range(0, len(blob), 16)]
            data = ',\n    '.join(rows)
            declarations.append(f'static const uint8_t gpu_code_{i}[] = {{\n    {data}\n}};')
            catalog.append(f'    {{{source}, {json.dumps(name)}, gpu_code_{i}, sizeof gpu_code_{i}}},')
            indices.append(f'    [{source + 3}] = {i + 1},')
    output.write_text('\n'.join((*declarations, 'static const GpuCode gpu_programs[] = {', *catalog, '};',
                                 'static const unsigned gpu_program_indices[] = {', *indices, '};', '')))
    print(f'Compiled {len(programs) - 2} DX9 programs and two built-in programs.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('assets', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--uam', default='uam')
    args = parser.parse_args()
    generate(args.assets, args.output, args.uam)
