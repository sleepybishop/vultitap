#!/usr/bin/env python3
"""Copy a VT1 invite locally, or render the same private token as a QR SVG."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess


def copy_invite(token):
    wayland = os.environ.get("WAYLAND_DISPLAY")
    if wayland and shutil.which("wl-copy"):
        command = ["wl-copy", "--type", "text/plain"]
    elif os.environ.get("DISPLAY") and shutil.which("xclip"):
        command = ["xclip", "-in", "-selection", "clipboard"]
    else:
        raise SystemExit("Copy requires wl-copy on Wayland or xclip on X11.")
    subprocess.run(command, input=token.encode("ascii"), stdout=subprocess.DEVNULL, check=True)


def write_qr(token, path):
    try:
        import qrcode
        from qrcode.exceptions import DataOverflowError
        from qrcode.image.svg import SvgPathFillImage
    except ImportError:
        raise SystemExit("QR export requires the Python qrcode package.") from None
    qr = qrcode.QRCode(error_correction=qrcode.constants.ERROR_CORRECT_L, border=4)
    qr.add_data(token)
    try:
        qr.make(fit=True)
    except DataOverflowError:
        raise SystemExit("This invite is too large for a single QR code. Use Copy Invite.") from None
    image = qr.make_image(image_factory=SvgPathFillImage)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        output = os.fdopen(fd, "wb")
    except BaseException:
        os.close(fd)
        path.unlink(missing_ok=True)
        raise
    try:
        with output:
            image.save(output)
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("invite", type=Path)
    parser.add_argument("--copy", action="store_true", help="copy the token to the local clipboard")
    parser.add_argument("--qr", type=Path, help="write a new private SVG file")
    options = parser.parse_args()
    if not (options.copy or options.qr):
        parser.error("choose --copy or --qr")
    try:
        with options.invite.open("rb") as source:
            token = source.read(8192).rstrip(b"\r\n").decode("ascii")
            if source.read(1) or not re.fullmatch(r"VT1-[A-Za-z0-9_-]+", token):
                raise SystemExit("Invalid VT1 invite file.")
        if options.qr:
            write_qr(token, options.qr)
            print(f"QR saved to {options.qr}")
        if options.copy:
            copy_invite(token)
            print("Invite copied")
    except (OSError, UnicodeError, subprocess.CalledProcessError):
        raise SystemExit("Could not read or share the invite.") from None


if __name__ == "__main__":
    main()
