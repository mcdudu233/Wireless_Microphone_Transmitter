"""Compile production code with strict hardware fakes; all outputs stay outside the repository."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

p = argparse.ArgumentParser()
p.add_argument('--output', required=True)
a = p.parse_args()
here = Path(__file__).resolve().parent
repo = here.parents[1]
out = Path(a.output).resolve()
out.mkdir(parents=True, exist_ok=True)
sys.dont_write_bytecode = True
sys.path.insert(0, str(here.parent / 'rf_audio'))
from run import compat_headers
compat = compat_headers(repo, out)
vswhere = Path(os.environ.get('ProgramFiles(x86)', 'C:/Program Files (x86)')) / 'Microsoft Visual Studio/Installer/vswhere.exe'
installation = Path(subprocess.check_output([str(vswhere), '-latest', '-products', '*', '-property', 'installationPath'], text=True).strip())
versions = [v for v in (installation / 'VC/Tools/MSVC').iterdir() if (v / 'include/cassert').is_file()]
version = max(versions, key=lambda v: tuple(map(int, v.name.split('.')))).name
developer = installation / 'Common7/Tools/VsDevCmd.bat'
variables = subprocess.check_output(f'call "{developer}" -arch=x64 -host_arch=x64 -vcvars_ver={version} >nul && set', shell=True, text=True)
env = dict(os.environ)
env.update((key.upper(), value) for line in variables.splitlines() if '=' in line and not line.startswith('=')
           for key, value in [line.split('=', 1)])
compiler = shutil.which('cl', path=env['PATH'])
source = (repo / 'src/module/audio/encoder.cpp').read_text(encoding='utf-8')
parts = []
for name in ['encoderControlTake', 'encoderControlGive', 'closeCodecLocked', 'encoderOffLocked', 'audio::encoder::on', 'audio::encoder::off', 'audio::encoder::isOn']:
    match = re.search(r'^(?:static )?(?:bool|void) ' + re.escape(name) + r'\([^;]*?\)\s*\{', source, re.M)
    if match is None: raise ValueError(name)
    opening = source.index('{', match.start())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    parts.append(source[match.start():end])
(out / 'encoder_start_production.h').write_text('\n'.join(parts), encoding='utf-8')
exe = out / 'start.exe'
subprocess.run([compiler, '/nologo', '/std:c++20', '/EHsc', '/W4', '/WX', '/utf-8', '/D_CRT_SECURE_NO_WARNINGS',
                '/I' + str(here / 'fakes'), '/I' + str(compat), '/I' + str(out), str(here / 'start.cpp'), '/Fe:' + str(exe)],
               cwd=out, env=env, check=True)
subprocess.run([str(exe)], cwd=out, check=True, timeout=60)
