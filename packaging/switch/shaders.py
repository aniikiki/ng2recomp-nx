"""Translate the NG2 shader ABI to plume's deko3d bindings. Run in the devkitA64 container."""
import concurrent.futures as futures
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "out/nx/shaders"
DXC = ROOT / "thirdparty/XenosRecomp/thirdparty/dxc-bin"
ARCH = "arm64" if os.uname().machine == "aarch64" else "x64"
STAGES = {"vs": ("vert", 0), "gs": ("geom", 3), "ps": ("frag", 4)}

# Same offsets as SharedConstants in video.cpp. dx-layout buffer addresses
# become two float register files, a shared UBO and the guest memory SSBO.
SHARED = """
[[vk::binding(2)]] cbuffer Shared { uint4 sc[110]; };
[[vk::binding(15)]] RWByteAddressBuffer Guest;
#define g_Booleans(i) sc[40 + ((i) >> 2)][(i) & 3]
#define g_SwappedTexcoords sc[42].x
#define g_AlphaThreshold asfloat(sc[42].y)
#define g_HalfPixelOffset asfloat(sc[42].zw)
uint2 nxFetch(uint i) { return (i & 1) ? sc[44+i/2].xy : sc[43+i/2].zw; }
#define g_VertexFetch(i) nxFetch(i)
#define g_VertexElement(i) uint4(sc[91+(i)].zw,sc[92+(i)].xy)
#define g_NdcTransform asfloat(uint4(sc[107].zw,sc[108].xy))
#define g_AlphaFunc sc[108].z
#define g_ResolutionScale asfloat(sc[108].w)
"""

def lower_game(src, stage):
    slot, count = (1, 224) if stage == 'ps' else (0, 256)
    block = SHARED + f'[[vk::binding({slot})]] cbuffer Registers {{ float4 regs[{count}]; }};\n'
    src = src[:src.index("struct PushConstants")] + block + src[src.index("[[vk::constant_id"):]
    src = src.replace("vk::RawBufferLoad<uint>(g_GuestMemoryBase + (byteAddress & GUEST_MEMORY_MASK))",
                      "Guest.Load(byteAddress & GUEST_MEMORY_MASK)")
    src = src.replace("vk::RawBufferStore<uint>(g_GuestMemoryBase + (byteAddress & GUEST_MEMORY_MASK), dword)",
                      "Guest.Store(byteAddress & GUEST_MEMORY_MASK, dword)")
    def register(m):
        expr = m[1]
        if expr.isdigit():
            assert int(expr) % 16 == 0 and int(expr) // 16 < count, expr
            return f"regs[{int(expr)//16}]"
        assert expr.endswith(" * 16"), expr
        return "regs[" + expr[:-5] + "]"
    src = re.sub(r'vk::RawBufferLoad<float4>\(g_PushConstants\.\w+ShaderConstants \+ (.*?), 0x10\)', register, src)
    # Each hardware fetch slot resolves to a fixed texture/sampler pair per
    # shader. The descriptor indices still come from the draw's shared UBO.
    def descriptor(m):
        name, offset = m[1], int(m[2])
        if offset >= 512:
            return f'#define {name} nxSampler{(offset-512)//4}'
        return f'#define {name} nxTexture{offset//4}'
    src = re.sub(r'#define (\w+DescriptorIndex) vk::RawBufferLoad<uint>\(g_PushConstants.SharedConstants \+ (\d+)\)', descriptor, src)
    declarations = []
    for i in range(128):
        dim = ("2D", "3D", "Cube", "2D")[i//32]
        declarations.append(f"[[vk::binding({i+32})]] Texture{dim}<float4> nxTexture{i};")
    for i in range(32):
        declarations.append(f"[[vk::binding({i+160})]] SamplerState nxSampler{i};")
    src = src[:src.index("Texture2D<float4> g_Texture2DDescriptorHeap")] + "\n".join(declarations) + "\n" + src[src.index("uint2 getTexture2DDimensions"):]
    src = src[:src.index("uint textureHeapIndex")] + src[src.index("float2 getGuestTexture2DDimensions"):]
    src = re.sub(r'\b(tfetch(?:3D|Cube))\(uint resourceDescriptorIndex', lambda m: f'{m[1]}(Texture{m[1][6:]}<float4> resourceDescriptorIndex', src)
    src = src.replace("uint resourceDescriptorIndex", "Texture2D<float4> resourceDescriptorIndex")
    src = src.replace("uint samplerDescriptorIndex", "SamplerState samplerDescriptorIndex")
    src = re.sub(r'g_Texture\w+DescriptorHeap\[textureHeapIndex\(resourceDescriptorIndex\)\]', "resourceDescriptorIndex", src)
    src = src.replace("g_SamplerDescriptorHeap[samplerDescriptorIndex]", "samplerDescriptorIndex")
    src = src.replace("(float((resourceDescriptorIndex >> 20) + 2) * 0.5)", "1.0")
    return src

def lower_internal(src, name):
    if name == "debug_ps":
        return "[[vk::binding(2)]] cbuffer Shared { uint4 sc[110]; };\nfloat4 main(): SV_Target { return asfloat(sc[109]); }"
    src = src.replace("[[vk::push_constant]]", "[[vk::binding(5)]]")
    src = re.sub(r'(Texture2D(?:MS)?<\w+>) g_Texture\w+DescriptorHeap\[\] : register.*?;', r'[[vk::binding(32)]] \1 nxSource;', src)
    src = src.replace("SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);", "[[vk::binding(160)]] SamplerState nxSampler;")
    src = re.sub(r'g_Texture\w+DescriptorHeap\[g_PushConstants.TextureIndex\]', "nxSource", src)
    src = src.replace("g_SamplerDescriptorHeap[g_PushConstants.SamplerIndex]", "nxSampler")
    if name == "present_ps":
        src = "[[vk::binding(33)]] Texture2D<float4> nxGamma;\n" + src.replace("g_Texture2DDescriptorHeap[g_PushConstants.GammaTableIndex]", "nxGamma")
    return src

def bindings(glsl, internal):
    glsl = glsl.replace("gl_VertexIndex", "gl_VertexID").replace("gl_InstanceIndex", "gl_InstanceID")
    tex = []
    def sampler(m):
        slot = int(m[1]) - 32
        assert 0 <= slot < 128, m[0]
        if not internal:
            t, s = slot*4, 512 + slot%32*4
        else:
            t, s = (8,65535) if slot == 1 else (0,4 if internal in ("present_ps","image_ps") else 65535)
        k = len(tex)
        tex.append(f"{k}:{t}:{s}")
        return f"layout(binding = {k}) uniform {m[2]}"
    glsl = re.sub(r'layout\(binding = (\d+)\) uniform (\w*sampler\w*)', sampler, glsl)
    assert len(tex) <= 32
    ubo = ssbo = 0
    for n, storage in re.findall(r'layout\(binding = (\d+), (std140|std430)\)', glsl):
        if storage == "std140":
            ubo |= 1 << int(n)
        else:
            ssbo |= 1 << int(n)
    meta = f"// banjo-dk ubo={ubo:x} ssbo={ssbo:x} tex={int(bool(tex))} texb={','.join(tex)} vin=\n"
    return glsl.replace("\n", "\n"+meta, 1)

def alpha_source(text):
    # Match Deko3DDevice::loadVariant's insertion right after #version.
    assert '#define SPIRV_CROSS_CONSTANT_ID_0 0u' in text and 'g_SpecConstants & 2u' in text
    return text.replace('\n', '\n#define SPIRV_CROSS_CONSTANT_ID_0 2u\n', 1)

def source_key(source):
    # plume uses FNV-1a over the exact variant GLSL, including comments.
    key = 0xcbf29ce484222325
    for byte in source.encode():
        key = ((key ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return key

def run(*args):
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
    if r.returncode:
        raise RuntimeError(f'{Path(args[0]).name} ({r.returncode}) {r.stdout[:900]}')
    return r.stdout

def compile_one(name):
    stage = name[-2:]
    kind, sid = STAGES[stage]
    internal = not re.fullmatch('[0-9a-f]{16}_[pv]s', name)
    hlsl = (ROOT / 'src/gpu/shaders' if internal else OUT / 'hlsl') / (name+'.hlsl')
    target = OUT / 'nx' / name
    try:
        src = hlsl.read_text()
        shader = lower_internal(src, name) if internal else lower_game(src, stage)
        h = target.with_suffix('.hlsl')
        spv = target.with_suffix('.spv')
        glsl = target.with_suffix('.glsl')
        dksh = target.with_suffix('.dksh')
        h.write_text(shader)
        # DkDeviceFlags_OriginUpperLeft puts clip Y=+1 at the top. The TU3
        # NDC transform already uses that convention. Only the internal
        # fullscreen triangle starts in Vulkan clip space (Y=-1 at UV 0).
        flags = ['-fvk-invert-y'] if name == 'fullscreen_vs' else []
        run(DXC/'bin'/ARCH/'dxc-linux','-T',stage+'_6_0','-E','main','-HV','2021','-spirv','-fvk-use-dx-layout',
            '-Qstrip_debug','-I',ROOT/'src/gpu/shaders',*flags,'-Fo',spv,h)
        run('spirv-val', spv)
        text = run('spirv-cross', spv, '--version','450','--no-es','--combined-samplers-inherit-bindings')
        text = bindings(text, name if internal else None)
        if not internal and stage == "vs":
            # NG2 only specializes the alpha test. No TU3 vertex program
            # reads this constant. Exposing it to plume would trigger a
            # redundant runtime compile for every alpha-tested vertex shader.
            assert text.count('g_SpecConstants') == 1
            text, count = re.subn(r'#ifndef SPIRV_CROSS_CONSTANT_ID_0\n'
                                  r'#define SPIRV_CROSS_CONSTANT_ID_0 0u\n#endif\n'
                                  r'const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;\n', '', text)
            assert count == 1
        if not internal and stage == "ps":
            alpha = target.with_suffix('.alpha.glsl')
            alpha.write_text(alpha_source(text))
            run('uam', '-s', kind, '-o', target.with_suffix('.alpha.dksh'), alpha)
        glsl.write_text(text)
        run('uam','-s',kind,'-o',dksh,glsl)
        data = dksh.read_bytes()
        assert data[:4] == b'DKSH'
        target.with_suffix('.blob').write_bytes(struct.pack('<4I', 0x334b4442, sid, len(text.encode()), len(data)) + text.encode() + data)
    except Exception as exc:
        print(f'FAIL {name} {exc!s}', flush=True)
        return False
    return True

if __name__ == "__main__":
    os.environ['LD_LIBRARY_PATH'] = str(DXC/'lib'/ARCH)
    (OUT/'nx').mkdir(parents=True, exist_ok=True)
    games = [line.split()[0] for line in (OUT/'hlsl/entries.txt').read_text().splitlines()]
    internal = sorted(f.stem for f in (ROOT/'src/gpu/shaders').glob('*.hlsl'))
    names = sys.argv[1:] or (internal+games)
    with futures.ThreadPoolExecutor(max_workers=int(os.getenv('JOBS','3'))) as pool:
        count = sum(pool.map(compile_one, names))
    print(f'{count}/{len(names)} shaders compiled')
    sys.exit(count != len(names))
