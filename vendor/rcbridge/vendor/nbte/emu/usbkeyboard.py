"""usbkeyboard.py - types on a USB keyboard that the emulated head unit sees. Emulator only.

  python3 -m nbte.emu.usbkeyboard h e l l o ret     plug the keyboard in, press the keys one by one, unplug it
  python3 -m nbte.emu.usbkeyboard --keep h i        leave it plugged in for the next call
  python3 -m nbte.emu.usbkeyboard --unplug          unplug a keyboard left by --keep

Key names are QEMU's (`sendkey`): a, 1, spc, ret, backspace, shift-a, alt-shift. For tests of code that reads a USB
keyboard itself (nbte/c/nbte_keyboard.h).

Why not a bare `device_add usb-kbd`: QEMU without the emulator's patch 0007 names a USB device by its port number
without the bus. Two keyboards on the same port number of the two buses get one name, and QEMU aborts
(vmstate_register_with_alias_id) with the guest in it. So the port is always given here, one that no device uses on
any bus.

While the keys are pressed QEMU's key trace is off: the emulator's web page reads it to turn arrow keys into the
iDrive knob, and typed text would turn the knob as well.
"""
import re
import sys
import time

from . import qmp, runs

BUS = "usb-bus.0"                       # the bus of the EHCI controller, the one the guest's io-usb drives
DEVICE_ID = "nbte-keyboard"
LAST_PORT = 4
KEY_TRACE = "input_event_key_qcode"
FOUND_S = 3.0                           # the guest enumerates the keyboard and the app opens it
KEY_S = 0.4


def free_port(usb_list):
    """A root port number no device of `info usb` uses on any bus; raises RuntimeError when all are taken."""
    used = {int(port) for port in re.findall(r"^\s*Device \d+\.\d+, Port (\d+)", usb_list, re.M)}
    for port in range(1, LAST_PORT + 1):
        if port not in used:
            return port
    raise RuntimeError("no USB port number is free on every bus: unplug a device first")


def plugged(usb_list):
    """Whether our keyboard is in the text of `info usb`."""
    return re.search(r"ID: %s\s*$" % DEVICE_ID, usb_list, re.M) is not None


class Keyboard:
    """The keyboard of one running emulator; monitor(line) sends a monitor command and returns its text."""

    def __init__(self, monitor):
        self.monitor = monitor

    def plug(self):
        """Plugs the keyboard in, unless it already is, and gives the guest time to find it."""
        usb_list = self.monitor("info usb")
        if plugged(usb_list):
            return
        answer = self.monitor("device_add usb-kbd,id=%s,usb_version=2,bus=%s,port=%d"
                              % (DEVICE_ID, BUS, free_port(usb_list)))
        if not plugged(self.monitor("info usb")):
            raise RuntimeError("QEMU did not plug the keyboard in: " + answer.strip())
        time.sleep(FOUND_S)

    def unplug(self):
        """Unplugs the keyboard if it is plugged in."""
        if plugged(self.monitor("info usb")):
            self.monitor("device_del " + DEVICE_ID)

    def press(self, keys):
        """Presses the keys one by one, with the knob's key trace off meanwhile."""
        self.monitor("trace-event %s off" % KEY_TRACE)
        try:
            for key in keys:
                answer = self.monitor("sendkey " + key).strip()
                if answer:
                    raise RuntimeError(answer)
                time.sleep(KEY_S)
        finally:
            self.monitor("trace-event %s on" % KEY_TRACE)


def running_keyboard():
    """The Keyboard of the head unit's running emulator."""
    monitor_socket = runs.require(runs.head_unit_run(), "run") / "qmp.sock"
    return Keyboard(lambda line: qmp.hmp(monitor_socket, line))


def main(argv):
    """The command line, see the module's header."""
    keyboard = running_keyboard()
    if argv == ["--unplug"]:
        keyboard.unplug()
        return
    keep = argv[:1] == ["--keep"]
    keys = argv[1:] if keep else argv
    if not keys or keys[0].startswith("-"):
        sys.exit(__doc__)
    keyboard.plug()
    try:
        keyboard.press(keys)
    finally:
        if not keep:
            keyboard.unplug()


if __name__ == "__main__":
    main(sys.argv[1:])
