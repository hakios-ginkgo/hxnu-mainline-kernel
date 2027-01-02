#!/usr/bin/env python3
"""Make a ginkgo boot image from a base fastboot image, replacing its payload entries.

usage:
  ginkgo-mkimg.py OUT BASE_IMAGE CMDLINE [KERNEL] [RAMDISK]

OUT        the boot image to write
BASE_IMAGE a ginkgo boot image with loader.efi/UEFI and the device tree (e.g. ginkgo-mu-ios27.img)
CMDLINE    boot arguments (replaces the base image's cmdline entry)
KERNEL     optional kernel path, or '-' to keep the base image's kernel
RAMDISK    optional APFS ramdisk path, or '-' to keep the base image's ramdisk
"""
import sys
from pathlib import Path


def main(argv):
    if len(argv) not in (4, 5, 6):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    tree = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(tree / "tools"))
    sys.path.insert(0, str(tree / "boot" / "loader"))
    import image

    out, base, cmdline = argv[1:4]
    kernel = argv[4] if len(argv) > 4 and argv[4] != "-" else None
    ramdisk = argv[5] if len(argv) > 5 and argv[5] != "-" else None
    data = Path(base).read_bytes()
    _, payload, _ = image.boot_image_payload(data)
    entries = image.payload_entries(payload)
    new = []
    seen_cmdline = False
    for name, value in entries:
        if name == "cmdline":
            value = cmdline.encode() + b"\0"
            seen_cmdline = True
        elif name == "kernel" and kernel:
            value = Path(kernel).read_bytes()
        elif name == "ramdisk" and ramdisk:
            value = Path(ramdisk).read_bytes()
        new.append((name, value))
    if not seen_cmdline:
        new.append(("cmdline", cmdline.encode() + b"\0"))
    payload = image.payload_pack(new)
    result = image.boot_image_with(data, payload)
    Path(out).write_bytes(result)
    print(f"{out}: {len(result)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
