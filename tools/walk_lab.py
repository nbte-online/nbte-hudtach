#!/usr/bin/env python3
"""walk_lab.py - what tools/press_check.py needs in the emulator to walk HudTach.

  walk_lab.py setup     HudTach with its default settings, and a script that plays the engine and the mode switch
  walk_lab.py remove    both out again

The emulator's car data have neither the engine's speed nor the driving mode. The script writes the two small files the
plugin writes in a car (sdk/nbte/c/nbte_drive.h, "cds" of hudtach_app.cpp), so the daemon does the rest for real.
"""
import os
import sys
import tempfile

APP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(APP, "vendor"))
from nbte.emu import guest  # noqa: E402

DRIVE = "/dev/shmem/lab-drive.sh"
# The blanks clear the rest of a longer line: the plugin overwrites this file in place too.
SCRIPT = """#!/bin/sh
echo "3000 60 7 0                             " > /dev/shmem/hudtach/cds
echo "v=1 seq=9 t=1 mode=$1 name=lab" > /dev/shmem/nbte/drive
"""


def setup():
    """Default settings and the script."""
    with tempfile.NamedTemporaryFile("w", suffix=".sh") as local:
        local.write(SCRIPT)
        local.flush()
        guest.upload(local.name, DRIVE)
    guest.ssh("rm -f /var/opt/hudtach/layout.conf /dev/shmem/nbte/drive", capture=True)


def remove():
    """The engine off again, no mode known, default settings."""
    guest.ssh('echo "-1 0 0 0                                " > /dev/shmem/hudtach/cds; '
              "rm -f %s /dev/shmem/nbte/drive /var/opt/hudtach/layout.conf" % DRIVE, capture=True)


if __name__ == "__main__":
    if sys.argv[1:] not in (["setup"], ["remove"]):
        sys.exit(__doc__)
    setup() if sys.argv[1] == "setup" else remove()
