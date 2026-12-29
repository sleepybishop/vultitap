"""Regression for delivery of a remote owner's final shutdown response."""
import os
from pathlib import Path
import sys
import tempfile
import time

from host_service import write_pattern_catalog
from provision_smoke import pick_port, run_admin, start_host, stop_host, wait_status


def main(host_bin, admin_bin):
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("VULTITAP_")}
    with tempfile.TemporaryDirectory(prefix="vultitap-shutdown-") as tmp:
        root = Path(tmp)
        catalog = write_pattern_catalog(root, host_bin)
        # Repeat with fresh hosts: the final reply must not depend on poll timing.
        for iteration in range(3):
            state = root / str(iteration)
            sock = state / "control.sock"
            local = ["--socket", str(sock)]
            args = ["--service", "--state-dir", str(state), "--catalog", str(catalog),
                    "--port", pick_port(), "--bind", "127.0.0.1",
                    "--tls-name", "testbox.example"]
            host = start_host(host_bin, args, env)
            try:
                for role in ("operator", "owner"):
                    pair = run_admin(admin_bin, local + ["pair-create", role, role], env)
                    profile = state / (role + ".profile")
                    token_file = state / (role + ".vtp")
                    token_file.write_text(pair["token"] + "\n")
                    token_file.chmod(0o600)
                    run_admin(admin_bin, ["pair", str(token_file),
                                          "--profile", str(profile)], env)
                remote = ["--profile", str(state / "operator.profile")]
                denied = run_admin(admin_bin, remote + ["shutdown"], env, expect_ok=False)
                assert denied.get("error") == "owner authorization required", denied
                assert host.poll() is None
                if iteration == 1:
                    run_admin(admin_bin, local + ["select", "quad-pad"], env)
                    wait_status(admin_bin, local, env,
                                lambda s: s["app"] == "quad-pad" and not s["switching"])
                started = time.monotonic()
                owner = ["--profile", str(state / "owner.profile")]
                reply = run_admin(admin_bin, owner + ["shutdown"], env)
                assert reply.get("ok") is True and reply.get("message") == "shutting down", reply
                assert host.wait(timeout=3) == 0
                assert time.monotonic() - started < 4
            finally:
                stop_host(host, admin_bin, sock)
        # Local shutdown still responds and exits without a remote drain.
        state = root / "local"
        args = ["--service", "--state-dir", str(state), "--empty-catalog"]
        host = start_host(host_bin, args, env)
        try:
            local = ["--socket", str(state / "control.sock")]
            reply = run_admin(admin_bin, local + ["shutdown"], env)
            assert reply.get("ok") is True, reply
            assert host.wait(timeout=2) == 0
        finally:
            stop_host(host, admin_bin, state / "control.sock")
    print("shutdown smoke: ok")


if __name__ == "__main__":
    main(*(os.path.abspath(arg) for arg in sys.argv[1:]))
