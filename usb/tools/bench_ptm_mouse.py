"""Measure the current PTM mouse's interrupt IN and HID control-read throughput."""

import argparse
import math
import platform
import re
import time
from statistics import median

import hid
import serial

from check_ptm_mouse import NEUTRAL, SERIAL, check_descriptors, command, wait_mouse


CONTROL_REPORT = b"\x00" + NEUTRAL  # HIDAPI prefixes unnumbered control reports with ID 0.
now = time.perf_counter_ns


def shell(port, text):
    command(port, text)
    reply = port.read_until(b"msh />")
    if not reply.endswith(b"msh />"):
        raise TimeoutError(f"No UART prompt for {text!r}: {reply!r}")
    return reply


def board_status(port):
    reply = shell(port, "usbmouse").decode()
    print(reply.removesuffix("msh />").strip(), flush=True)
    fields = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", reply)}
    if fields.get("config") != 1 or fields.get("USBCclk") != 0:
        raise RuntimeError("Expected a configured PTM mouse with the USBC clock gated")
    return fields


def interrupt_trial(device, port, burst):
    if device.read(8, 30):
        raise RuntimeError("Unexpected interrupt report before the test burst")
    # Begin draining HID immediately. USB-to-UART bridges can buffer the
    # prompt while the mouse is already filling the host's HID queue.
    command(port, f"usbmouse report {burst}")
    quiet_since = now() + 20_000_000
    arrivals = []
    for index in range(burst):
        packet = device.read(8, 2000)
        arrived = now()
        if not packet:
            break
        if bytes(packet) != NEUTRAL:
            raise RuntimeError(f"Interrupt report {index + 1}/{burst}: {packet!r}")
        arrivals.append(arrived)
    reply = port.read_until(b"msh />")
    if not reply.endswith(b"msh />") or b"report queued" not in reply:
        raise RuntimeError(f"Firmware did not queue the burst: {reply!r}")
    # Report 50 is the earliest timing boundary, as in the original 250-report test.
    quiet = [arrival for arrival in arrivals[49:] if arrival >= quiet_since]
    if len(quiet) < 2:
        raise RuntimeError("The board ran out of queued data before the measurement window")
    return [b - a for a, b in zip(quiet, quiet[1:])], len(arrivals)


def control_trial(device, count):
    durations = []
    errors = 0
    consecutive_errors = 0
    first_error = None
    begin = now()
    for index in range(count):
        request = now()
        try:
            packet = bytes(device.get_input_report(0, 4))
        except OSError as exc:
            errors += 1
            consecutive_errors += 1
            if first_error is None:
                first_error = (index + 1, str(exc))
            if consecutive_errors == 10:
                raise RuntimeError(f"Ten consecutive control reads failed at {index + 1}") from exc
            continue
        end = now()
        consecutive_errors = 0
        if packet != CONTROL_REPORT:
            raise RuntimeError(f"GET_REPORT {index + 1} returned {packet.hex()}")
        durations.append(end - request)
    elapsed = now() - begin
    if first_error:
        print(f"First failed GET_REPORT at {first_error[0]}: {first_error[1]}")
    return durations, elapsed, errors


def result(label, times, elapsed, errors=0):
    measured = len(times)
    if not measured:
        print(f"{label}: 0 valid, {elapsed / 1e9:.6f} s, 0 B/s, errors={errors}")
        return
    rate = measured * 1e9 / elapsed
    p95 = sorted(times)[math.ceil(measured * 0.95) - 1]
    print(f"{label}: {measured} valid, {elapsed / 1e9:.6f} s, {rate:.2f} reports/s, "
          f"{len(NEUTRAL) * rate:.2f} B/s, p50={median(times) / 1e6:.4f} ms, "
          f"p95={p95 / 1e6:.4f} ms, errors={errors}", flush=True)


def benchmark(device, port, rounds, reads, burst):
    # A report from SET_CONFIGURATION may still be waiting at first open.
    device.read(8, 30)
    initial = board_status(port)
    gaps = []
    received = 0
    for trial in range(1, rounds + 1):
        sample, count = interrupt_trial(device, port, burst)
        received += count
        result(f"EP1 {trial}/{rounds} (received {count}/{burst})",
               sample, sum(sample), burst - count)
        gaps.extend(sample)
    expected = rounds * burst
    result("EP1 total (intervals after UART preload)", gaps, sum(gaps), expected - received)
    middle = board_status(port)
    acked = middle["mouse_ACK"] - initial["mouse_ACK"]
    print(f"EP1 queued={expected}, host verified={received}, firmware ACK delta={acked}", flush=True)

    durations = []
    total_time = total_errors = 0
    for trial in range(1, rounds + 1):
        sample, elapsed, errors = control_trial(device, reads)
        result(f"EP0 {trial}/{rounds}", sample, elapsed, errors)
        durations.extend(sample)
        total_time += elapsed
        total_errors += errors
    result("EP0 total (sequential GET_REPORT)", durations, total_time, total_errors)
    final = board_status(port)
    setups = final["SETUP"] - middle["SETUP"]
    print(f"EP0 host attempts={reads * rounds}, firmware SETUP delta={setups}")
    if setups < len(durations):
        raise RuntimeError("Firmware observed fewer SETUPs than completed control reads")
    print(f"TX_late delta={final['TX_late'] - initial['TX_late']} (expired responses skipped)")
    faults = {k: final[k] - initial[k] for k in ("resets", "bad_CRC", "TX_abort", "RX_overflow")}
    for name, delta in faults.items():
        print(f"{name} delta={delta}")
    if received != expected or acked != expected or total_errors or any(faults.values()):
        raise RuntimeError("HID reports, hardware counters or control reads did not match")


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--port", required=True, help="USB-to-UART port on the board")
    args.add_argument("--rounds", type=int, default=5)
    args.add_argument("--reads", type=int, default=10000, help="control reads per round")
    args.add_argument("--burst", type=int, default=250, help="interrupt reports per round")
    options = args.parse_args()
    if min(options.rounds, options.reads) < 1:
        args.error("rounds and reads must be positive")
    if not 51 <= options.burst <= 65535:
        args.error("burst must be 51..65535 to allow 50 reports of warm-up")
    row = wait_mouse(True)
    interval = check_descriptors()
    print(f"{platform.platform()}, {row['product_string']}, {SERIAL}\n"
          f"USB full-speed, interrupt IN 0x81, wMaxPacketSize=8, bInterval={interval}, "
          f"report payload={len(NEUTRAL)} B, preloaded burst={options.burst}", flush=True)
    device = hid.device()
    device.open_path(row["path"])
    try:
        port = serial.Serial(port=None, baudrate=1000000, timeout=1)
        port.dtr = port.rts = False
        port.port = options.port
        with port:
            port.reset_input_buffer()
            benchmark(device, port, options.rounds, options.reads, options.burst)
    finally:
        device.close()


if __name__ == "__main__":
    main()
