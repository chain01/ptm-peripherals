"""Check CMSIS-DAP bulk framing and response order on the connected 57LCD and Air32."""
import argparse
import struct

import usb.core
import usb.util


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", default="SF57PTM0001")
    parser.add_argument("--clock", type=int, default=20_000_000, help="requested SWCLK in Hz")
    args = parser.parse_args()
    if not 0 < args.clock < 2**32:
        parser.error("clock must be a positive 32-bit frequency")
    dev = usb.core.find(idVendor=0x38f4, idProduct=0xffff, serial_number=args.probe)
    if dev is None:
        parser.error("probe not found")
    intf = dev.get_active_configuration()[(0, 0)]
    out_ep = intf[0]
    in_ep = intf[1]
    packet_bytes = 512
    usb_bytes = out_ep.wMaxPacketSize

    def send(data):
        if out_ep.write(data, timeout=3000) != len(data):
            raise RuntimeError("short bulk OUT transfer")
        if len(data) < packet_bytes and len(data) % usb_bytes == 0:
            out_ep.write(b"", timeout=3000)

    def receive():
        return bytes(in_ep.read(packet_bytes, timeout=3000))

    def command(data):
        send(data)
        return receive()

    def check(data, expected):
        reply = command(data)
        if reply != expected:
            raise RuntimeError(f"DAP command 0x{data[0]:02x} returned {reply.hex()}")

    try:
        if usb_bytes != 64 or in_ep.wMaxPacketSize != 64:
            raise RuntimeError("expected 64-byte Full-Speed bulk endpoints")
        # The first two short logical requests end exactly on a USB boundary.
        for size, info_id, expected in [(64, 0xff, b"\x00\x02\x00\x02"),
                                        (128, 0xfe, b"\x00\x01\x04"),
                                        (512, 0xff, b"\x00\x02\x00\x02")]:
            check(bytes([0, info_id]).ljust(size, b"\x00"), expected)
        check(b"\x02\x01", b"\x02\x01")  # DAP_Connect(SWD)
        check(b"\x11" + struct.pack("<I", args.clock), b"\x11\x00")
        check(b"\x13\x00", b"\x13\x00")
        check(bytes([4, 8, 64, 0, 0, 0]), b"\x04\x00")
        select_swd = b"\xff" * 7 + b"\x9e\xe7" + b"\xff" * 7 + b"\x00"
        check(bytes([0x12, len(select_swd) * 8]) + select_swd, b"\x12\x00")

        # Split the 32 DPIDR bits at every boundary. This exercises short
        # reads and the final delayed sample before PTM changes direction.
        dpidr = 0x2ba01477
        for first in range(1, 33):
            widths = [first, 32 - first] if first < 32 else [32]
            request = bytes([0x1d, 4 + len(widths), 8, 0xa5, 0x84])
            request += bytes(0x80 | width for width in widths) + bytes([0x82, 8, 0])
            reply = command(request)
            length = 4 + sum((width + 7) // 8 for width in widths)
            if len(reply) != length or reply[:2] != b"\x1d\x00" or (reply[2] >> 1) & 7 != 1:
                raise RuntimeError(f"invalid DPIDR sequence or ACK at bit {first}: {reply.hex()}")
            value = 0
            pos = 3
            shift = 0
            for width in widths:
                end = pos + (width + 7) // 8
                value |= (int.from_bytes(reply[pos:end], "little") & ((1 << width) - 1)) << shift
                pos = end
                shift += width
            if value != dpidr or reply[pos] & 1 != dpidr.bit_count() % 2:
                raise RuntimeError(f"incorrect DPIDR or parity at bit {first}: {reply.hex()}")

        counts = [15, 127, 31, 1]  # IN lengths 64, 512, 128 and 8 bytes.
        for _ in range(96):
            for count in counts:
                send(bytes([6, 0, count, 0, 2]))  # DAP_TransferBlock, read DP DPIDR
            for count in counts:
                expected = bytes([6, count, 0, 1]) + struct.pack("<I", 0x2ba01477) * count
                reply = receive()
                if reply != expected:
                    raise RuntimeError(f"incorrect DPIDR block for {count} words, received {len(reply)} bytes")
            counts.append(counts.pop(0))
        print(f"SWCLK request {args.clock} Hz, 32 DPIDR split positions, 384 ordered responses, "
              "64/128/512-byte bulk boundaries passed")
    finally:
        try:
            command(b"\x03")  # DAP_Disconnect
        finally:
            usb.util.dispose_resources(dev)


if __name__ == "__main__":
    main()
