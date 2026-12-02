#!/usr/bin/env python3
"""Exercise the production transport policy with a fake clock; no USB/network."""
from pathlib import Path
import os
import subprocess

here = Path(__file__).resolve().parent
project = here.parents[1]
output = project / ".local/emote-transport-host"
output.mkdir(parents=True, exist_ok=True)
executable = output / "transport_policy_test"
subprocess.run([
    os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-O1",
    "-I" + str(project / "firmware/main"), str(here / "transport_policy_test.cpp"),
    "-o", str(executable),
], check=True)
subprocess.run([str(executable)], check=True)
