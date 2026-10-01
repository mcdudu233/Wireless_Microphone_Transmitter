"""Exercise the actual BLE lifecycle, callbacks, advertising and WiFi teardown."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def function(source, name):
    match = re.search(r'^(?:static )?(?:bool|void|int) ' + name + r'\([^;]*?\)\s*\{', source, re.M)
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
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    repo = here.parents[1]
    out = Path(args.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    source = (repo / 'src/module/rf.cpp').read_text(encoding='utf-8')
    names = ['wifi_close', 'ble_gap_handler', 'ble_on_reset', 'ble_on_sync', 'ble_stop_advertising',
             'ble_start_advertising', 'ble_service_advertising', 'ble_close', 'ble_open']
    (out / 'rf_production.h').write_text('\n'.join(function(source, name) for name in names), encoding='utf-8')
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
                    '/I' + str(compat), '/I' + str(out), str(here / 'switch.cpp'), '/Fe:' + str(exe)],
                   cwd=out, env=env, check=True)
    subprocess.run([str(exe)], cwd=out, check=True)
    print('PASS: production BLE startup/sync ordering, advertising retries, reconnects, queue isolation, local errors and default WiFi teardown')


if __name__ == '__main__':
    main()
