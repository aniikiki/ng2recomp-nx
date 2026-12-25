"""Build guarded game programs with the Vulkan smoke renderer's ABI."""
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from shaders import instance_name, instance_bits, INSTANCE_TABLES
from shaders import ARCH, DXC, INSTANCE_BITS, INSTANCE_VS, OUT, instance_vertex, run
from shaders import LIGHT_PROGRAMS, lighting_name, lighting_vertex, lighting_table
from shaders import MATERIAL_PIXELS, material_name, material_pixel, material_table
from shaders import TONE_INPUTS, tone_table, tone_shader
from shaders import SHADOW_VARIANTS, shadow_name, shadow_pixel, shadow_table
from shaders import geometry_table, geometry_vertex
from shaders import PARTICLE_KEYS, particle_table, particle_shader
from shaders import UNORM_INPUTS, unorm_table, unorm_pixel
from shaders import COMPOSITE_PS, composite_pixel, SCENE_PIXELS, scene_pixel, GREATER_NAMES, greater_pixel


def generate(output):
    os.environ['LD_LIBRARY_PATH'] = str(DXC/'lib'/ARCH)
    generic = (OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text()
    lines = ['#include "packaging/switch/instance_vertex.h"']
    output.parent.mkdir(parents=True, exist_ok=True)

    def embed(name, source):
        shader = output.with_name(name + '.hlsl')
        spirv = shader.with_suffix('.spv')
        shader.write_text(source)
        stage = name[-2:]
        assert stage in ('vs', 'ps')
        flags = ['-fvk-invert-y'] if stage == 'vs' else []
        run(DXC/'bin'/ARCH/'dxc-linux', '-T', stage+'_6_0', '-E', 'main', '-HV', '2021',
            '-all-resources-bound', '-spirv', '-fvk-use-dx-layout', *flags,
            '-Qstrip_debug', '-Fo', spirv, shader)
        raw = spirv.read_bytes()
        lines.append(f'alignas(4) static const uint8_t {name}[] = {{')
        lines.extend(','.join(map(str, raw[j:j+32])) + ',' for j in range(0, len(raw), 32))
        lines.append('};')
        return name, len(raw)

    for mode, table in INSTANCE_TABLES:
        variants = []
        for i, bits in enumerate(instance_bits(mode)):
            name = instance_name(bits, mode)
            embed(name, instance_vertex(generic, bits, mode))
            lines.append(f'static_assert(ng2::nx::InstanceVertex::bits[{INSTANCE_BITS.index(bits)}] == {bits:#x});')
            variants.append(f'{{{name}, sizeof({name})}}')
        lines.append('extern const ng2::nx::InstanceProgram ' + table + '[] = {' + ','.join(variants) + '};')
    lighting = []
    for program in LIGHT_PROGRAMS:
        name = f'{program[0]:016x}_vs'
        base = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        lighting.append([embed(lighting_name(program, three), lighting_vertex(base, program, three))
                         for three in (False, True)])
    lighting_table(lines, lighting)

    def hardware(name, program, three, mode):
        base = (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()
        return embed(name, geometry_vertex(base, program, three, mode))

    geometry_table(lines, hardware)
    materials = []
    for program in MATERIAL_PIXELS:
        base = (OUT/'hlsl'/f'{program[1]:016x}_ps.hlsl').read_text()
        materials.append(embed(material_name(program), material_pixel(base, program)))
    material_table(lines, materials)
    shadows = []
    for ps, intact in SHADOW_VARIANTS:
        base = (OUT/'hlsl'/f'{ps:016x}_ps.hlsl').read_text()
        shadows.append(embed(shadow_name(ps, intact), shadow_pixel(base, ps, intact)))
    shadow_table(lines, shadows)
    tone = []
    for name in TONE_INPUTS:
        base = (OUT/'hlsl'/(name + '.hlsl')).read_text()
        tone.append(embed('tone_' + name, tone_shader(base, name)))
    tone_table(lines, tone)
    particles = []
    for name in PARTICLE_KEYS:
        base = (OUT/'hlsl'/(name+'.hlsl')).read_text()
        particles.append(embed('particle_' + name, particle_shader(base, name)))
    particle_table(lines, particles)
    unorm = []
    for name in UNORM_INPUTS:
        base = (OUT/'hlsl'/(name+'.hlsl')).read_text()
        unorm.append(embed('unorm_' + name, unorm_pixel(base, name)))
    unorm_table(lines, unorm)
    base = (OUT/'hlsl'/f'{COMPOSITE_PS}.hlsl').read_text()
    name, _ = embed('nx_composite_ps', composite_pixel(base))
    lines.append('#include <span>')
    lines.append(f'extern const std::span<const uint8_t> g_ng2CompositeSpirv{{{name}}};')
    # A hash match substitutes the exact same pixel body tested on deko3d.
    pairs = []
    for program in SCENE_PIXELS + GREATER_NAMES:
        base = (OUT/'hlsl'/f'{program}.hlsl').read_text()
        transform = greater_pixel if program in GREATER_NAMES else scene_pixel
        name, _ = embed('nx_' + program, transform(base))
        pairs.append(f'case 0x{program[:-3]}ULL: return {name};')
    lines.append('std::span<const uint8_t> Ng2ScenePixel(uint64_t h) { switch (h) {')
    lines.extend(pairs)
    lines.append('default: return {}; } }')
    output.write_text('\n'.join(lines) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
