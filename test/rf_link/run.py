"""Evaluate production RF watchdog regression scenarios as C++ constant expressions."""

import argparse
import pathlib
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True, help="C++ compiler (host or Xtensa)")
args = parser.parse_args()
here = pathlib.Path(__file__).resolve().parent
repo = here.parents[1]
subprocess.run([
    args.compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
    "-I", str(repo / "include"), str(here / "watchdog.cpp")
], check=True)
print("PASS: RF heartbeat, packet loss, startup, reconnect, isolation and clock rollover scenarios")
