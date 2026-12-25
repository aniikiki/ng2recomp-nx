"""Share extracted Mission Mode / costume data across isolated Linux tests."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time

TITLE = Path('0000000000000000/544307D5')
DATA = TITLE / '00000002'
HEADERS = TITLE / 'Headers/00000002'
MARKERS = Path('dlc_installed')


def packages(disc):
    # Match IsGameDlc in src/dlc.cpp. Ignore saves, updates and unrelated titles.
    result = {}
    for directory, _, names in os.walk(disc / 'dlc', followlinks=True):
        for name in names:
            path = Path(directory) / name
            if not path.is_file():
                continue
            with path.open('rb') as handle:
                header = handle.read(0x364)
            if (header[:4] not in (b'LIVE', b'PIRS', b'CON ') or
                    header[0x344:0x348] != bytes.fromhex('00000002') or
                    header[0x360:0x364] != bytes.fromhex('544307D5')):
                continue
            if name in result:
                # The installer keys packages by basename. Let it handle ambiguous input.
                return {}
            s = path.stat()
            result[name] = [s.st_size, s.st_mtime_ns, s.st_ctime_ns]
    return result


def entry(cache, name):
    return cache / hashlib.sha256(os.fsencode(name)).hexdigest()


def inventory(folder):
    # Validate the individual files too. The SDK's ContentExists only checks
    # that the directory exists, which would miss a truncated extraction.
    result = {}
    for directory, _, names in os.walk(folder):
        for name in names:
            path = Path(directory) / name
            s = path.stat()
            result[str(path.relative_to(folder))] = [s.st_size, s.st_mtime_ns]
    return result


def valid(slot, stamp):
    try:
        info = json.loads((slot / 'manifest.json').read_text())
        return (info['source'] == stamp and info['files'] and
                inventory(slot / 'data') == info['files'] and
                (slot / 'marker').read_text() == info['marker'] and
                (slot / 'header').read_bytes().hex() == info['header'])
    except (OSError, ValueError, KeyError, TypeError):
        return False


def prepare(out, cache):
    user = out / 'userdata'
    if user.stat().st_dev != cache.stat().st_dev:
        print('DLC cache: separate filesystems, using the normal installer')
        return {}
    sources = packages(out / 'disc')
    missing = {}
    hits = 0
    for name, stamp in sources.items():
        if (user / DATA / name).exists():
            # A restart test may already have a private installation.
            continue
        slot = entry(cache, name)
        if not valid(slot, stamp):
            missing[name] = stamp
            continue
        # The SDK enumerates DT_DIR entries. Keep real per-test directories,
        # link only the read-only payload and copy the two tiny metadata files.
        shutil.copytree(slot / 'data', user / DATA / name, copy_function=os.link)
        for root, target, source in ((HEADERS, name + '.header', 'header'), (MARKERS, name, 'marker')):
            (user / root).mkdir(parents=True, exist_ok=True)
            shutil.copyfile(slot / source, user / root / target)
        hits += 1
    if missing:
        (out / 'dlc-pending.json').write_text(json.dumps(missing))
    print(f'DLC cache: {hits} reused, {len(missing)} to install')
    return missing


def publish(out, cache, pending):
    user = out / 'userdata'
    current = packages(out / 'disc')
    for name, stamp in pending.items():
        data = user / DATA / name
        header = user / HEADERS / (name + '.header')
        marker = user / MARKERS / name
        if current.get(name) != stamp or not marker.is_file() or not header.is_file():
            continue
        files = inventory(data)
        if not files or not marker.stat().st_size or not header.stat().st_size:
            continue
        slot = entry(cache, name)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            stage = Path(tmp) / 'package'
            shutil.copytree(data, stage / 'data', copy_function=os.link)
            for relative in files:
                (stage / 'data' / relative).chmod(0o444)
            shutil.copyfile(header, stage / 'header')
            shutil.copyfile(marker, stage / 'marker')
            info = dict(source=stamp, files=files, header=header.read_bytes().hex(),
                        marker=marker.read_text())
            (stage / 'manifest.json').write_text(json.dumps(info))
            # Runs that are already playing retain their own links to the old data.
            if slot.exists():
                shutil.rmtree(slot)
            stage.rename(slot)
        print(f'DLC cache: stored {name}')


def finish(out, cache, pid):
    pending = out / 'dlc-pending.json'
    # OnPostLaunchModule flushes this line after all installations. Never
    # publish a partial run, even if it left behind some directories.
    log = out / 'ng2.log'
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        if log.is_file() and b'NG2 NX: starting guest' in log.read_bytes():
            publish(out, cache, json.loads(pending.read_text()))
            pending.unlink()
            return
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.05)
    print('DLC cache: startup did not complete, skipped publication', file=sys.stderr)


if __name__ == '__main__':
    output, directory = map(Path, sys.argv[1:3])
    if len(sys.argv) == 3:
        prepare(output, directory)
    else:
        finish(output, directory, int(sys.argv[3]))
