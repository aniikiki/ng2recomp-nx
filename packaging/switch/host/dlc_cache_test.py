"""Run under Linux, using temporary fixtures without game or player data."""
import os
from pathlib import Path
from tempfile import TemporaryDirectory

from dlc_cache import DATA, HEADERS, MARKERS, entry, finish, packages, prepare, publish


def package(path, title=0x544307D5):
    path.parent.mkdir(parents=True, exist_ok=True)
    header = bytearray(0x364)
    header[:4] = b'LIVE'
    header[0x344:0x348] = (2).to_bytes(4, 'big')
    header[0x360:0x364] = title.to_bytes(4, 'big')
    path.write_bytes(header)


def new_run(name):
    out = root / name
    (out / 'userdata').mkdir(parents=True)
    (out / 'disc').symlink_to(disc)
    return out


def install(out, name, data):
    user = out / 'userdata'
    (user / DATA / name / 'subdir').mkdir(parents=True)
    (user / DATA / name / 'subdir/asset').write_bytes(data)
    (user / HEADERS).mkdir(parents=True, exist_ok=True)
    (user / HEADERS / (name + '.header')).write_bytes(b'header')
    (user / MARKERS).mkdir(exist_ok=True)
    (user / MARKERS / name).write_text('size time\n')


def asset(out, name='mission'):
    return out / 'userdata' / DATA / name / 'subdir/asset'


with TemporaryDirectory() as temp:
    root = Path(temp)
    disc, cache = root / 'disc', root / 'cache'
    cache.mkdir()
    assert not prepare(new_run('none'), cache)
    package(disc / 'dlc/another-game', title=1)
    package(disc / 'dlc/mission')
    costume = disc / 'dlc/544307D5/00000002/costume'
    package(costume)
    first = new_run('first')
    missing = prepare(first, cache)
    assert set(missing) == {'mission', 'costume'}
    aborted = new_run('aborted')
    prepare(aborted, cache)
    install(aborted, 'mission', b'partial')
    finish(aborted, cache, 2**31 - 1)
    assert not entry(cache, 'mission').exists()
    install(first, 'mission', b'test')
    install(first, 'costume', b'old')
    (first / 'userdata/switch.toml').write_text('private')
    (first / 'userdata/player-save').write_text('private')
    (first / 'ng2.log').write_text('NG2 NX: starting guest\n')
    finish(first, cache, os.getpid())
    assert not (first / 'dlc-pending.json').exists()

    second = new_run('second')
    assert not prepare(second, cache)
    assert asset(first).samefile(asset(second))
    assert not asset(second).stat().st_mode & 0o222
    for name in ('switch.toml', 'player-save'):
        assert not (second / 'userdata' / name).exists()
    for path in (MARKERS / 'mission', HEADERS / 'mission.header'):
        assert not (first / 'userdata' / path).samefile(second / 'userdata' / path)
    (second / 'userdata' / MARKERS / 'mission').unlink()
    assert (first / 'userdata' / MARKERS / 'mission').exists()

    # A replaced package must leave the live run on its original inode.
    costume.write_bytes(costume.read_bytes() + b'update')
    changed = new_run('changed')
    dirty = prepare(changed, cache)
    assert set(dirty) == {'costume'} and asset(changed).samefile(asset(first))
    install(changed, 'costume', b'new')
    publish(changed, cache, dirty)
    assert asset(first, 'costume').read_bytes() == b'old'
    costume.unlink()
    removed = new_run('removed')
    assert not prepare(removed, cache)
    assert not asset(removed, 'costume').exists()

    # Missing payload or broken metadata must not produce a warm hit.
    slot = entry(cache, 'mission')
    (slot / 'data/subdir/asset').unlink()
    failed = new_run('failed')
    dirty = prepare(failed, cache)
    assert set(dirty) == {'mission'}
    install(failed, 'mission', b'incomplete')
    (failed / 'userdata' / HEADERS / 'mission.header').unlink()
    publish(failed, cache, dirty)
    assert not (slot / 'data/subdir/asset').exists()
    repaired = new_run('repair')
    assert prepare(repaired, cache) == dirty
    install(repaired, 'mission', b'restored')
    publish(repaired, cache, dirty)
    assert not prepare(new_run('recovered'), cache)
    (slot / 'manifest.json').write_text('{')
    assert prepare(new_run('bad-json'), cache) == dirty

    # A source changed during extraction must not be published as current.
    package(disc / 'dlc/mission')
    (disc / 'dlc/mission').write_bytes((disc / 'dlc/mission').read_bytes() + b'changed')
    publish(repaired, cache, dirty)
    assert (slot / 'manifest.json').read_text() == '{'
    package(disc / 'dlc/nested/mission')
    assert not packages(disc)
print('DLC cache isolation, replacement, removal, invalidation and repair passed')
