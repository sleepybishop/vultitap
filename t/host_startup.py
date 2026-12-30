"""Check unattended startup, app selection and local owner control."""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

from host_service import write_pattern_catalog
from provision_smoke import run_admin, start_host, stop_host


def main(host_bin, admin_bin):
    # Never inherit a developer's device or network settings.
    env = {k: v for k, v in os.environ.items() if not k.startswith("VULTITAP_")}

    def startup(*args, ok=False):
        result = subprocess.run([host_bin, *args], env=env, stdin=subprocess.DEVNULL,
                                capture_output=True, text=True, timeout=5)
        assert (result.returncode == 0) == ok, (args, result.stdout, result.stderr)
        return result.stdout if ok else result.stderr

    help_text = startup("--help", ok=True)
    assert help_text.startswith("usage: vultitap-host [") and "--select <id>" in help_text
    assert "--no-tui" not in help_text
    startup("--bogus")
    startup("--no-tui")
    startup("--select", "missing")

    with tempfile.TemporaryDirectory(prefix="vt-start-") as tmp:
        root = Path(tmp)
        catalog = write_pattern_catalog(root, host_bin, "alt-pad")
        sock = root / "control.sock"
        args = ["--control-socket", str(sock), "--catalog", str(catalog)]

        # A lost connection or oversized binary frame must fail cleanly.
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
            server.settimeout(5)
            server.bind(str(sock))
            server.listen()
            pad = "a" * 16374
            exact = (
                b"\x82\xa2ok\xc3\xa1p\xda"
                + len(pad).to_bytes(2, "big")
                + pad.encode("ascii")
            )
            assert len(exact) == 16384
            for response, error in (
                ((5).to_bytes(4, "big") + b"\x81\xa2ok", "incomplete reply"),
                (len(exact).to_bytes(4, "big") + exact, None),
                ((16385).to_bytes(4, "big"), "exceeded buffer"),
            ):
                with subprocess.Popen([admin_bin, "--socket", str(sock), "status"],
                                      env=env, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True) as admin:
                    with server.accept()[0] as conn:
                        conn.settimeout(5)
                        assert conn.recv(8, socket.MSG_WAITALL) == b"\x01status\n"
                        conn.sendall(response)
                    out, err = admin.communicate(timeout=5)
                    if error:
                        assert admin.returncode and not out and error in err, (out, err)
                    else:
                        assert not admin.returncode, (out, err)
                        assert json.loads(out) == {"ok": True, "p": pad}, out
        sock.unlink()

        def command(*cmd, ok=True):
            return run_admin(admin_bin, ["--socket", str(sock), *cmd], env, expect_ok=ok)

        def check_active(app, generation):
            status = command("status")
            assert (status["app"], status["generation"]) == (app, generation), status
            entries = command("list")["apps"]
            assert [entry["id"] for entry in entries] == ["quad-pad", "alt-pad"]
            assert [entry["id"] for entry in entries if entry["active"]] == ([app] if app else [])

        # Inherited input must neither control nor stop a default host. The
        # shared file offset also detects reads that silently discard input.
        with tempfile.TemporaryFile(buffering=0) as inherited:
            inherited.write(b"select alt-pad\nstop\n")
            inherited.seek(0)
            proc = start_host(host_bin, args + ["--select", "quad-pad"], env, stdin=inherited)
            try:
                check_active("quad-pad", 1)
                assert command("select", "missing", ok=False)["error"] == "unknown app"
                check_active("quad-pad", 1)
                command("select", "alt-pad")
                check_active("alt-pad", 2)
                command("shutdown")
                assert proc.wait(timeout=3) == 0
                assert inherited.tell() == 0
            finally:
                stop_host(proc, admin_bin, sock)

        # EOF must be harmless too. With an owner socket a bad startup app
        # leaves the service available for inspection and recovery.
        for extra in ([], ["--select", "missing"]):
            proc = start_host(host_bin, args + extra, env)
            try:
                check_active("", 0)
                if extra:
                    failed = command("status")["selection"]
                    assert failed["app"] == "missing" and failed["result"] == "unknown", failed
                command("select", "alt-pad")
                check_active("alt-pad", 1)
                command("select", "quad-pad")
                check_active("quad-pad", 2)
                command("shutdown")
                assert proc.wait(timeout=3) == 0
            finally:
                stop_host(proc, admin_bin, sock)

        # A failed startup must preserve existing files.
        sock.write_text("keep-socket-file")
        assert "control socket" in startup(*args)
        assert sock.read_text() == "keep-socket-file"

        state = root / "device"
        conf = state / "host.conf"
        conf.mkdir(parents=True)
        assert "host.conf" in startup("--state-dir", state)
        assert conf.is_dir()
        if os.geteuid() != 0:
            conf.rmdir()
            saved = "device_id = deadbeefdeadbeefdeadbeefdeadbeef\n"
            conf.write_text(saved)
            conf.chmod(0)
            try:
                assert "could not read host profile" in startup("--state-dir", state)
            finally:
                conf.chmod(0o600)
            assert conf.read_text() == saved

    print("Headless host startup, owner control and startup errors passed.")


if __name__ == "__main__":
    main(*sys.argv[1:])
