#!/usr/bin/env python3
"""screen_review - the RCBridge screen in the emulator on one picture: stopped, started, its Status page, stopped again.

Emulator only. The screen is reached through the menus (the app has no idle poll to open it itself), so the path
below is by position: English HMI and the plugin set of this repository. Start only opens the ELM327 port in the
guest; the review stops the adapter again.

  screen_review.py                 the sheet in work/rcbridge-screen.png
  screen_review.py --out FILE.png
  screen_review.py --check GOLDEN.png   compare with an earlier sheet; exit status 1 and the new one in work/
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "vendor"))

from nbte.emu import screens                                                # noqa: E402

OBD_ADAPTER = ("m", 4, 5, 3)               # main menu > My Vehicle > Apps > OBD Adapter
PAGES = [
    ("stopped", OBD_ADAPTER, (screens.TOP,)),
    ("after Start", None, ("key:ret",)),                                    # Start is the first row
    ("Status page while running", None, ("wheel:down", "wheel:down", "key:ret")),
    ("after Stop", None, ("key:backspace", "wheel:up", "key:ret")),         # back on the Status row, Stop is above it
]

if __name__ == "__main__":
    screens.menu_review_main(sys.argv[1:], PAGES, "rcbridge-screen", os.path.join(ROOT, "work"))
