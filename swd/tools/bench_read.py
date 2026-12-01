"""Measure uncached, read-only MEM-AP throughput using pyOCD in attach mode."""
import argparse
import hashlib
import logging
import statistics
import struct
import time

from pyocd.core.helpers import ConnectHelper


def number(text):
    return int(text, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", default="SF57PTM0001")
    parser.add_argument("--clock", type=number, default=1_000_000)
    parser.add_argument("--address", type=number, default=0x08000000)
    parser.add_argument("--bytes", type=number, default=4096)
    parser.add_argument("--passes", type=int, default=10)
    parser.add_argument("--sha256", help="expected SHA-256 of this range (defaults to the first pass)")
    parser.add_argument("--single-packet", action="store_true",
                        help="limit pyOCD to one outstanding command to measure the effect of pipelining")
    args = parser.parse_args()
    if args.bytes <= 0 or args.bytes % 4 or args.address % 4:
        parser.error("use a word-aligned address and a positive byte count divisible by four")
    if args.address < 0 or args.address + args.bytes > 2**32 or args.passes < 1 or args.clock <= 0:
        parser.error("use a 32-bit address range, a positive pass count, and a positive clock")
    if args.sha256 and (len(args.sha256) != 64 or any(c not in "0123456789abcdefABCDEF" for c in args.sha256)):
        parser.error("the SHA-256 must contain 64 hexadecimal characters")
    logging.basicConfig(level=logging.WARNING)
    options = {"connect_mode": "attach", "auto_unlock": False, "resume_on_disconnect": False}
    if args.single_packet:
        options["cmsis_dap.limit_packets"] = True
    session = ConnectHelper.session_with_chosen_probe(
        unique_id=args.probe, blocking=False, target_override="cortex_m", frequency=args.clock,
        options=options,
    )
    if session is None:
        parser.error("probe not found")
    expected = args.sha256.lower() if args.sha256 else None
    durations = []
    mismatches = 0
    print(f"requested_SWCLK={args.clock} Hz address=0x{args.address:08x} bytes={args.bytes} passes={args.passes}", flush=True)
    if args.single_packet:
        print("CMSIS-DAP host window=1", flush=True)
    failed = False
    try:
        with session:
            core = session.target.selected_core
            ap = core.ap
            cpuid = ap.read32(0xe000ed00)
            if cpuid != 0x412fc230:
                raise RuntimeError(f"unexpected Air32 CPUID 0x{cpuid:08x}")
            print(f"CPUID=0x{cpuid:08x} core={core.get_state().name}", flush=True)
            for i in range(1, args.passes + 1):
                start = time.perf_counter()
                words = ap.read_memory_block32(args.address, args.bytes // 4)
                session.probe.flush()
                elapsed = time.perf_counter() - start
                if len(words) != args.bytes // 4:
                    raise RuntimeError(f"pass {i}: short read of {len(words)} words")
                digest = hashlib.sha256(struct.pack(f"<{len(words)}I", *words)).hexdigest()
                if expected is None:
                    expected = digest
                ok = digest == expected
                mismatches += not ok
                durations.append(elapsed)
                print(f"pass={i} seconds={elapsed:.6f} sha256={digest} match={int(ok)}", flush=True)
    except RuntimeError as error:
        failed = True
        print(f"error={type(error).__name__}: {error}", flush=True)
    print(f"completed={len(durations)}/{args.passes} mismatches={mismatches} errors={int(failed)}", end=" ")
    if not durations:
        print("bytes=0 KiB/s=n/a", flush=True)
        return 1
    total = sum(durations)
    print(f"bytes={args.bytes * len(durations)} seconds={total:.6f} "
          f"KiB/s={args.bytes * len(durations) / 1024 / total:.3f} "
          f"median_ms={1000 * statistics.median(durations):.2f} "
          f"min_ms={1000 * min(durations):.2f} max_ms={1000 * max(durations):.2f}", flush=True)
    return int(failed or bool(mismatches))


if __name__ == "__main__":
    raise SystemExit(main())
