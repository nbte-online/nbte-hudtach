#!/usr/bin/env python3
"""screen_review - the HudTach screens in the emulator on one picture: the main screen and its two pages.

Emulator only. UiLab opens the app by its plugin name. Nothing is switched on: the review does not
press the on / off button.

  screen_review.py                 the sheet in work/hudtach-screen.png
  screen_review.py --out FILE.png
  screen_review.py --check GOLDEN.png   compare with an earlier sheet; exit status 1 and the new one in work/
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "vendor"))

from nbte.emu import screens                                                # noqa: E402

PAGES = [
    # rows the knob stops on: on / off, Show, Position on the HUD, How it works
    ("main screen", ("app", "HudTach"), (screens.TOP,)),
    ("position on the HUD", None, ("wheel:down", "wheel:down", "key:ret")),
    ("how it works", None, ("key:backspace", "wheel:down", "key:ret")),
]

if __name__ == "__main__":
    screens.menu_review_main(sys.argv[1:], PAGES, "hudtach-screen", os.path.join(ROOT, "work"))
