"""Exercise production RF switching, allocation failure recovery and BLE lifecycle."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def function(source, name):
    match = re.search(r'^(?:static )?(?:bool|void|int|rf::LinkWatch) ' + name + r'\([^;]*?\)\s*\{', source, re.M)
    if match is None:
        raise ValueError(name)
    opening = source.index('{', match.start())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    # The callbacks do not use their opaque argument. Omit just its name for MSVC /WX.
    return source[match.start():end].replace('void *arg)', 'void *)')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', required=True)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--expect-failure', action='store_true')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    repo = here.parents[1]
    out = Path(args.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    source = (args.source or repo / 'src/module/rf.cpp').read_text(encoding='utf-8')
    names = ['rf_receiver_watch_start', 'rf_receiver_watch_stop', 'rf_receiver_watch_snapshot',
             'wifi_close', 'ble_gap_handler', 'ble_on_reset', 'ble_on_sync', 'ble_stop_advertising',
             'ble_start_advertising', 'ble_service_advertising', 'ble_close', 'ble_open',
             'rf_open_mode', 'rf_schedule_stack_recovery']
    parts = [function(source, name) for name in names]
    if re.search(r'^static void rf_start_pairing\(', source, re.M):
        parts.append(function(source, 'rf_start_pairing'))
    parts.append(function(source, 'rf_return_to_pairing'))
    # Keep ingress validation and the complete RF/audio cases, with their original bodies.
    # Other packet types do not participate in this focused switching harness.
    receive = function(source, 'rf_receive_packet')
    prefix = receive[:receive.index('case PACKET_TYPE_SERVER_SHUTDOWN_ACK:')]
    for name in ['RF', 'AUDIO']:
        start = receive.index('case PACKET_TYPE_SERVER_CONTROL_' + name + ':')
        opening = receive.index('{', start)
        depth, end = 1, opening + 1
        while depth:
            depth += (receive[end] == '{') - (receive[end] == '}')
            end += 1
        prefix += receive[start:end] + '\n'
    parts.append(prefix + 'default: return false;\n}\nreturn true;\n}')
    start = source.index('    if (!shuttingDown && rfRecoveryPending')
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    parts.append('static void service_recovery(bool shuttingDown = false) {\n' + source[start:end] + '\n}')
    (out / 'rf_production.h').write_text('\n'.join(parts), encoding='utf-8')
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(here.parent / 'rf_audio'))
    from run import compat_headers
    compat = compat_headers(repo, out)
    env = dict(os.environ)
    vswhere = Path(os.environ.get('ProgramFiles(x86)', 'C:/Program Files (x86)')) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    installation = Path(subprocess.check_output([str(vswhere), '-latest', '-products', '*',
                                                 '-property', 'installationPath'], text=True).strip())
    versions = [v for v in (installation / 'VC/Tools/MSVC').iterdir() if (v / 'include/cassert').is_file()]
    version = max(versions, key=lambda v: tuple(map(int, v.name.split('.')))).name
    developer = installation / 'Common7/Tools/VsDevCmd.bat'
    variables = subprocess.check_output(f'call "{developer}" -arch=x64 -host_arch=x64 -vcvars_ver={version} >nul && set',
                                        shell=True, text=True)
    env.update((key.upper(), value) for line in variables.splitlines() if '=' in line and not line.startswith('=')
               for key, value in [line.split('=', 1)])
    compiler = shutil.which('cl', path=env['PATH'])
    exe = out / 'switch.exe'
    subprocess.run([compiler, '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/utf-8',
                    '/D_CRT_SECURE_NO_WARNINGS',
                    '/I' + str(compat), '/I' + str(out), str(here / 'switch.cpp'), '/Fe:' + str(exe)],
                   cwd=out, env=env, check=True)
    result = subprocess.run([str(exe)], cwd=out)
    if args.expect_failure:
        if result.returncode == 0:
            raise AssertionError('negative control unexpectedly passed')
        print('PASS: old production code fails the new switching regression')
    else:
        result.check_returncode()
        print('PASS: production handover keeps capture active, fixed-mode audio format, WiFi allocation failure, BLE recovery, sync/advertising and default WiFi teardown')


if __name__ == '__main__':
    main()
