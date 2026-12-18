# SPDX-License-Identifier: GPL-2.0-or-later
# PlatformIO pre-build script: puts the git version into fw_version.h, e.g.
#   #define FW_VERSION "7ca9976"        (or "7ca9976-dirty" with uncommitted changes)
# The header lives in the build folder and is only rewritten when the version
# changes, so only the files that include it are recompiled.
import os
import subprocess

Import("env")  # noqa: F821  (provided by PlatformIO)


def git_version():
    try:
        out = subprocess.check_output(
            ["git", "describe", "--tags", "--always", "--dirty"],
            cwd=env.subst("$PROJECT_DIR"),  # noqa: F821
            stderr=subprocess.DEVNULL,
        )
        return out.decode().strip() or "unknown"
    except Exception:
        return "unknown"


version = git_version()
gen_dir = os.path.join(env.subst("$BUILD_DIR"), "generated")  # noqa: F821
os.makedirs(gen_dir, exist_ok=True)
header = os.path.join(gen_dir, "fw_version.h")
content = '#pragma once\n#define FW_VERSION "%s"\n' % version

old = None
if os.path.exists(header):
    with open(header) as f:
        old = f.read()
if old != content:
    with open(header, "w") as f:
        f.write(content)

env.Append(CPPPATH=[gen_dir])  # noqa: F821
print("Firmware version: " + version)
