#!/usr/bin/env python3
"""Checks ps2ctl on synthetic discs, programs and builds, without game data.

    python3 tests/workbench_test.py [path/to/ps2ctl]

Porting runs the real command in a temporary checkout (PS2CTL_ROOT) where a stand-in
for CMake produces stand-ins for the recompiler and the native runner, so these
tests cover what ps2ctl decides and not the translation or the compilers.
"""
import argparse
import contextlib
import gzip
import http.client
import json
import os
import re
import shutil
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CTL = ROOT / 'build/workbench/ps2ctl'
R5900_FLAGS = 0x20924001
SECTOR = 2048


def words(*values):
    return struct.pack(f'<{len(values)}I', *values)


def make_elf(segments, entry=0x100000):
    """segments: (address, data, memory size) triples."""
    headers = body = b''
    for address, data, size in segments:
        headers += words(1, 0x1000 + len(body), address, address, len(data), size, 7, 16)
        body += data + bytes(-len(data) % 16)
    start = b'\x7fELF\x01\x01\x01' + bytes(9) + struct.pack(
        '<HHIIIIIHHHHHH', 2, 8, 1, entry, 52, 0, R5900_FLAGS, 52, 32, len(segments), 40, 0, 0)
    return (start + headers).ljust(0x1000, b'\0') + body


def make_iso(files):
    """An ISO 9660 image of a flat or one-folder-deep {name: bytes} tree."""
    folders = sorted({name.split('/')[0] for name in files if '/' in name})
    place = {folder: 21 + i for i, folder in enumerate(folders)}
    at = 21 + len(folders)
    data = {}
    for name, content in files.items():
        data[name] = at
        at += max(1, -(-len(content) // SECTOR))

    def both(value):
        return struct.pack('<I', value) + struct.pack('>I', value)

    def record(name, sector, size, folder=False):
        size_of = 33 + len(name) + (len(name) + 1) % 2
        return (bytes([size_of, 0]) + both(sector) + both(size) + bytes(7) + bytes([2 if folder else 0, 0, 0]) +
                b'\x01\0\0\x01' + bytes([len(name)]) + name).ljust(size_of, b'\0')

    def directory(sector, parent, entries):
        return (record(b'\0', sector, SECTOR, True) + record(b'\1', parent, SECTOR, True) +
                b''.join(entries)).ljust(SECTOR, b'\0')

    def entries(prefix):
        return [record(name[len(prefix):].encode() + b';1', data[name], len(content))
                for name, content in sorted(files.items())
                if name.startswith(prefix) and '/' not in name[len(prefix):]]

    image = bytearray(at * SECTOR)
    volume = bytearray(SECTOR)
    volume[0:7] = b'\x01CD001\x01'
    volume[40:72] = b'SYNTHETIC'.ljust(32)
    volume[80:88] = both(at)
    volume[156:190] = record(b'\0', 20, SECTOR, True)
    image[16 * SECTOR:17 * SECTOR] = volume
    image[17 * SECTOR:17 * SECTOR + 7] = b'\xffCD001\x01'
    root = entries('') + [record(folder.encode(), place[folder], SECTOR, True) for folder in folders]
    image[20 * SECTOR:21 * SECTOR] = directory(20, 20, root)
    for folder in folders:
        image[place[folder] * SECTOR:(place[folder] + 1) * SECTOR] = directory(place[folder], 20, entries(folder + '/'))
    for name, content in files.items():
        image[data[name] * SECTOR:data[name] * SECTOR + len(content)] = content
    return bytes(image)


def make_raw(image):
    sync = b'\0' + b'\xff' * 10 + b'\0'
    return b''.join(sync + b'\0\2\0\1' + image[at:at + SECTOR] + bytes(288) for at in range(0, len(image), SECTOR))


def make_core(parts, entry=0x10000):
    # Metadata and payloads are invented; no game executable is embedded.
    image = b''.join(struct.pack('<H', len(name)) + name for name in (b'synthetic', b'fixture'))
    image += struct.pack('<iI', len(parts), entry)
    image += b''.join(words(address, len(data)) + data for address, data in parts)
    compressor = zlib.compressobj(wbits=-15)
    return struct.pack('<HI', 0, len(image)) + compressor.compress(image) + compressor.flush()


def make_afs(members):
    table = b'AFS\0' + words(len(members))
    at = SECTOR
    body = b''
    for member in members:
        table += words(at + len(body), len(member))
        body += member + bytes(-len(member) % SECTOR)
    return table.ljust(SECTOR, b'\0') + body


CNF = b'BOOT2 = cdrom0:\\BOOT.ELF;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n'
BOOT = make_elf([(0x100000, words(0x03E00008, 0) * 16, 128)])

# Stands in for cmake: "builds" a target by installing the tool stand-in below.
FAKE_CMAKE = r'''#!/usr/bin/env python3
import os, shutil, sys
args = sys.argv[1:]
with open(os.environ['PS2_TEST_CALLS'], 'a') as log: log.write('cmake\t' + '\t'.join(args) + '\n')
if '-P' in args: sys.exit(0)
if '-E' in args: os.execv(os.environ['PS2_TEST_CMAKE'], ['cmake'] + args)
if '-S' in args:
    build = args[args.index('-B') + 1]
    os.makedirs(build, exist_ok=True)
    values = {}
    cache = os.path.join(build, 'CMakeCache.txt')
    if os.path.exists(cache):
        values = dict(line.rstrip('\n').split(':BOOL=') for line in open(cache))
    values.update(arg[2:].split('=', 1) for arg in args if arg.startswith('-DPS2_') and arg.split('=')[1] in ('ON', 'OFF'))
    values['PS2_SDL3_ENABLED'] = os.environ.get('PS2_TEST_WINDOW', 'ON')
    open(cache, 'w').writelines(f'{key}:BOOL={value}\n' for key, value in values.items())
    open(os.path.join(build, 'build.ninja'), 'w').close()
elif args[0] == '--build':
    for target in args[args.index('--target') + 1:]:
        if target.startswith('-'): break
        shutil.copy(os.environ['PS2_TEST_TOOL'], os.path.join(args[1], target))
'''
# Stands in for eerecomp, vurecomp, mgs_stages, eetemplates and ps2run.
FAKE_TOOL = r'''#!/usr/bin/env python3
import os, sys
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
with open(os.environ['PS2_TEST_CALLS'], 'a') as log: log.write(name + '\t' + '\t'.join(args) + '\n')
if name == os.environ.get('PS2_TEST_CUT'): os.kill(os.getppid(), 9); sys.exit(1)
if name == 'mgs_stages':
    for file, text in (('load.txt', '1EF600'), ('b.bin', 'b'), ('a.bin', 'a')): open(os.path.join(args[1], file), 'w').write(text)
if name == 'eetemplates':  # like the real one, it expects its output folder
    open(os.path.join(args[1], 'T0.txt'), 'w').close()
if name == 'ps2run' and '--memcard' in args and os.environ.get('PS2_TEST_CARD'):
    text = b'Sony PS2 Memory Card Format ' + os.environ['PS2_TEST_CARD'].encode()
    open(args[args.index('--memcard') + 1], 'wb').write(text.ljust(16384 * 528, b' '))
if name == 'ps2run' and '--misses' in args:
    rounds = int(os.environ.get('PS2_TEST_ROUNDS', '0'))
    seen = sum(line.startswith('ps2run\t') for line in open(os.environ['PS2_TEST_CALLS']))
    if seen <= rounds:
        open(args[args.index('--misses') + 1], 'w').write('%x\nLONG_MODULE_NAME_%d.REL:%x\n' % (0x100000 + 8 * seen, seen, 16 * seen))
        print('[ee] halted: missing code at 0x%08X (ra 0x00000000)' % (0x100000 + 8 * seen), file=sys.stderr)
        sys.exit(1)
'''


class Case(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='ps2ctl-test-')
        self.addCleanup(temporary.cleanup)
        self.tmp = Path(temporary.name).resolve()

    def ctl(self, *args, check=True, env=None):
        result = subprocess.run([str(CTL), *map(str, args)], capture_output=True, text=True, timeout=60,
                                stdin=subprocess.DEVNULL, env=dict(os.environ, **(env or {})))
        if check:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def write(self, name, data):
        path = self.tmp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data if isinstance(data, bytes) else data.encode())
        return path


class CoreTests(Case):
    def test_gt3_and_gt4_containers(self):
        parts = [(0x10000, b'synthetic-first'), (0x12000, b'synthetic-second')]
        for name in ('CORE.GT3', 'CORE.GT4'):
            with self.subTest(name=name):
                out = self.tmp / 'synthetic.elf'
                shown = self.ctl('core', 'convert', self.write(name, make_core(parts)), out).stdout
                self.assertIn('0x00010000-0x0001000f', shown)
                self.assertIn('entry 0x00010000', shown)
                elf = out.read_bytes()
                self.assertEqual(elf[:7], b'\x7fELF\x01\x01\x01')
                self.assertEqual(struct.unpack_from('<I', elf, 24)[0], 0x10000)
                self.assertEqual(struct.unpack_from('<I', elf, 36)[0], R5900_FLAGS)
                self.assertEqual(struct.unpack_from('<H', elf, 44)[0], len(parts))
                for i, (address, data) in enumerate(parts):
                    header = struct.unpack_from('<8I', elf, 52 + i * 32)
                    self.assertEqual(header[0], 1)
                    self.assertEqual(header[2:6], (address, address, len(data), len(data)))
                    self.assertEqual(elf[header[1]:header[1] + header[4]], data)

    def test_dump(self):
        ram = self.write('ram.bin', bytes(0x100000) + b'code' * 64 + bytes(0x1000))
        self.ctl('core', 'dump', ram, '100000', '100100', '100010', self.tmp / 'out.elf')
        elf = (self.tmp / 'out.elf').read_bytes()
        self.assertEqual(struct.unpack_from('<I', elf, 24)[0], 0x100010)
        self.assertIn(b'code' * 64, elf)


class DiscTests(Case):
    FILES = {'SYSTEM.CNF': CNF, 'BOOT.ELF': BOOT, 'DATA/ONE.REL': b'SNR2one', 'DATA/TWO.BIN': b'two'}

    def test_images_and_archives(self):
        image = make_iso(self.FILES)
        raw = make_raw(image)
        sources = [self.write('plain.iso', image), self.write('raw.bin', raw), self.write('partial.bin', raw + b'x' * 99),
                   self.write('indented.cue', 'REM x\n  FILE "raw.bin" BINARY\n    TRACK 01 MODE1/2352\n')]
        with zipfile.ZipFile(self.tmp / 'raw.zip', 'w') as archive:
            archive.writestr('sub/game.bin', raw)
            archive.writestr('sub/small.bin', b'no')
            archive.writestr('readme.txt', b'x')
        sources.append(self.tmp / 'raw.zip')
        for source in sources:
            with self.subTest(source=source.name):
                self.ctl('disc', 'iso', source, self.tmp / 'out.iso')
                self.assertEqual((self.tmp / 'out.iso').read_bytes(), image)
        same = self.ctl('disc', 'iso', sources[0], sources[0], check=False)
        self.assertNotEqual(same.returncode, 0)
        self.assertEqual(sources[0].read_bytes(), image)

    def test_extract_patterns(self):
        image = self.write('disc.iso', make_iso(self.FILES))
        for pattern, expected in (('data/*', {'DATA/ONE.REL', 'DATA/TWO.BIN'}), ('*.[!be]*', {'SYSTEM.CNF', 'DATA/ONE.REL'}),
                                  ('[A-C]OOT.ELF', {'BOOT.ELF'}), ('????.elf', {'BOOT.ELF'})):
            with self.subTest(pattern=pattern):
                out = self.tmp / 'out'
                shutil.rmtree(out, ignore_errors=True)
                self.ctl('disc', 'extract', image, out, pattern)
                self.assertEqual({str(p.relative_to(out)) for p in out.rglob('*') if p.is_file()}, expected)

    def test_modules_in_files_of_any_size(self):
        archive = make_afs([bytes(65 << 20), b'SNR2 late module'])
        image = self.write('disc.iso', make_iso({'SYSTEM.CNF': CNF, 'BIG.AFS': archive, 'ONE.REL': b'SNR2 module'}))
        self.ctl('disc', 'modules', image, self.tmp / 'modules')
        found = {path.read_bytes() for path in (self.tmp / 'modules').iterdir()}
        self.assertEqual(found, {b'SNR2 late module', b'SNR2 module'})


class WindowTests(Case):
    def test_pointer_ranges_keep_their_start(self):
        ram = bytearray(32 << 20)
        code = words(0x27BDFFF0, 0x03E00008, 0, 0)
        for at in range(0x100000, 0x104000, 16):
            ram[at:at + 16] = code
        struct.pack_into('<4I', ram, 0x700000, 0x100010, 0x102130, 0x102140, 0x103000)
        self.write('ram.bin', bytes(ram))
        elf = self.write('boot.elf', make_elf([(0x100000, bytes(ram[0x100000:0x104000]), 0x4000)]))
        windows = self.write('windows.txt', '700000 4000\n')
        ranges = self.write('seed_pointers', 'just one-wrong line here\n102138 100\n')
        misses = self.write('misses.txt', '')
        self.ctl('windows', 'pointers', elf, self.tmp / 'ram.bin', misses, windows, ranges)
        self.assertEqual(misses.read_text().split(), ['102140'])


class PnachTests(Case):
    def test_sections_are_reported(self):
        elf = self.write('boot.elf', BOOT)
        patch = self.write('game.pnach', 'patch=1,EE,00100000,word,24020005\n[Wide]\ngsaspectratio=16:9\n'
                           'patch=1,EE,00100004,word,24020006\n[Other]\npatch=1,EE,00100008,word,24020007\n')
        shown = self.ctl('pnach', 'apply', elf, self.tmp / 'out.elf', self.tmp / 'list.txt', '--section', 'Wide', patch).stdout
        self.assertIn('Applied [Wide]', shown)
        self.assertIn('Left out [Other]', shown)
        self.assertIn('16:9', shown)
        data = (self.tmp / 'out.elf').read_bytes()
        self.assertIn(words(0x24020005, 0x24020006, 0x03E00008), data)

    def test_sections_from_several_files(self):
        elf = self.write('boot.elf', BOOT)
        one = self.write('one.pnach', '[Wide]\npatch=1,EE,00100004,word,24020006\npatch=1,EE,00100004,word,24020007\n')
        two = self.write('two.pnach', 'patch=1,EE,00100000,word,24020005\n[Fast]\npatch=1,EE,00100008,word,24020008\n'
                         '[Other]\npatch=1,EE,00100006,short,1\n')
        apply = lambda *names, check=True: self.ctl('pnach', 'apply', elf, self.tmp / 'out.elf', self.tmp / 'list.txt',
                                                    *(word for name in names for word in ('--section', name)), one, two, check=check)
        apply('Wide', 'Fast')
        self.assertIn(words(0x24020005, 0x24020007, 0x24020008), (self.tmp / 'out.elf').read_bytes())
        clash = apply('Wide', 'Other', check=False)
        self.assertNotEqual(clash.returncode, 0)
        self.assertIn('[Wide] and [Other]', clash.stderr)


@unittest.skipIf(os.name == 'nt', 'the stand-in tools are scripts')
class PortTests(Case):
    def setUp(self):
        super().setUp()
        self.root = self.tmp / 'root'
        self.root.mkdir()
        tools = self.tmp / 'bin'
        self.write('bin/cmake', FAKE_CMAKE)
        self.write('bin/ninja', '#!/bin/sh\n')
        tool = self.write('tool', FAKE_TOOL)
        for path in (*tools.iterdir(), tool):
            path.chmod(path.stat().st_mode | stat.S_IXUSR)
        real_cmake = shutil.which('cmake')
        assert real_cmake
        self.calls_file = self.write('calls', '')
        self.env = {'PS2CTL_ROOT': str(self.root), 'PATH': f'{tools}{os.pathsep}{os.environ["PATH"]}',
                    'PS2_TEST_CALLS': str(self.calls_file), 'PS2_TEST_TOOL': str(tool), 'PS2_TEST_CMAKE': real_cmake,
                    'PS2_NATIVE_GS_BACKEND': '', 'PS2_WEB_GS_BACKEND': '', 'PS2_NATIVE_SDL3_DIR': '', 'PS2_WEB_SDL3_DIR': '',
                    'EMSDK': ''}
        self.game = self.root / 'games/mygame'

    def port(self, source, *args, check=True, **env):
        """Ports with software rendering, which needs no package; gives the output and the tools' command lines."""
        self.calls_file.write_text('')
        args = args or ('--no-explore',)
        result = self.ctl('port', 'mygame', source, '--native-only', '--gs-backend', 'software', *args,
                          check=check, env=self.env | env)
        return result, [line.split('\t') for line in self.calls_file.read_text().splitlines()]

    def translated(self, calls):
        return [Path(call[1]).name for call in calls if call[0] == 'eerecomp']

    def disc(self, name='disc.iso', **files):
        return self.write(name, make_iso({'SYSTEM.CNF': CNF, 'BOOT.ELF': BOOT} |
                                         {key.replace('_', '.'): value for key, value in files.items()}))

    def test_boot_program(self):
        source = self.disc(OTHER_DAT=b'x')
        result, calls = self.port(source)
        self.assertEqual(self.translated(calls), ['BOOT.ELF'])
        self.assertEqual((self.game / 'boot.txt').read_text(), 'cdrom0:\\BOOT.ELF;1\n')
        crc = 0
        for value, in struct.iter_unpack('<I', BOOT):
            crc ^= value
        self.assertIn(f'_{crc:08X}.pnach', result.stdout)

    def test_core_selection(self):
        core = make_core([(0x10000, b'first')])
        for name in ('CORE_GT3', 'CORE_GT4'):
            with self.subTest(name=name):
                source = self.disc(name + '.iso', **{name: core}, **{f'F{i}_DAT': b'x' for i in range(20)})
                result, calls = self.port(source)
                self.assertEqual(self.translated(calls), ['core.elf'])
                self.assertIn('translating games/mygame/core.elf', result.stdout)

    def test_existing_core_wins(self):
        source = self.disc(CORE_GT3=make_core([(0x10000, b'first')]))
        own = make_elf([(0x100000, b'dumped by hand', 14)])
        self.port(source)
        (self.game / 'core.elf').write_bytes(own)
        _, calls = self.port(source)
        self.assertEqual(self.translated(calls), ['core.elf'])
        self.assertEqual((self.game / 'core.elf').read_bytes(), own)

    def test_core_dumped_before_the_first_port(self):
        self.write('root/games/mygame/core.elf', make_elf([(0x100000, b'dumped by hand', 14)]))
        _, calls = self.port(self.disc())
        self.assertEqual(self.translated(calls), ['core.elf'])

    def test_disc_image_is_linked_and_never_written(self):
        source = self.disc()
        before = source.read_bytes()
        self.port(source)
        iso = self.game / 'disc.iso'
        self.assertTrue(iso.is_symlink())
        self.assertEqual(iso.resolve(), source)
        # A raw image at another path replaces the link, not the file behind it.
        raw = self.write('other.bin', make_raw(make_iso({'SYSTEM.CNF': CNF, 'BOOT.ELF': BOOT, 'NEW.DAT': b'x'})))
        self.port(raw)
        self.assertFalse(iso.is_symlink())
        self.assertNotEqual(iso.read_bytes(), before)
        self.assertEqual(source.read_bytes(), before)
        # The game's own copy can be named as the source.
        copy = iso.read_bytes()
        self.port(iso)
        self.assertEqual(iso.read_bytes(), copy)

    def test_changed_image_is_read_again(self):
        source = self.disc()
        self.port(source)
        other = make_elf([(0x100000, b'another program', 15)])
        source.write_bytes(make_iso({'SYSTEM.CNF': CNF, 'BOOT.ELF': other}))
        os.utime(source, (1, 1))
        self.port(source)
        self.assertEqual((self.game / 'disc/BOOT.ELF').read_bytes(), other)
        self.assertTrue((self.game / 'disc.iso').is_symlink())

    def test_game_made_by_the_old_scripts(self):
        # They linked the image, extracted these two files and kept no receipts.
        source = self.disc()
        before = source.read_bytes()
        self.write('root/games/mygame/disc/SYSTEM.CNF', CNF)
        self.write('root/games/mygame/disc/BOOT.ELF', b'stale')
        self.write('root/games/mygame/entries.txt', '100008\n')
        (self.game / 'disc.iso').symlink_to(source)
        self.port(source)
        self.assertEqual(source.read_bytes(), before)
        self.assertEqual((self.game / 'disc/BOOT.ELF').read_bytes(), BOOT)
        self.assertEqual((self.game / 'entries.txt').read_text(), '100008\n')
        self.ctl('delete', 'mygame', '--yes', env=self.env)
        self.assertFalse(self.game.exists())
        self.assertEqual(source.read_bytes(), before)

    def test_templates(self):
        self.port(self.disc())
        self.write('root/games/mygame/templates/OLD.txt', 'stale')
        self.calls_file.write_text('')
        result = self.ctl('templates', 'build', 'mygame', check=False, env=self.env)
        if 'requires zlib' in result.stderr:
            self.skipTest('built without zlib')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = [line.split('\t') for line in self.calls_file.read_text().splitlines()]
        line = next(call for call in calls if call[0] == 'eetemplates')
        self.assertEqual((line[1], [Path(image).name for image in line[3:]]), ('1EF600', ['a.bin', 'b.bin']))
        self.assertEqual([path.name for path in (self.game / 'templates').iterdir()], ['T0.txt'])
        _, calls = self.port(self.tmp / 'disc.iso')
        self.assertIn('--templates', next(call for call in calls if call[0] == 'eerecomp'))

    def test_secondary_executables(self):
        boot = make_elf([(0x100000, b'loads SECOND.ELF from the disc', 32)])
        source = self.write('disc.iso', make_iso({'SYSTEM.CNF': CNF, 'BOOT.ELF': boot, 'SECOND.ELF': BOOT, 'UNUSED.ELF': BOOT}))
        _, calls = self.port(source)
        line = next(call for call in calls if call[0] == 'eerecomp')
        programs = [Path(line[i + 1]).name for i, arg in enumerate(line) if arg == '--program']
        self.assertEqual(programs, ['SECOND.ELF'])

    def test_exploring(self):
        result, calls = self.port(self.disc(), '--rounds', '5', '--frames', '700', '--press', '10:start', PS2_TEST_ROUNDS='2')
        runs = [call for call in calls if call[0] == 'ps2run']
        self.assertEqual(len(runs), 3)
        self.assertEqual(runs[0][runs[0].index('--frames') + 1], '700')
        self.assertEqual(runs[0][runs[0].index('--press') + 1], '10:start')
        self.assertEqual((self.game / 'entries.txt').read_text().split(),
                         ['100008', 'LONG_MODULE_NAME_1.REL:10', '100010', 'LONG_MODULE_NAME_2.REL:20'])
        self.assertIn('missing code at 0x00100008', result.stdout)
        self.assertIn('ran to the end', result.stdout)
        self.assertTrue((self.game / 'explore.log').exists())
        self.assertEqual(self.translated(calls), ['BOOT.ELF'] * 3)

    def play(self, check=True):
        self.calls_file.write_text('')
        result = self.ctl('run', 'mygame', check=check, env=self.env)
        return result, [line.split('\t') for line in self.calls_file.read_text().splitlines()]

    def test_clean_build(self):
        source = self.disc()
        self.port(source)
        name = 'native-mygame-llvm' if os.name == 'nt' else 'native-mygame'
        build = self.root / 'build' / name
        stale, other, code = build / 'stale.o', self.root / 'build/native-other/kept.o', self.root / 'generated/mygame/kept.cpp'
        def rebuild(*args, check=True, **env):
            for path in (stale, other, code):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('')
            self.calls_file.write_text('')
            result = self.ctl('build', 'mygame', '--native', *args, check=check, env=self.env | env)
            self.assertTrue(other.exists() and code.exists() and (self.game / 'disc.iso').exists())
            return result, [line.split('\t') for line in self.calls_file.read_text().splitlines()]
        rebuild()
        self.assertTrue(stale.exists())
        _, calls = rebuild('--clean')
        self.assertFalse(stale.exists())
        self.assertTrue((build / 'ps2run').exists())
        # It draws the way the build before it did, and is not translated again.
        self.assertIn('-DPS2_SDL_GPU=OFF', self.configured(calls))
        self.assertIn('-DPS2_NATIVE_WGPU=OFF', self.configured(calls))
        self.assertEqual(self.translated(calls), [])
        # Nothing goes when there is no way to build it again.
        rebuild('--clean', '--gs-backend', 'sdl', check=False, PS2_NATIVE_SDL3_DIR=str(self.tmp / 'none'))
        self.assertTrue(stale.exists())
        (self.game / 'import-pending').write_text('disc\n')
        self.assertEqual(rebuild('--clean', check=False)[0].returncode, 2)
        self.assertTrue(stale.exists())
        # An import that only has to be completed is, once.
        (self.game / 'import-pending').write_text('translation\n')
        _, calls = rebuild('--clean')
        self.assertFalse(stale.exists())
        self.assertEqual(self.translated(calls), ['BOOT.ELF'])
        self.assertIn('-DPS2_SDL_GPU=OFF', self.configured(calls))

    def test_improve(self):
        self.port(self.disc())
        def improve(check=True):
            self.calls_file.write_text('')
            result = self.ctl('improve', 'mygame', check=check, env=self.env)
            return result, [line.split('\t') for line in self.calls_file.read_text().splitlines()]
        with open(self.game / 'entries.txt', 'a') as entries:
            entries.write('00100008\nMODULE.REL:0010\n')
        result, calls = improve()
        self.assertEqual(self.translated(calls), ['BOOT.ELF'])
        self.assertFalse([call for call in calls if call[0] == 'ps2run'])
        self.assertIn('Translated 2 new code locations.', result.stdout)
        # The renderer stays.
        self.assertIn('-DPS2_SDL_GPU=OFF', self.configured(calls))
        with open(self.game / 'entries.txt', 'a') as entries:
            entries.write('100008\nMODULE.REL:10\n')
        self.assertIn('no new code', improve()[0].stdout)
        # Translated before entry points were written down
        (self.root / 'generated/mygame/entries.txt').unlink()
        self.assertIn('all the code found so far', improve()[0].stdout)
        # Nothing changes without the patches the game was made with.
        (self.game / 'patches.txt').write_text('')
        result, calls = improve(check=False)
        self.assertEqual((result.returncode, calls), (2, []))
        self.assertEqual(self.ctl('improve', '../games/mygame', check=False, env=self.env).returncode, 2)

    def test_patches_from_several_files(self):
        self.port(self.disc())
        one = self.write('one.pnach', b'patch=1,EE,00100000,word,00000001 // first\r\n[A]\r\npatch=1,EE,00100004,word,00000002\r\n')
        two = self.write('two.pnach', b'patch=1,EE,00100008,word,00000003\n[B]\npatch=1,EE,0010000C,word,00000004\n[C]\npatch=1,EE,0010000C,word,5\n')
        patches = lambda *args: self.ctl('patches', 'mygame', *args, env=self.env)
        patches('apply', one, two, '--section', 'A', '--section', 'B')
        self.assertEqual((self.game / 'patch-selection.txt').read_text(), '\nA\nB\n')
        listed = (self.game / 'patches.txt').read_text()
        self.assertEqual(len(listed.splitlines()), 4)
        # The copy that is kept gives the same, without either file.
        one.unlink()
        two.unlink()
        shown = patches('list').stdout
        self.assertIn('2 ungrouped', shown)
        self.assertEqual(re.findall(r'\[(.)\]', shown), ['A', 'B', 'C'])
        self.ctl('improve', 'mygame', env=self.env)
        self.assertEqual(sorted((self.game / 'patches.txt').read_text().splitlines()), sorted(listed.splitlines()))

    def test_space(self):
        self.port(self.disc())
        space = lambda *args, check=True: self.ctl('space', *args, check=check, env=self.env)
        build = next(self.root.glob('build/native-mygame*'))
        self.assertIn('mygame', space().stdout)
        self.assertIn('no leftovers', space('--remove-leftovers', '--yes').stdout)
        self.assertEqual(space('other', '--remove-builds', check=False).returncode, 1)
        self.assertEqual(space('--remove-everything', check=False).returncode, 2)
        old = self.root / 'build' / 'native-oldname'
        old.mkdir()
        (old / 'CMakeCache.txt').write_text('x')
        self.assertIn('build/native-oldname', space().stdout)
        self.assertIn('--yes', space('--remove-leftovers').stdout)
        self.assertTrue(old.exists())
        space('--remove-leftovers', '--yes')
        self.assertFalse(old.exists())
        space('mygame', '--remove-builds')
        self.assertFalse(build.exists())
        self.assertTrue(self.game.exists() and (self.root / 'generated' / 'mygame').exists())

    @unittest.skipUnless(shutil.which('7z') or shutil.which('zip'), 'needs an archiver')
    def test_backup_and_restore(self):
        self.port(self.disc())
        restore = lambda *args, check=True: self.ctl('restore', *args, check=check, env=self.env)
        self.assertIn('No backups yet', restore().stdout)
        card, code = self.game / 'mygame.ps2', self.root / 'generated' / 'mygame'
        card.write_text('then')
        self.ctl('backup', 'mygame', env=self.env)
        archive = next((self.root / 'backups').glob('*.zip'))
        self.assertIn(archive.name, restore().stdout)
        files = lambda: sorted(p.relative_to(self.root).as_posix() for top in (self.game, code) for p in top.rglob('*'))
        before = files()
        card.write_text('now')
        (self.game / 'extra.txt').write_text('x')
        # Not over a game that is there, unless told to.
        self.assertIn('--replace', restore(archive.name, check=False).stderr)
        self.assertEqual(card.read_text(), 'now')
        restore(archive.name, '--replace')
        self.assertEqual((card.read_text(), files()), ('then', before))
        self.assertFalse(list(self.root.glob('build/native-mygame*')))
        self.ctl('delete', 'mygame', '--yes', env=self.env)
        # Any name will do for a file from elsewhere.
        other = self.tmp / 'other.zip'
        shutil.copy(archive, other)
        restore(other)
        self.assertEqual((card.read_text(), files()), ('then', before))
        for names in (['readme.txt'], ['games/a/boot.txt', 'games/b/boot.txt'], ['games/a/disc.iso'], ['games/a.b/boot.txt']):
            with self.subTest(names=names):
                with zipfile.ZipFile(other, 'w') as wrong:
                    for name in names:
                        wrong.writestr(name, 'x')
                self.assertIn('restore failed', restore(other, '--replace', check=False).stderr)
        # A restore that was cut short while the games changed places
        work = self.root / 'backups' / '.restoring'
        self.assertFalse(work.exists())
        for folder in ('games', 'generated'):
            (work / 'previous' / folder).mkdir(parents=True)
            (self.root / folder / 'mygame').rename(work / 'previous' / folder / 'mygame')
        code.mkdir()
        (code / 'half.cpp').write_text('x')
        restore(other, check=False)
        self.assertEqual((card.read_text(), files(), work.exists()), ('then', before, False))

    def test_saves(self):
        self.port(self.disc())
        run = lambda card: self.ctl('run', 'mygame', env=self.env | {'PS2_TEST_CARD': card})
        saves = lambda *args, check=True: self.ctl('saves', 'mygame', *args, check=check, env=self.env)
        card = self.game / 'mygame.ps2'
        self.assertIn('No card yet', saves().stdout)
        self.assertEqual(run('one').stdout.count('Kept a copy'), 1)
        self.assertNotIn('Kept a copy', run('one').stdout)
        run('two')
        copies = [line.split()[0] for line in saves('list').stdout.splitlines()[1:]]
        self.assertEqual(len(copies), 2)
        saves('restore', copies[1])
        self.assertIn(b'one', card.read_bytes()[:40])
        exported = self.tmp / 'mine.ps2'
        saves('export', exported)
        self.assertEqual(saves('export', exported, check=False).returncode, 1)
        run('three')
        saves('import', exported)
        self.assertEqual(card.read_bytes(), exported.read_bytes())
        exported.write_text('no card')
        self.assertEqual(saves('import', exported, check=False).returncode, 1)
        self.assertEqual(saves('restore', 'nothing', check=False).returncode, 1)
        self.assertIn(b'one', card.read_bytes()[:40])

    def test_cut_short_while_translating(self):
        source = self.disc()
        # The first build decides how later ones draw.
        self.port(source)
        for patched in (False, True):
            with self.subTest(patched=patched):
                patch = ['--pnach', self.write('some.pnach', b'patch=1,EE,00100000,word,00000001\n')] if patched else []
                result, _ = self.port(source, '--no-explore', *patch, check=False, PS2_TEST_CUT='eerecomp')
                self.assertNotEqual(result.returncode, 0)
                # Playing completes it, once.
                result, calls = self.play()
                self.assertIn('did not finish', result.stdout)
                self.assertEqual(len(self.translated(calls)), 1)
                self.assertEqual(calls[-1][0], 'ps2run')
                self.assertEqual('patched' in calls[-1][1], patched)
                self.assertIn('-DPS2_SDL_GPU=OFF', self.configured(calls))
                self.assertEqual(self.translated(self.play()[1]), [])

    def test_cut_short_while_reading_the_disc(self):
        source = self.disc()
        self.port(source)
        # As if another disc had taken its place, with its files half extracted.
        other = make_elf([(0x100000, b'another program', 15)])
        another = self.write('another.iso', make_iso({'SYSTEM.CNF': CNF, 'BOOT.ELF': other}))
        (self.game / 'disc.iso').unlink()
        (self.game / 'disc.iso').symlink_to(another)
        (self.game / 'disc-source.txt').write_text('')
        (self.game / 'disc/BOOT.ELF').write_bytes(other[:20])
        (self.game / 'import-pending').write_text('disc\n')
        result, calls = self.play(check=False)
        self.assertEqual(result.returncode, 2)
        self.assertIn('Import its disc image again', result.stderr)
        self.assertEqual(calls, [])
        self.port(source)
        self.assertEqual((self.game / 'disc.iso').resolve(), source)
        self.assertEqual((self.game / 'disc/BOOT.ELF').read_bytes(), BOOT)
        self.assertFalse((self.game / 'import-pending').exists())
        self.play()

    def configured(self, calls):
        return next(call for call in calls if call[0] == 'cmake' and '-S' in call and 'native-mygame' in '\t'.join(call))

    def test_native_options_last_until_the_next_port(self):
        source = self.disc()
        _, calls = self.port(source, '--no-explore', '--quick')
        line = self.configured(calls)
        self.assertIn('-DPS2_GAME_FLAGS=-O1', line)
        self.assertIn('-DPS2_SDL_GPU=OFF', line)
        self.assertIn('-DPS2_NATIVE_WGPU=OFF', line)
        # Dawn and wgpu-native define the same symbols, so a kept Dawn would not link.
        self.assertIn('-USDL3_DIR', line)
        self.assertIn('-UDawn_DIR', line)
        self.calls_file.write_text('')
        self.ctl('build', 'mygame', '--native', env=self.env)
        line = self.configured([call.split('\t') for call in self.calls_file.read_text().splitlines()])
        self.assertIn('-DPS2_GAME_FLAGS=', line)
        self.assertIn('-DPS2_NATIVE_WGPU=OFF', line)
        self.assertIn('-DPS2_SDL_GPU=OFF', line)

    def test_run_keeps_the_ported_build(self):
        self.port(self.disc(), '--no-explore', '--quick')
        self.calls_file.write_text('')
        self.ctl('run', 'mygame', env=self.env)
        calls = [call.split('\t') for call in self.calls_file.read_text().splitlines()]
        self.assertEqual(calls[-1][0], 'ps2run')
        self.assertFalse([call for call in calls if '-S' in call])
        # A recorded program forces a rebuild, with the options of the last port.
        self.write('root/games/mygame/vu1/' + 'A' * 16 + '_0000.bin', bytes(16384))
        self.calls_file.write_text('')
        self.ctl('run', 'mygame', env=self.env)
        line = self.configured([call.split('\t') for call in self.calls_file.read_text().splitlines()])
        self.assertFalse([arg for arg in line if arg.startswith('-DPS2_GAME_FLAGS')])
        self.assertIn('-DPS2_SDL_GPU=OFF', line)

    def test_invalid_backends(self):
        source = self.disc()
        result = self.ctl('port', 'mygame', source, '--gs-backend', 'metal', check=False, env=self.env)
        self.assertEqual(result.returncode, 2)
        self.assertIn('metal', result.stderr)
        result = self.ctl('port', 'mygame', source, check=False, env=self.env | {'PS2_WEB_GS_BACKEND': 'software'})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('PS2_WEB_GS_BACKEND', result.stderr)
        self.assertFalse(self.game.exists())

    def test_pnach_goes_by_the_boot_program(self):
        source = self.disc(CORE_GT3=make_core([(0x10000, words(0) * 4)]))
        crc = 0
        for value, in struct.iter_unpack('<I', BOOT):
            crc ^= value
        good = self.write(f'SYNT-00001_{crc:08X}.pnach', 'patch=1,EE,00010000,word,24020005\n')
        self.port(source, '--no-explore', '--pnach', good)
        self.assertIn(words(0x24020005), (self.game / 'patched/core.elf').read_bytes())
        bad = self.write('SYNT-00001_12345678.pnach', 'patch=1,EE,00010000,word,24020005\n')
        result, _ = self.port(source, '--no-explore', '--pnach', bad, check=False)
        self.assertIn('CRC', result.stderr)


@unittest.skipUnless(shutil.which('git') and os.name != 'nt', 'needs git and shell scripts')
class UpdateTests(Case):
    """A copy of ps2ctl updates a small repository, with a stand-in for CMake that writes the version it builds."""
    def setUp(self):
        super().setUp()
        self.online, self.root, self.build = self.tmp / 'online', self.tmp / 'root', self.tmp / 'root/build/workbench'
        self.git(self.tmp, 'init', '-q', '-b', 'main', 'online')
        self.release('one')
        self.git(self.tmp, 'clone', '-q', 'online', 'root')
        self.build.mkdir(parents=True)
        shutil.copy(CTL, self.build / 'ps2ctl')
        self.write('root/build/workbench/ps2launcher', 'launcher one')
        self.write('root/build/workbench/CMakeCache.txt', '')
        self.write('bin/cmake', '#!/bin/sh\ncd "$2" || exit 1\n[ -e fail ] && { echo half > ps2ctl; exit 1; }\n'
                                'for name in $4 $5; do echo "$name $(cat ../../version)" > $name; done\n').chmod(0o755)
        self.env = {'PS2CTL_ROOT': str(self.root), 'PATH': f'{self.tmp / "bin"}{os.pathsep}{os.environ["PATH"]}'}

    def git(self, folder, *args):
        config = ('-c', 'user.name=Test', '-c', 'user.email=test@example.com', '-c', 'commit.gpgsign=false')
        return subprocess.run(['git', *config, *args], cwd=folder, check=True, capture_output=True, text=True).stdout.strip()

    def release(self, version, *args):
        (self.online / 'version').write_text(version)
        (self.online / '.gitignore').write_text('/build/\n')
        self.git(self.online, 'add', '-A')
        self.git(self.online, 'commit', '-q', '-m', 'Version ' + version, *args)

    def update(self, *args):
        result = subprocess.run([str(self.build / 'ps2ctl'), 'update', *args], capture_output=True, text=True, timeout=60,
                                stdin=subprocess.DEVNULL, env=dict(os.environ, **self.env))
        return result.returncode, result.stdout + result.stderr

    def built(self):
        return (self.build / 'ps2launcher').read_text().strip()

    def test_update(self):
        status, text = self.update('--check')
        self.assertEqual((status, text.split()[:2]), (0, ['Current', 'version']))
        self.release('two')
        self.release('three')
        self.assertEqual(self.update('--check'), (0, 'Update: 2 changes\nVersion three\nVersion two\n'))
        self.assertEqual(self.built(), 'launcher one')
        status, text = self.update()
        self.assertEqual(status, 0, text)
        self.assertEqual(self.built(), 'ps2launcher three')
        self.assertEqual((self.build / 'ps2ctl').read_text().strip(), 'ps2ctl three')
        self.assertFalse((self.build / 'update-pending.txt').exists())
        self.assertFalse(list(self.build.glob('update-git-*')))

    def test_failed_build(self):
        self.release('two')
        (self.build / 'fail').write_text('')
        status, text = self.update()
        self.assertEqual(status, 1)
        self.assertIn('stay as they were', text)
        self.assertEqual(self.built(), 'launcher one')
        # The source is new by now, but the programs are not.
        self.assertEqual(self.update('--check'), (0, 'Update: the last one was not finished\n'))
        (self.build / 'fail').unlink()
        self.assertEqual(self.update()[0], 0)
        self.assertEqual(self.built(), 'ps2launcher two')

    def test_own_changes_stay(self):
        self.release('two')
        (self.root / 'version').write_text('mine')
        status, text = self.update()
        self.assertEqual((status, 'version' in text), (1, True))
        self.assertEqual((self.root / 'version').read_text(), 'mine')
        self.git(self.root, 'commit', '-aqm', 'Mine')
        status, text = self.update()
        self.assertEqual((status, 'commits of your own' in text), (1, True))
        self.assertEqual((self.root / 'version').read_text(), 'mine')
        self.assertEqual(self.built(), 'launcher one')

    def test_rewritten_history(self):
        self.release('one again', '--amend')
        self.assertIn('1 change', self.update('--check')[1])
        status, text = self.update()
        self.assertEqual(status, 0, text)
        self.assertEqual(self.built(), 'ps2launcher one again')

    def test_version(self):
        run = lambda *args: subprocess.run([str(self.build / 'ps2ctl'), 'version', *args], capture_output=True, text=True,
                                           env=dict(os.environ, **self.env)).stdout.splitlines()
        commit = self.git(self.root, 'rev-parse', '--short', 'HEAD')
        self.assertTrue(run()[0].startswith(f'Version: {commit} of 20'))
        (self.root / 'version').write_text('mine')
        self.write('compiler', '#!/bin/sh\necho "test $1 1.2"\necho more\n').chmod(0o755)
        self.write('root/build/native-mygame/CMakeCache.txt', f'CMAKE_CXX_COMPILER:FILEPATH={self.tmp / "compiler"}\n')
        self.write('root/build/native-mygame/gs-backend.txt', 'sdl\n')
        lines = run('mygame')
        self.assertTrue(lines[0].endswith(', with changes made here'))
        self.assertEqual(lines[1:], ['Game: mygame, renderer sdl', 'Compiler: test --version 1.2'])

    def test_nothing_to_update_from(self):
        self.git(self.root, 'switch', '-q', '-c', 'local')
        self.assertIn('only exists here', self.update('--check')[1])
        self.git(self.online, 'branch', 'gone')
        self.git(self.root, 'fetch', '-q')
        self.git(self.root, 'switch', '-q', 'gone')
        self.git(self.online, 'branch', '-D', 'gone')
        self.assertIn('no longer online', self.update('--check')[1])
        self.git(self.root, 'switch', '-q', 'main')
        self.online.rename(self.tmp / 'offline')
        status, text = self.update('--check')
        self.assertEqual((status, text.splitlines()[0]), (1, 'Could not check for updates.'))


class ServeTests(Case):
    def setUp(self):
        super().setUp()
        self.big = b'wasm' * 50000
        self.write('build/ps2web.html', 'PAGE')
        self.write('build/ps2web.wasm', self.big)
        self.write('build/ps2web.js', 'new')
        self.write('build/empty.txt', b'')
        self.write('build/sub/index.html', 'SUB')
        self.write('secret', 'no')
        old = time.time() - 60
        for name, data, when in (('ps2web.wasm.gz', self.big, None), ('ps2web.js.gz', b'stale', old)):
            path = self.write('build/' + name, gzip.compress(data))
            if when:
                os.utime(path, (when, when))
        with open(self.tmp / 'disc.iso', 'wb') as disc:
            disc.truncate(3 << 30)
            disc.seek(100)
            disc.write(b'HELLO')
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            self.port = probe.getsockname()[1]
        self.log = open(self.tmp / 'log', 'w+')
        self.addCleanup(self.log.close)
        self.server = subprocess.Popen([str(CTL), 'serve', '--build', str(self.tmp / 'build'), '--disc', str(self.tmp / 'disc.iso'),
                                        str(self.port), '--game', str(self.tmp / 'game'), '--no-open'],
                                       stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT)
        self.addCleanup(self.server.wait)
        self.addCleanup(self.server.terminate)
        for _ in range(100):
            with contextlib.suppress(OSError):
                socket.create_connection(('127.0.0.1', self.port), 1).close()
                return
            time.sleep(0.05)
        self.fail('the server did not start')

    def ask(self, method, path, body=None, headers=None, limit=None):
        connection = http.client.HTTPConnection('127.0.0.1', self.port, timeout=20)
        with contextlib.closing(connection):
            connection.request(method, path, body, headers or {})
            response = connection.getresponse()
            return response.status, response.headers, response.read(limit) if limit else response.read()

    def test_files(self):
        status, headers, body = self.ask('GET', '/')
        self.assertEqual((status, body), (200, b'PAGE'))
        self.assertEqual(headers['Cross-Origin-Opener-Policy'], 'same-origin')
        self.assertEqual(self.ask('GET', '/sub/')[2], b'SUB')
        self.assertEqual(self.ask('GET', '/empty.txt')[::2], (200, b''))
        for path in ('/%2e%2e/secret', '/..%2fsecret'):
            self.assertEqual(self.ask('GET', path)[0], 404)
        _, headers, body = self.ask('GET', '/ps2web.wasm', headers={'Accept-Encoding': 'gzip, br'})
        self.assertEqual((headers['Content-Encoding'], headers['Content-Type']), ('gzip', 'application/wasm'))
        self.assertEqual(gzip.decompress(body), self.big)
        _, headers, body = self.ask('GET', '/ps2web.wasm')
        self.assertEqual((headers['Content-Encoding'], body), (None, self.big))
        # A compressed copy older than its file is from an earlier build.
        self.assertEqual(self.ask('GET', '/ps2web.js', headers={'Accept-Encoding': 'gzip'})[2], b'new')

    def test_disc(self):
        self.assertEqual(self.ask('HEAD', '/disc.iso')[1]['Content-Length'], str(3 << 30))
        status, headers, body = self.ask('GET', '/disc.iso', headers={'Range': 'bytes=100-104'})
        self.assertEqual((status, headers['Content-Range'], body), (206, f'bytes 100-104/{3 << 30}', b'HELLO'))
        self.assertEqual(self.ask('GET', '/disc.iso', headers={'Range': 'bytes=9999999999-'})[0], 416)
        # A client that goes away in the middle of the whole image must not matter.
        self.assertEqual(len(self.ask('GET', '/disc.iso', limit=1 << 20)[2]), 1 << 20)
        status_file = Path(f'/proc/{self.server.pid}/status')
        if status_file.exists():
            peak = int(re.search(r'VmHWM:\s+(\d+)', status_file.read_text())[1])
            self.assertLess(peak, 256 << 10)
        self.assertEqual(self.ask('GET', '/')[0], 200)

    def test_rooms(self):
        code = json.loads(self.ask('POST', '/room', b'{}')[2])['room']
        message = b'{"offer": {"sdp": "v=0\\r\\n\\u00e9", "n": [1.5e3, -2, null, true]}}'
        self.assertEqual(self.ask('POST', f'/room/{code}/guest1', message)[0], 200)
        self.assertIn(b'"offer"', self.ask('GET', f'/room/{code}/guest1?since=0')[2])
        for bad in (b'', b'[1]', b'{"a":', b'{"a":1}{', b'{"a":01}', b'nonsense', b'[' * 5000):
            status, _, body = self.ask('POST', f'/room/{code}/guest1', bad)
            self.assertEqual(status, 400, bad[:20])
            self.assertIn('error', json.loads(body))
        self.assertEqual(self.ask('POST', f'/room/{code}/guest1', b' ' * 70000)[0], 413)
        status, _, body = self.ask('GET', '/room/NOSUCH/host?since=0')
        self.assertEqual((status, json.loads(body)), (404, {'error': 'no such room'}))

    def test_recording(self):
        name = 'A' * 16 + '_0010.bin'
        self.assertEqual(self.ask('PUT', '/vu1/' + name, b'x' * 16384)[0], 201)
        self.assertEqual(self.ask('PUT', '/vu1/' + name, b'y' * 16384)[0], 200)
        self.assertEqual((self.tmp / 'game/vu1' / name).read_bytes(), b'x' * 16384)
        for bad, size in ((name.lower(), 16384), (name, 10), ('../' + name, 16384)):
            self.assertEqual(self.ask('PUT', '/vu1/' + bad, b'x' * size)[0], 400)
        for entry, status in (('100000', 201), ('100000', 200), ('A.B_1:1f4', 201), ('1F', 400), ('../x', 400)):
            self.assertEqual(self.ask('PUT', '/entry/' + entry, b'')[0], status, entry)
        self.assertEqual((self.tmp / 'game/entries.txt').read_text().split(), ['100000', 'A.B_1:1f4'])
        self.log.seek(0)
        self.assertEqual(self.log.read().count('recorded'), 3)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('ps2ctl', nargs='?', type=Path, default=CTL)
    options, rest = parser.parse_known_args()
    CTL = options.ps2ctl.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
