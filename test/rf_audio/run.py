"""Build production RF packetization with strict host hardware fakes and emit peer fixtures."""
import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess


def compat_headers(repo, out):
    """Translate only GCC packed syntax for MSVC; keep production fields and logic."""
    compat = out / 'compat'
    for path in (repo / 'include').rglob('*.h'):
        source = path.read_text(encoding='utf-8')
        edits = []
        for match in re.finditer(r'struct __attribute__\(\(packed\)\) (\w+)', source):
            opening = source.index('{', match.end())
            depth, closing = 1, opening + 1
            while depth:
                depth += (source[closing] == '{') - (source[closing] == '}')
                closing += 1
            closing = source.index(';', closing) + 1
            record = source[match.start():closing].replace('__attribute__((packed)) ', '')
            edits.append((match.start(), closing, '#pragma pack(push, 1)\n' + record + '\n#pragma pack(pop)'))
        for start, end, record in reversed(edits):
            source = source[:start] + record + source[end:]
        target = compat / path.relative_to(repo / 'include')
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(source, encoding='utf-8')
    return compat


def build(repo, out, compiler):
    out.mkdir(parents=True, exist_ok=True)
    here = repo / 'test/rf_audio'
    exe = out / 'transport.exe'
    rf_source = (repo / 'src/module/rf.cpp').read_text(encoding='utf-8')
    encoder_source = (repo / 'src/module/audio/encoder.cpp').read_text(encoding='utf-8')
    functions = []
    for name in ('readPcmSample', 'getPcmPeaks', 'applyGain'):
        start = encoder_source.rfind('static ', 0, encoder_source.index(name + '(') + 1)
        opening = encoder_source.index('{', start)
        depth, closing = 1, opening + 1
        while depth:
            depth += (encoder_source[closing] == '{') - (encoder_source[closing] == '}')
            closing += 1
        functions.append(encoder_source[start:closing])
    (out / 'encoder_gain_functions.h').write_text('\n'.join(functions), encoding='utf-8')
    cases = []
    for name in ('COC_ACCEPT', 'COC_DATA_RECEIVED'):
        start = rf_source.index('case BLE_L2CAP_EVENT_' + name + ':')
        opening = rf_source.index('{', start)
        depth, closing = 1, opening + 1
        while depth:
            depth += (rf_source[closing] == '{') - (rf_source[closing] == '}')
            closing += 1
        cases.append(rf_source[start:closing])
    (out / 'ble_receive_case.h').write_text('\n'.join(cases), encoding='utf-8')
    msvc = Path(compiler).name.lower() in ('cl', 'cl.exe')
    env = dict(os.environ)
    if msvc and (not shutil.which(compiler) or not env.get('INCLUDE')):
        vswhere = Path(os.environ.get('ProgramFiles(x86)', 'C:/Program Files (x86)')) / 'Microsoft Visual Studio/Installer/vswhere.exe'
        installation = subprocess.check_output([str(vswhere), '-latest', '-products', '*',
                                               '-property', 'installationPath'], text=True).strip()
        developer = Path(installation) / 'Common7/Tools/VsDevCmd.bat'
        versions = [version for version in (Path(installation) / 'VC/Tools/MSVC').iterdir()
                    if (version / 'include/cassert').is_file()]
        version = max(versions, key=lambda path: tuple(map(int, path.name.split('.')))).name
        variables = subprocess.check_output(f'call "{developer}" -arch=x64 -host_arch=x64 -vcvars_ver={version} >nul && set',
                                            shell=True, text=True)
        env.update((key.upper(), value) for line in variables.splitlines() if '=' in line and not line.startswith('=')
                   for key, value in [line.split('=', 1)])
        compiler = shutil.which(compiler, path=env['PATH']) or compiler
    include = compat_headers(repo, out) if msvc else repo / 'include'
    if msvc:
        command = [compiler, '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/utf-8', '/DBUILD_DEBUG',
                   '/I' + str(here / 'fakes'), '/I' + str(include), '/I' + str(out), str(here / 'transport.cpp'), '/Fe:' + str(exe)]
    else:
        command = [compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror', '-pthread', '-DBUILD_DEBUG',
                   '-I' + str(here / 'fakes'), '-I' + str(include), '-I' + str(out), str(here / 'transport.cpp'), '-o', str(exe)]
    subprocess.run(command, cwd=out, env=env, check=True)
    return exe


def verify_fixture(path):
    """Decode bytes independently of the C++ protocol helper."""
    data = path.read_bytes()
    assert data[:4] == b'RFA2'
    cursor, cases = 4, 0
    header = struct.Struct('<BIBBBHHIB')
    while cursor < len(data):
        wifi, rate, bits, channels, codec, frame_size, pcm_size, number, count = header.unpack_from(data, cursor)
        cursor += header.size
        assert pcm_size == rate * bits * channels // 8 // 200
        capacity = 1470 if wifi else 486
        assert count == (frame_size + 2 + capacity - 1) // capacity
        joined = bytearray()
        for part in range(count):
            length, = struct.unpack_from('<H', data, cursor); cursor += 2
            packet = data[cursor:cursor + length]; cursor += length
            packet_type, seq, size, pcm, flags = struct.unpack_from('<BIHHB', packet)
            assert (packet_type, seq, size, pcm, flags & 31, flags >> 5 & 3) == (8 if wifi else 9, number, frame_size, pcm_size, part, codec)
            assert bool(flags & 128) == (part == 0)
            if part == 0:
                assert packet[10:12] == bytes((67, 87))
            audio = packet[12 if part == 0 else 10:]
            assert audio and length <= (1480 if wifi else 496)
            if part + 1 < count:
                assert length == (1480 if wifi else 496)
            joined += audio
        assert joined == bytes((i * 37 + 11) & 255 for i in range(frame_size))
        cases += 1
    assert cursor == len(data) and cases == 92
    print('PASS: independent Python wire decoder verified all 92 PCM/ALAC/OPUS peer fixtures')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--compiler', default='cl')
    parser.add_argument('--output', required=True)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    out = Path(args.output).resolve()
    exe = build(repo, out, args.compiler)
    fixture = out / 'packets.bin'
    subprocess.run([str(exe), str(fixture)], check=True)
    verify_fixture(fixture)
    print('PASS: both packetizers tested for every 1..12288B frame, allocation failure, BLE retry, history overwrite and sequence rollover')


if __name__ == '__main__':
    main()
