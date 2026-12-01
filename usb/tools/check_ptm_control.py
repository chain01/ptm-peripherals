"""Exercise HID controls and, optionally, suspend and reset the mouse's hub port."""

import argparse
from contextlib import closing
import re
from statistics import median
import time

import hid
import serial
import usb.core
import usb.util
import usb1

from bench_ptm_mouse import shell
from check_ptm_mouse import NEUTRAL, PID, SERIAL, VID, check_descriptors, wait_mouse


def expect(label, actual, expected):
    if actual != expected:
        raise RuntimeError(f"{label}: expected {expected!r}, got {actual!r}")


def status(port):
    reply = shell(port, "usbmouse").decode()
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", reply)}


def ep0_test(handle):
    def get_status(recipient, index):
        return handle.controlRead(recipient, 0, 0, index, 2, 500)

    # Addressed state: EP0 and the device exist, but the interface and EP1 do not.
    handle.controlWrite(0, 9, 0, 0, b"", 500)
    try:
        for recipient, index in ((0x80, 0), (0x82, 0), (0x82, 0x80)):
            expect("addressed GET_STATUS", get_status(recipient, index), bytes(2))
        for recipient, index in ((0x81, 0), (0x82, 0x81)):
            try:
                get_status(recipient, index)
            except usb1.USBErrorPipe:
                continue
            raise RuntimeError("GET_STATUS succeeded on an unconfigured interface/EP1")
    finally:
        handle.controlWrite(0, 9, 1, 0, b"", 500)
    expect("configured interface", get_status(0x81, 0), bytes(2))
    handle.controlWrite(0x02, 3, 0, 0x81, b"", 500)
    try:
        expect("halted EP1", get_status(0x82, 0x81), b"\x01\x00")
    finally:
        handle.controlWrite(0x02, 1, 0, 0x81, b"", 500)
    expect("cleared EP1", get_status(0x82, 0x81), bytes(2))
    for size in (1, 8):
        try:
            handle.controlWrite(0x21, 9, 0x0200, 0, bytes(size), 500)
        except usb1.USBErrorPipe:
            pass
        else:
            raise RuntimeError(f"The input-only mouse accepted a {size}-byte Output report")
    expect("control pipe recovered after STALL", handle.controlRead(0xa1, 1, 0x100, 0, 3, 500), NEUTRAL)
    print("GET_STATUS in Address/Configured states, SET/CLEAR_HALT, rejected SET_REPORT and EP0 recovery passed.")


def idle_test(handle, device):
    previous = handle.controlRead(0xa1, 2, 0, 0, 1, 500)[0]
    try:
        handle.controlWrite(0x21, 10, 5 << 8, 0, b"", 500)
        expect("GET_IDLE", handle.controlRead(0xa1, 2, 0, 0, 1, 500), b"\x05")
        arrivals = []
        for _ in range(18):
            expect("idle interrupt report", bytes(device.read(8, 250)), NEUTRAL)
            arrivals.append(time.monotonic_ns())
        period = median((b - a) / 1e6 for a, b in zip(arrivals[2:], arrivals[3:]))
        if not 16 <= period <= 24:
            raise RuntimeError(f"20 ms idle rate measured {period:.2f} ms")
        handle.controlWrite(0x21, 10, 0, 0, b"", 500)
        end = time.monotonic() + 0.12
        while device.read(8, 35):
            if time.monotonic() >= end:
                raise RuntimeError("reports continued after SET_IDLE(0)")
        print(f"SET_IDLE 20 ms, median {period:.2f} ms; SET_IDLE(0) stopped duplicates.")
    finally:
        handle.controlWrite(0x21, 10, previous << 8, 0, b"", 500)


def hub_test(uart, cycles):
    mouse = next(d for d in usb.core.find(find_all=True, idVendor=VID, idProduct=PID)
                 if d.serial_number == SERIAL)
    hub = mouse.parent
    if hub is None or hub.bDeviceClass != 9 or not mouse.port_number:
        raise RuntimeError("Connect the mouse through a USB 2.0 hub for the port tests")
    port = mouse.port_number

    def port_status():
        data = hub.ctrl_transfer(0xa3, 0, 0, port, 4, timeout=500)
        return int.from_bytes(data[:2], "little")

    try:
        before = status(uart)
        expect("configured mouse before suspend", before["config"], 1)
        with closing(hid.device()) as device:
            device.open_path(wait_mouse(True)["path"])
            for trial in range(1, cycles + 1):
                hub.ctrl_transfer(0x23, 3, 2, port, b"", timeout=500)  # PORT_SUSPEND
                try:
                    suspended = port_status()
                    if not suspended & 4:
                        raise RuntimeError("Hub did not report the target port suspended")
                    time.sleep(0.012)
                finally:
                    hub.ctrl_transfer(0x23, 1, 2, port, b"", timeout=500)
                deadline = time.monotonic() + 0.25
                resumed = port_status()
                while resumed & 4 and time.monotonic() < deadline:
                    time.sleep(0.005)
                    resumed = port_status()
                expect("resumed hub port", resumed & 7, 3)
                expect("HID after resume", bytes(device.get_input_report(0, 4)), b"\0" + NEUTRAL)
                after = status(uart)
                for key in ("addr", "config", "attach", "resets"):
                    expect("resume " + key, after[key], before[key])
                print(f"Suspend/resume {trial}/{cycles}: port {suspended:#06x} -> {resumed:#06x}, "
                      f"addr={after['addr']} config=1 resets={after['resets']}", flush=True)
                time.sleep(0.15)
        before_reset = status(uart)
        hub.ctrl_transfer(0x23, 3, 4, port, b"", timeout=500)  # PORT_RESET
        deadline = time.monotonic() + 1
        reset = status(uart)
        while reset["resets"] == before_reset["resets"] and time.monotonic() < deadline:
            reset = status(uart)
        if reset["resets"] <= before_reset["resets"]:
            raise RuntimeError("Firmware did not see the physical bus reset")
        if (reset["addr"], reset["config"]) == (0, 0):
            print(f"Physical PORT_RESET: resets={reset['resets']} addr=0 config=0", flush=True)
        else:
            # Some hosts assign a new address before the UART status arrives.
            # Require new SETUP traffic and a working HID at the assigned address.
            if not reset["addr"] or reset["SETUP"] <= before_reset["SETUP"]:
                raise RuntimeError(f"Unexpected device state after PORT_RESET: {reset}")
            deadline = time.monotonic() + 5
            while not reset["config"] and time.monotonic() < deadline:
                reset = status(uart)
            expect("host reconfigured the device", reset["config"], 1)
            addressed = usb.core.find(idVendor=VID, idProduct=PID, bus=mouse.bus,
                                      address=reset["addr"])
            if addressed is None:
                raise RuntimeError("Host did not enumerate the firmware's new address")
            try:
                expect("reset mouse port", addressed.port_numbers, mouse.port_numbers)
                expect("reset mouse serial", addressed.serial_number, SERIAL)
                expect("configuration at the new address",
                       bytes(addressed.ctrl_transfer(0x80, 8, 0, 0, 1, timeout=500)), b"\x01")
            finally:
                usb.util.dispose_resources(addressed)
            with closing(hid.device()) as device:
                device.open_path(wait_mouse(True)["path"])
                expect("HID at the new address", bytes(device.get_input_report(0, 4)), b"\0" + NEUTRAL)
            print(f"Physical PORT_RESET: resets={reset['resets']}, host already re-enumerated "
                  f"addr={reset['addr']} config=1", flush=True)
    finally:
        usb.util.dispose_resources(mouse)
        usb.util.dispose_resources(hub)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="board USB-to-UART port")
    parser.add_argument("--hub-cycles", type=int, default=0,
                        help="also suspend/resume this device's external hub port N times, then reset it")
    args = parser.parse_args()
    if args.hub_cycles < 0:
        parser.error("--hub-cycles must be nonnegative")
    uart = serial.Serial(port=None, baudrate=1000000, timeout=1)
    uart.dtr = uart.rts = False
    uart.port = args.port
    row = wait_mouse(True)
    with uart:
        uart.reset_input_buffer()
        with usb1.USBContext() as ctx:
            devices = ctx.getDeviceList(skip_on_error=True)
            mouse = next(d for d in devices if (d.getVendorID(), d.getProductID()) == (VID, PID)
                         and d.getSerialNumber() == SERIAL)
            with closing(mouse.open()) as handle:
                with closing(hid.device()) as device:
                    device.open_path(row["path"])
                    idle_test(handle, device)
                ep0_test(handle)
        if args.hub_cycles:
            try:
                hub_test(uart, args.hub_cycles)
            finally:
                # Return the mouse to the host after the intentional port reset.
                shell(uart, "usbmouse reconnect")
                wait_mouse(False)
                wait_mouse(True)
                # HIDAPI and libusb deliver hotplug events independently.
                # Wait for libusb to finish registering this new instance too.
                check_descriptors()
                expect("configuration after reconnect", status(uart)["config"], 1)
                print("Mouse re-enumerated with its full-speed HID descriptors.", flush=True)


if __name__ == "__main__":
    main()
