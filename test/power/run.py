"""Run production battery, wake-up and power-task logic on deterministic hardware traces."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def production_function(source, name):
    match = re.search(r'^static void ' + re.escape(name) + r'\([^;]*?\)\s*\{', source, re.M)
    if match is None:
        raise ValueError(name)
    opening = source.index('{', match.start())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    # The task does not use its opaque argument; keep /W4 /WX enabled.
    return source[match.start():end].replace('void *arg)', 'void *)')

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--output', required=True)
args = parser.parse_args()
here = Path(__file__).resolve().parent
repo = here.parents[1]
out = Path(args.output).resolve()
out.mkdir(parents=True, exist_ok=True)
compiler = args.compiler
msvc = Path(compiler).name.lower() in ('cl', 'cl.exe')
env = dict(os.environ)
include = repo / 'include'
if msvc:
    if not shutil.which(compiler) or not env.get('INCLUDE'):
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
        compiler = shutil.which(compiler, path=env['PATH']) or compiler
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(here.parent / 'rf_audio'))
    from run import compat_headers
    include = compat_headers(repo, out)

source = (repo / 'src/module/power.cpp').read_text(encoding='utf-8')
(out / 'power_production.h').write_text('\n'.join(production_function(source, name)
                                               for name in ('power_handle', 'wakeUp')), encoding='utf-8')
for name in ('battery', 'startup'):
    exe = out / (name + '.exe')
    command = ([compiler, '/nologo', '/std:c++17', '/EHsc', '/W4', '/WX', '/utf-8',
                '/I' + str(include), '/I' + str(out), str(here / (name + '.cpp')), '/Fe:' + str(exe)] if msvc else
               [compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-I', str(include), '-I', str(out), str(here / (name + '.cpp')), '-o', str(exe)])
    subprocess.run(command, cwd=out, env=env, check=True)
    subprocess.run([str(exe)], cwd=out, check=True, timeout=30)
