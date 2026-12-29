"""Manage an isolated loopback host from the smoke tests."""

from contextlib import contextmanager
import os
from pathlib import Path
import subprocess

from provision_smoke import run_admin, start_host, stop_host, wait_status


def loopback_env():
    # Keep the listener independent of any configured device or network.
    return {k: v for k, v in os.environ.items() if not k.startswith("VULTITAP_")}


def loopback_identity(path):
    cert, key = path / "host.crt", path / "host.key"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
         "-subj", "/CN=Vultitap loopback", "-addext", "subjectAltName=IP:127.0.0.1",
         "-keyout", key, "-out", cert],
        check=True, capture_output=True,
    )
    return cert, key


def pattern_binary(host_binary):
    return str(Path(host_binary).resolve().with_name("vultitap-test-app"))


def write_pattern_catalog(path, host_binary, *extra_ids, name="pattern-catalog.ini"):
    helper = pattern_binary(host_binary)
    ids = ("quad-pad", *extra_ids)
    blocks = [
        f"[app.{app_id}]\ntype = helper\nexecutable = {helper}\nconfig.layout = quad-pad\n"
        for app_id in ids
    ]
    cat = Path(path) / name
    cat.write_text("\n".join(blocks))
    return cat


@contextmanager
def running_host(host_binary, path, args, env):
    """Run with closed stdin. Wait for each managed app switch to complete."""
    admin_binary = str(Path(host_binary).resolve().with_name("vultitap-admin"))
    sock = Path(path) / "control.sock"
    local = ["--socket", str(sock)]

    def admin(*command, ok=True):
        reply = run_admin(admin_binary, local + list(command), env, expect_ok=ok)
        if ok and command[0] == "select" and reply["pending"]:
            live = wait_status(admin_binary, local, env, lambda s: not s["switching"])
            assert live["app"] == reply["app"] and live["generation"] == reply["generation"], live
        return reply

    host = start_host(host_binary, [*args, "--control-socket", str(sock)], env)
    try:
        yield admin
        admin("shutdown")
        assert host.wait(timeout=5) == 0, host.stderr.read()
    finally:
        stop_host(host, admin_binary, sock)


def issue_invite(admin, file_path, role="watch", app="quad-pad", seat=None, *options):
    """Save the single-use token privately and return the ID for revocation."""
    hint = [str(seat)] if seat is not None else []
    reply = admin("invite", role, app, *hint, *options)
    assert reply["token"].startswith("VT1-")
    fd = os.open(file_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w") as invite:
        invite.write(reply["token"] + "\n")
    return reply["id"]
