#!/usr/bin/env python3
"""Save a private VT1 invite, copy it locally or render it as a QR SVG."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def read_invite(path):
    if path == Path("-"):
        data = sys.stdin.buffer.read(16385)
        if len(data) > 16384:
            raise SystemExit("Invite reply too large.")
        try:
            reply = json.loads(data)
        except (ValueError, RecursionError):
            raise SystemExit("Expected an invite reply from vultitap-admin.") from None
        if not isinstance(reply, dict) or reply.get("ok") is not True:
            raise SystemExit("Invite creation failed.")
        token = reply.get("token")
    else:
        with path.open("rb") as source:
            data = source.read(8193)
            if len(data) > 8192:
                raise SystemExit("Invite file too large.")
            token = data.decode("ascii").rstrip("\r\n")
    if not isinstance(token, str) or len(token) > 8192 or not re.fullmatch(r"VT1-[A-Za-z0-9_-]+", token):
        raise SystemExit("Invalid VT1 invite.")
    return token


@contextmanager
def private_output(path):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "wb", closefd=False) as output:
            yield output
    except BaseException:
        path.unlink(missing_ok=True)
        raise
    finally:
        os.close(fd)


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
    with private_output(path) as output:
        image.save(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("invite", type=Path, help="VT1 file or - for vultitap-admin JSON on stdin")
    parser.add_argument("--save", type=Path, help="write a new private VT1 file")
    parser.add_argument("--copy", action="store_true", help="copy the token to the local clipboard")
    parser.add_argument("--qr", type=Path, help="write a new private SVG file")
    options = parser.parse_args()
    if not (options.save or options.copy or options.qr):
        parser.error("choose --save, --copy or --qr")
    try:
        token = read_invite(options.invite)
        if options.save:
            with private_output(options.save) as output:
                output.write((token + "\n").encode("ascii"))
            print(f"Invite saved to {options.save}")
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
