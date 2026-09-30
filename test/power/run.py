"""Run the production battery state machine on deterministic charger/ADC traces."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--output', required=True)
args = parser.parse_args()
here = Path(__file__).resolve().parent
repo = here.parents[1]
out = Path(args.output).resolve()
out.mkdir(parents=True, exist_ok=True)
exe = out / 'battery.exe'
msvc = Path(args.compiler).name.lower() in ('cl', 'cl.exe')
command = ([args.compiler, '/nologo', '/std:c++17', '/EHsc', '/W4', '/WX', '/utf-8',
            '/I' + str(repo / 'include'), str(here / 'battery.cpp'), '/Fe:' + str(exe)] if msvc else
           [args.compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror',
            '-I', str(repo / 'include'), str(here / 'battery.cpp'), '-o', str(exe)])
subprocess.run(command, cwd=out, check=True)
subprocess.run([str(exe)], cwd=out, check=True, timeout=30)
