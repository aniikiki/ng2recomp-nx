"""Rotate verified local Switch test packages and disposable Docker outputs."""
import argparse
import filecmp
import mmap
from pathlib import Path
import re
import struct


def regular(path):
    return not path.is_symlink() and path.is_file()


def directory(path):
    return not path.is_symlink() and path.is_dir()


def package(folder, number):
    return folder / f'ng2-startup-0.1.{number}.nro'


def tower_verified(folder, number):
    """Accept a completed tower-only run with the packaged build's trace."""
    run = folder / f'cg{number}'
    report = folder / f'cg{number}.tower'
    if not (regular(report) and directory(run) and regular(run / 'chapter-result')):
        return False
    match = re.match(r'docker ([0-9a-f]{16}) updates=136 pictures=(\d+) ', report.read_text())
    if not match or not 136 <= int(match[2]) <= 272:
        return False
    if not any(regular(p) and 1294 <= int(p.stem[-4:]) <= 1429 and p.stat().st_size >= 12000
               for p in run.glob('tower-[0-9][0-9][0-9][0-9].png')):
        return False
    with package(folder, number).open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as nro:
        return nro.find(b'NG2 NX calibration format=2 source={} build=' + match[1].encode() + b' ') >= 0


def verified(folder, number):
    # A partial log or an interrupted replay must never evict a working build.
    image = package(folder, number)
    if not regular(image):
        return False
    with image.open('rb') as stream:
        header = stream.read(32)
        if len(header) != 32 or header[16:20] != b'NRO0':
            return False
        end = struct.unpack_from('<I', header, 24)[0]
        stream.seek(end)
        assets = stream.read(40)
        if len(assets) != 40 or assets[:4] != b'ASET':
            return False
        offset, size = struct.unpack_from('<QQ', assets, 24)
        if size != 0x4000 or end + offset + size > image.stat().st_size:
            return False
        stream.seek(end + offset + 0x3060)
        if stream.read(16).split(b'\0')[0] != f'0.1.{number}'.encode():
            return False

    def passed(run):
        report = folder / (run + '.verified')
        if not regular(report):
            return False
        lines = report.read_text().splitlines()
        return bool(lines and re.fullmatch(
            rf'.*/work{number}/{run}: all [1-9]\d* seed pipelines ready, no additional keys', lines[-1]))

    return tower_verified(folder, number) or (
        passed(f'verify{number}') and passed(f'cg{number}') and
        any(passed(f'v{number}-{mission}') for mission in ('01', '09')))


def mesa_files(parent):
    cache = parent / 'mesa_shader_cache_db'
    if not directory(parent) or not directory(cache):
        return
    for part in cache.iterdir():
        if part.name in ('marker', 'index') and regular(part):
            yield part
        if re.fullmatch(r'part\d+', part.name) and directory(part):
            for name in ('mesa_cache.db', 'mesa_cache.idx'):
                if regular(part / name):
                    yield part / name


def duplicate_shaders(folder):
    # Some experiments use edited GLSL. Keep any source or binary that
    # differs from the active build, even in a staging directory.
    live = folder.parent / 'shaders' / 'nx'
    if not directory(live.parent) or not directory(live):
        return
    for name in ('stage', 'survey', 'single-stage'):
        staged = folder / name / 'nx'
        if not directory(staged.parent) or not directory(staged):
            continue
        for copy in staged.iterdir():
            if not re.fullmatch(r'\w+_(?:vs|ps)(?:\.alpha)?\.(?:blob|dksh|glsl|spv|hlsl)', copy.name):
                continue
            master = live / copy.name
            if regular(copy) and regular(master) and filecmp.cmp(copy, master, shallow=False):
                yield copy


def lab_binary(folder):
    # These ARM64 Linux replays link a separate copy of the guest. Keep
    # their launchers, symbol maps and input captures for later analysis.
    for kind in ('lab', 'arena'):
        image, script = folder / f'ng2_{kind}', folder / f'{kind}-game.sh'
        if not directory(folder) or not regular(image) or not regular(script):
            continue
        if f'out/nx/{folder.name}/{image.name}"' not in script.read_text(errors='replace'):
            continue
        with image.open('rb') as stream:
            header = stream.read(20)
        if header[:7] == b'\x7fELF\x02\x01\x01' and header[16:] == b'\x03\0\xb7\0':
            yield image


def disposable(folder, number):
    # Keep analysis, captures under home/, telemetry tables, save data and DLC.
    runs = re.compile(rf'(?:verify{number}|cg{number}|v{number}-(?:01|09))(?:-[\w-]+)?')
    for run in folder.iterdir():
        if not runs.fullmatch(run.name) or not directory(run):
            continue
        if not regular(run / 'ng2.log') and not regular(run / 'result'):
            continue
        for item in run.iterdir():
            if regular(item) and (item.suffix == '.png' or item.name in ('console.log', 'ng2.log', 'validation.csv', 'mesh_streams.csv')):
                yield item
        if directory(run / 'xdg'):
            yield from mesa_files(run / 'xdg' / 'cache')
    yield from mesa_files(folder / 'eval-cache')
    for name in ('focus', 'depth'):
        if directory(folder / name):
            yield from mesa_files(folder / name / 'cache')
    yield from duplicate_shaders(folder)
    yield from lab_binary(folder)
    # Remove the package last so an interrupted sweep can resume.
    yield package(folder, number)


def rotate(root, current, apply=False):
    if not directory(root) or not directory(root.parent) or not directory(root / 'switch'):
        raise ValueError('Missing Switch build directory')
    completed = []
    for folder in root.glob('work[0-9]*'):
        if re.fullmatch(r'work[1-9]\d*', folder.name) and directory(folder):
            number = int(folder.name[4:])
            if number <= current and verified(folder, number):
                completed.append(number)
    completed.sort(reverse=True)
    live = root / 'switch' / 'ng2-startup.nro'
    if (not completed or completed[0] != current or not regular(live) or
            not filecmp.cmp(live, package(root / f'work{current}', current), shallow=False)):
        raise ValueError('Current package or its verification is incomplete')
    total = 0
    preview_links = {}
    for old in completed[2:]:
        for item in disposable(root / f'work{old}', old):
            info = item.stat()
            links = info.st_nlink
            if not apply and links > 1:
                key = info.st_dev, info.st_ino
                links -= preview_links.get(key, 0)
                preview_links[key] = preview_links.get(key, 0) + 1
            if links == 1:
                total += info.st_blocks * 512
            if apply:
                item.unlink()
    return completed[:2], total


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--apply', action='store_true', help='remove superseded test outputs')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    version = (here / 'VERSION').read_text().strip()
    if not re.fullmatch(r'0\.1\.[1-9]\d*', version):
        parser.error('Unexpected version series')
    keep, size = rotate(here.parents[1] / 'out/nx', int(version.split('.')[-1]), args.apply)
    print(f'Keeping tests {keep}, {"removed" if args.apply else "would remove"} {size / 2**20:.2f} MiB')
