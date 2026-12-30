"""Leaf continuity checks use fresh credentials and preserve saved profiles."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from launcher_smoke import free_udp_port, run_json, start_host, stop_host


def openssl(*args):
    subprocess.run(["openssl", *map(str, args)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main(launcher, host_bin, admin):
    launcher, host_bin, admin = map(os.path.abspath, (launcher, host_bin, admin))
    tmp = Path(tempfile.mkdtemp(prefix="vt-leaf-continuity-"))
    env = dict(os.environ, VULTITAP_LAUNCHER_DIR=str(tmp / "launcher"))
    active = []
    try:
        direct = tmp / "direct"
        host = start_host(host_bin, admin, direct, free_udp_port(), env)
        active.append((host, direct))
        local = [admin, "--socket", str(direct / "control.sock")]
        contact = run_json(local + ["contact"], env=env)["contact"]
        run_json([launcher, "contact-add", contact, "--name", "Direct", "--json"], env=env)
        for _ in range(2):
            token = run_json(local + ["pair-create", "ops"], env=env)["token"]
            paired = run_json([launcher, "pair", token, "--name", "Direct", "--json"], env=env)
            assert paired["slug"] == "direct", paired
        assert len(run_json([launcher, "hosts", "--offline", "--json"], env=env)["hosts"]) == 1
        stop_host(host, admin, direct, env)
        active.clear()

        ca, ca_key = tmp / "ca.crt", tmp / "ca.key"
        # Even a CA with the SAME TLS name must not be confused with its leaves.
        openssl("req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                "-nodes", "-keyout", ca_key, "-out", ca, "-days", "1", "-subj", "/CN=Shared CA",
                "-addext", "subjectAltName=DNS:living.local", "-addext", "basicConstraints=critical,CA:TRUE")
        ext = tmp / "leaf.ext"
        ext.write_text("subjectAltName=DNS:living.local\nbasicConstraints=critical,CA:FALSE\nextendedKeyUsage=serverAuth\n")
        shared_id = None
        ca_env = dict(env, VULTITAP_LAUNCHER_DIR=str(tmp / "ca-launcher"))
        for i in range(2):
            state = tmp / f"ca-host-{i}"
            boot = start_host(host_bin, admin, state, free_udp_port(), env)
            stop_host(boot, admin, state, env)
            conf = state / "host.conf"
            text = conf.read_text()
            if shared_id is None:
                shared_id = re.search(r"^device_id\s*=\s*(.+)$", text, re.M).group(1)
            text = re.sub(r"^device_id\s*=.*$", f"device_id = {shared_id}", text, flags=re.M)
            text = re.sub(r"^trust_path\s*=.*$", f"trust_path = {ca}", text, flags=re.M)
            conf.write_text(text)
            csr = state / "leaf.csr"
            openssl("req", "-new", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                    "-keyout", state / "device.key", "-out", csr, "-subj", "/CN=living.local")
            openssl("x509", "-req", "-in", csr, "-CA", ca, "-CAkey", ca_key, "-CAcreateserial",
                    "-out", state / "device.crt", "-days", "1", "-extfile", ext)
            running = start_host(host_bin, admin, state, free_udp_port(), env)
            active.append((running, state))
            local = [admin, "--socket", str(state / "control.sock")]
            if i == 0:
                contact = run_json(local + ["contact"], env=env)["contact"]
                run_json([launcher, "contact-add", contact, "--name", "CA 0", "--json"], env=ca_env)
            token = run_json(local + ["pair-create", "ops"], env=env)["token"]
            result = run_json([launcher, "pair", token, "--name", f"CA {i}", "--json"],
                              env=ca_env, expect_ok=i == 0)
            if i:
                assert "saved TLS identity" in result["error"], result
                # The original index/profile still selects the first appliance.
                records = run_json([launcher, "hosts", "--offline", "--json"], env=ca_env)["hosts"]
                assert len(records) == 1 and records[0]["name"] == "CA 0", records
        print("Leaf continuity passed: direct contact promotion/re-pair, exact CA contact promotion, and distinct shared-CA leaves.")
    finally:
        for proc, state in reversed(active):
            stop_host(proc, admin, state, env)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
