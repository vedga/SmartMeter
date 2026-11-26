#!/usr/bin/env python3
"""Print the header and sub-elements of a Zigbee OTA image file.

Useful to verify the manufacturer code / image type / file version before
uploading the image to zigbee2mqtt.
"""
import struct
import sys


def main(path):
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 56:
        print("file too short to be an OTA image")
        return 1

    (file_id, hdr_version, hdr_len, field_ctrl, manuf, image, version,
     stack_version, header_string_raw, total) = struct.unpack_from("<IHHHHHIH32sI", data, 0)
    header_string = header_string_raw.split(b"\x00", 1)[0].decode("ascii", "replace")

    print(f"file:            {path}")
    print(f"size:            {len(data)} bytes")
    print(f"file id:         0x{file_id:08X}")
    print(f"header version:  0x{hdr_version:04X}")
    print(f"header length:   {hdr_len}")
    print(f"field control:   0x{field_ctrl:04X}")
    print(f"manufacturer:    0x{manuf:04X} ({manuf})")
    print(f"image type:      0x{image:04X} ({image})")
    print(f"file version:    0x{version:08X} ({version})")
    print(f"stack version:   0x{stack_version:04X}")
    print(f"header string:   \"{header_string}\"")

    offset = hdr_len
    i = 0
    while offset + 6 <= len(data):
        tag_id, length = struct.unpack_from("<HI", data, offset)
        offset += 6
        end = offset + length
        print(f"  sub-element[{i}]: tag_id=0x{tag_id:04X} length={length}")
        offset = end
        i += 1
        if offset >= len(data):
            break

    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: inspect_ota.py <ota-file>", file=sys.stderr)
        sys.exit(2)
    sys.exit(main(sys.argv[1]))
