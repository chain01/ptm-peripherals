"""Verify fresh USB enumerations, HID control reads and interrupt reports."""

import argparse
import time

import hid
import serial
import usb.core
import usb.util


VID, PID = 0x38F4, 0xFFFF
SERIAL = "SF57PTMUSB01"
NEUTRAL = bytes(3)


def mouse():
    return next((row for row in hid.enumerate(VID, PID)
                 if row["serial_number"] == SERIAL and
                 row["usage_page"] == 1 and row["usage"] == 2), None)


def wait_mouse(present):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        row = mouse()
        if bool(row) == present:
            return row
        time.sleep(0.02)
    raise TimeoutError("HID mouse did not " + ("enumerate" if present else "disconnect"))


def command(port, text):
    port.write((text + "\r").encode())
    port.flush()


def check_descriptors():
    # On macOS HIDAPI and libusb receive independent arrival notifications.
    deadline = time.monotonic() + 8
    last_error = None
    while time.monotonic() < deadline:
        for dev in usb.core.find(find_all=True, idVendor=VID, idProduct=PID):
            try:
                try:
                    if dev.serial_number != SERIAL:
                        continue
                    config = dev.get_active_configuration()
                except (usb.core.USBError, ValueError) as exc:
                    # An old handle may still be listed while the new instance
                    # is acquiring its address and string descriptors.
                    last_error = exc
                    continue
                interface = config[(0, 0)]
                ep, = interface.endpoints()
                actual = (dev.speed, dev.bMaxPacketSize0, config.bConfigurationValue,
                          interface.bInterfaceClass, interface.bInterfaceSubClass,
                          interface.bInterfaceProtocol, ep.bEndpointAddress,
                          ep.bmAttributes, ep.wMaxPacketSize, ep.bInterval)
                if actual != (usb.util.SPEED_FULL, 8, 1, 3, 1, 2, 0x81, 3, 8, 1):
                    raise ValueError(f"Unexpected USB descriptors {actual}")
                return ep.bInterval
            finally:
                usb.util.dispose_resources(dev)
        time.sleep(0.02)
    raise TimeoutError("PTM mouse descriptors were not available before the deadline") from last_error


def test_cycle(port, reads, reports):
    row = wait_mouse(True)
    check_descriptors()
    device = hid.device()
    device.open_path(row["path"])
    try:
        for index in range(1, reads + 1):
            # HIDAPI includes a zero report-ID prefix for this unnumbered report.
            try:
                data = bytes(device.get_input_report(0, 4))
            except OSError as exc:
                raise RuntimeError(f"GET_REPORT {index}/{reads} failed") from exc
            if data != b"\0" + NEUTRAL:
                raise ValueError(f"GET_REPORT {index}/{reads} returned {data.hex()}")
        # Discard the initial report from SET_CONFIGURATION if it was queued.
        device.read(8, 15)
        for index in range(1, reports + 1):
            command(port, "usbmouse report")
            data = bytes(device.read(8, 1500))
            if data != NEUTRAL:
                raise ValueError(f"Interrupt report {index}/{reports} returned "
                                 f"{data.hex() or 'no report'}")
    finally:
        device.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="board's USB-to-UART port")
    parser.add_argument("--cycles", type=int, default=5)
    parser.add_argument("--reads", type=int, default=20)
    parser.add_argument("--reports", type=int, default=10)
    args = parser.parse_args()
    if min(args.cycles, args.reads, args.reports) < 1:
        parser.error("cycles, reads and reports must be positive")

    port = serial.Serial(port=None, baudrate=1000000, timeout=0.1)
    port.dtr = port.rts = False
    port.port = args.port
    with port:
        wait_mouse(True)
        for cycle in range(1, args.cycles + 1):
            command(port, "usbmouse reconnect")
            wait_mouse(False)
            test_cycle(port, args.reads, args.reports)
            port.reset_input_buffer()
            print(f"{cycle}/{args.cycles} FS HID mouse, {args.reads} GET_REPORT, "
                  f"{args.reports} interrupt reports 00 00 00", flush=True)
        command(port, "usbmouse")
        time.sleep(0.12)
        print(port.read_all().decode(errors="replace").strip())


if __name__ == "__main__":
    main()
