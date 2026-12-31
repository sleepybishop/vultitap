#!/usr/bin/env python3
"""End-to-end check for Slice E (opt-in isolated join requests & VTC1 host contacts)."""

import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_cmd(cmd, env=None, expect_ok=True, timeout=25):
    proc = subprocess.run(
        cmd,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if expect_ok:
        assert proc.returncode == 0, (cmd, proc.stdout, proc.stderr)
    else:
        assert proc.returncode != 0, (cmd, proc.stdout, proc.stderr)
    return proc


def run_json(cmd, env=None, expect_ok=True, timeout=25):
    proc = run_cmd(cmd, env=env, expect_ok=expect_ok, timeout=timeout)
    data = json.loads(proc.stdout)
    assert bool(data.get("ok")) is expect_ok, data
    return data


def start_host(host_bin, admin_bin, state_dir, port, env):
    proc = subprocess.Popen(
        [
            host_bin,
            "--state-dir",
            str(state_dir),
            "--port",
            str(port),
            "--bind",
            "127.0.0.1",
            "--advertise",
            "127.0.0.1",
            "--tls-name",
            "living.local",
        ],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    sock = state_dir / "control.sock"
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise RuntimeError(f"host exited early: {out}\n{err}")
        if sock.exists():
            res = subprocess.run(
                [admin_bin, "--socket", str(sock), "status"],
                env=env,
                capture_output=True,
                text=True,
                timeout=3,
            )
            if res.returncode == 0:
                return proc
        time.sleep(0.05)
    proc.terminate()
    raise RuntimeError("timed out waiting for host")


def stop_host(proc, admin_bin, state_dir, env):
    if proc and proc.poll() is None:
        sock = state_dir / "control.sock"
        if sock.exists():
            subprocess.run(
                [admin_bin, "--socket", str(sock), "shutdown"],
                env=env,
                capture_output=True,
                text=True,
                timeout=5,
            )
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=5)


def wait_for_pending_line(proc, timeout=8.0):
    """Read stderr until the launcher prints the matching request code."""
    deadline = time.monotonic() + timeout
    lines = []
    while time.monotonic() < deadline:
        line = proc.stderr.readline()
        if not line:
            if proc.poll() is not None:
                break
            time.sleep(0.02)
            continue
        lines.append(line)
        m = re.search(r"request #(\d+), code (\d{3}-\d{3})", line)
        if m:
            return int(m.group(1)), m.group(2), "".join(lines)
    raise RuntimeError(f"did not see pending request code; stderr={''.join(lines)!r}")


def wait_for_join_request(launcher_bin, host_slug, req_id, env, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        res = run_json([launcher_bin, "join-requests", host_slug, "--json"], env=env)
        for r in res.get("requests", []):
            if r.get("id") == req_id:
                return r
        time.sleep(0.05)
    raise RuntimeError(f"request #{req_id} not visible on operator side")


def main(launcher_bin, host_bin, admin_bin, client_bin, helper_bin):
    launcher_bin = os.path.abspath(launcher_bin)
    host_bin = os.path.abspath(host_bin)
    admin_bin = os.path.abspath(admin_bin)
    client_bin = os.path.abspath(client_bin)
    helper_bin = os.path.abspath(helper_bin)

    tmp = Path(tempfile.mkdtemp(prefix="vt-joinreq-"))
    state_dir = tmp / "host-state"
    op_cfg_1 = tmp / "op1-cfg"
    op_cfg_2 = tmp / "op2-cfg"
    guest_cfg = tmp / "guest-cfg"

    base_env = dict(
        os.environ,
        SDL_VIDEODRIVER="dummy",
        SDL_AUDIODRIVER="dummy",
        XDG_CONFIG_HOME=str(tmp / "xdg-cfg"),
    )
    op1_env = dict(base_env, VULTITAP_LAUNCHER_DIR=str(op_cfg_1))
    op2_env = dict(base_env, VULTITAP_LAUNCHER_DIR=str(op_cfg_2))
    guest_env = dict(base_env, VULTITAP_LAUNCHER_DIR=str(guest_cfg))

    host_proc = None
    ttl_host_proc = None
    try:
        port = free_udp_port()
        host_proc = start_host(host_bin, admin_bin, state_dir, port, base_env)

        # Owner approves two helper apps so operators can launch and switch them
        (state_dir / "approved.ini").write_text(
            f"[app.demo-game]\ntype = helper\nexecutable = {helper_bin}\n"
            "profile = av-v1\nconfig.layout = quad-pad\n\n"
            f"[app.demo-game-2]\ntype = helper\nexecutable = {helper_bin}\n"
            "profile = av-v1\nconfig.layout = quad-pad\n"
        )

        # Pair two separate operators so we can test competing operator resolution
        for op_env, op_name in [(op1_env, "op1"), (op2_env, "op2")]:
            pair_res = run_json(
                [admin_bin, "--socket", str(state_dir / "control.sock"),
                 "pair-create", op_name],
                env=base_env,
            )
            pair_token = pair_res["token"]
            assert pair_token.startswith("VTA1-"), pair_token
            run_json(
                [launcher_bin, "pair", pair_token, "--name", "Living Room", "--json"],
                env=op_env,
            )

        # 1. Join requests are OFF by default
        st = run_json([launcher_bin, "status", "living-room", "--json"], env=op1_env)
        assert st.get("join_requests") is False, st
        assert st.get("join_port") == 0, st

        # Contact while disabled reports join_requests=false, join_port=0, and cannot request-join
        c_off = run_json(
            [launcher_bin, "contact", "living-room", "--json"], env=op1_env
        )
        assert c_off.get("join_requests") is False and c_off.get("join_port") == 0, c_off
        r_off = run_cmd(
            [launcher_bin, "request-join", c_off["contact"], "--watch", "--client", client_bin],
            env=guest_env,
            expect_ok=False,
        )
        assert "no join-request port" in r_off.stderr.lower(), r_off.stderr

        # Start an app on the host so approved guests have a session to join
        run_json(
            [launcher_bin, "run-on", "living-room", "demo-game", "--json"],
            env=op1_env,
        )

        # 2. Enable opt-in join requests on an explicit port and export VTC1 contact
        join_port = free_udp_port()
        while join_port == port:
            join_port = free_udp_port()
        en = run_json(
            [launcher_bin, "join-requests", "living-room", "on",
             str(join_port), "--json"],
            env=op1_env,
        )
        assert en.get("join_requests") is True, en
        assert en.get("join_port") == join_port, en

        st = run_json([launcher_bin, "status", "living-room", "--json"], env=op1_env)
        assert st.get("join_requests") is True, st
        assert st.get("join_port") == join_port, st

        contact_file = tmp / "living.vtc"
        c_res = run_json(
            [launcher_bin, "contact", "living-room", "--out", str(contact_file), "--json"],
            env=op1_env,
        )
        contact_text = c_res["contact"]
        assert contact_text.startswith("VTC1-"), contact_text
        assert contact_file.exists() and contact_file.read_text().strip() == contact_text
        # VTC1 contact must NOT be usable as an invite or pairing token
        assert not contact_text.startswith("VT1-") and not contact_text.startswith("VTA1-")

        # Guest saves the public host contact cleanly in its own store (no profile, no return)
        add_res = run_json(
            [launcher_bin, "contact-add", str(contact_file), "--name", "Living Room", "--json"],
            env=guest_env,
        )
        assert add_res["slug"] == "living-room", add_res
        g_hosts = run_json([launcher_bin, "hosts", "--json"], env=guest_env)
        assert len(g_hosts["hosts"]) == 1, g_hosts
        assert g_hosts["hosts"][0]["has_contact"] is True
        assert g_hosts["hosts"][0]["has_profile"] is False
        assert g_hosts["hosts"][0]["has_return"] is False

        # 3. Matching code + operator approve (player) + competing operator rejection
        req_proc = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--play",
                "--name",
                "Alex",
                "--client",
                client_bin,
                "--remember",
                "--",
                "--seat",
                "1",
                "--mute",
                "--frames",
                "12",
            ],
            env=guest_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        req_id, guest_code, _ = wait_for_pending_line(req_proc)
        op_req = wait_for_join_request(launcher_bin, "living-room", req_id, op1_env)
        assert op_req["code"] == guest_code, (op_req, guest_code)
        assert op_req["name"] == "Alex", op_req
        assert op_req["want_player"] is True, op_req

        # Before approval, guest must have NO admitted members on the session
        pre_members = run_json(
            [launcher_bin, "members", "living-room", "--json"], env=op1_env
        )
        assert all(m.get("nick") != "Alex" for m in pre_members.get("members", [])), pre_members

        # Operator 1 approves as player; operator 2 trying to resolve same ID must fail
        ap1 = run_json(
            [launcher_bin, "approve", "living-room", str(req_id), "player", "--json"],
            env=op1_env,
        )
        assert ap1.get("player") is True, ap1
        ap2 = run_json(
            [launcher_bin, "approve", "living-room", str(req_id), "watch", "--json"],
            env=op2_env,
            expect_ok=False,
        )
        assert "already" in ap2.get("error", "").lower() or "not found" in ap2.get("error", "").lower(), ap2

        out, err = req_proc.communicate(timeout=20)
        assert req_proc.returncode == 0, (req_proc.returncode, out, err)
        assert "Claimed seat 1" in out, (out, err)
        assert "Presented 12 frames" in out, (out, err)

        # Because Alex passed --remember, guest store now has BOTH contact and return
        g_hosts = run_json([launcher_bin, "hosts", "--json"], env=guest_env)
        assert g_hosts["hosts"][0]["has_contact"] is True, g_hosts
        assert g_hosts["hosts"][0]["has_return"] is True, g_hosts

        # 4. Operator downgrades --play request to --watch (cannot claim seat)
        watch_req = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--play",
                "--name",
                "Sam",
                "--client",
                client_bin,
                "--",
                "--seat",
                "1",
                "--mute",
                "--frames",
                "8",
            ],
            env=guest_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        w_id, w_code, _ = wait_for_pending_line(watch_req)
        op_w = wait_for_join_request(launcher_bin, "living-room", w_id, op1_env)
        assert op_w["code"] == w_code
        ap_w = run_json(
            [launcher_bin, "approve", "living-room", str(w_id), "watch", "--json"],
            env=op1_env,
        )
        assert ap_w.get("player") is False, ap_w
        out, err = watch_req.communicate(timeout=20)
        assert watch_req.returncode == 0, (watch_req.returncode, out, err)
        assert "Claimed seat" not in out, (out, err)
        assert "Presented 8 frames" in out, (out, err)

        # 5. Decline path
        dec_proc = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--watch",
                "--name",
                "Declined Guest",
                "--client",
                client_bin,
            ],
            env=guest_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        d_id, d_code, _ = wait_for_pending_line(dec_proc)
        op_d = wait_for_join_request(launcher_bin, "living-room", d_id, op1_env)
        assert op_d["code"] == d_code
        run_json(
            [launcher_bin, "decline", "living-room", str(d_id), "--json"],
            env=op1_env,
        )
        out, err = dec_proc.communicate(timeout=10)
        assert dec_proc.returncode != 0, (out, err)
        assert "declined" in err.lower(), (out, err)

        # 6. Requester cancel path (SIGINT)
        can_proc = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--watch",
                "--name",
                "Cancel Guest",
                "--client",
                client_bin,
            ],
            env=guest_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        c_id, _, _ = wait_for_pending_line(can_proc)
        wait_for_join_request(launcher_bin, "living-room", c_id, op1_env)
        can_proc.send_signal(signal.SIGINT)
        out, err = can_proc.communicate(timeout=10)
        assert can_proc.returncode != 0, (out, err)
        assert "cancel" in err.lower(), (out, err)

        # Cancelled request disappears from operator list
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            jr = run_json([launcher_bin, "join-requests", "living-room", "--json"], env=op1_env)
            if all(r.get("id") != c_id for r in jr.get("requests", [])):
                break
            time.sleep(0.05)
        assert all(r.get("id") != c_id for r in jr.get("requests", [])), jr

        # 7. App switch invalidates pending requests
        sw_proc = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--watch",
                "--name",
                "Switch Guest",
                "--client",
                client_bin,
            ],
            env=guest_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        sw_id, _, _ = wait_for_pending_line(sw_proc)
        wait_for_join_request(launcher_bin, "living-room", sw_id, op1_env)
        run_json(
            [
                launcher_bin,
                "run-on",
                "living-room",
                "demo-game-2",
                "--replace",
                "--json",
            ],
            env=op1_env,
        )
        jr = run_json([launcher_bin, "join-requests", "living-room", "--json"], env=op1_env)
        assert jr.get("requests", []) == [], jr
        # Old request ID can no longer be approved and waiting guest exits cleanly
        run_json(
            [launcher_bin, "approve", "living-room", str(sw_id), "watch", "--json"],
            env=op1_env,
            expect_ok=False,
        )
        out, err = sw_proc.communicate(timeout=5)
        assert sw_proc.returncode != 0, (out, err)
        assert "expired" in err.lower(), (out, err)

        # 7b. Removing an earlier contact while request-join --remember waits for
        # approval must not shift the target host label onto a neighbor contact.
        alias_env = dict(base_env, VULTITAP_LAUNCHER_DIR=str(tmp / "alias-guest-cfg"))
        run_json([launcher_bin, "contact-add", contact_text, "--name", "AAA First", "--json"], env=alias_env)
        run_json([launcher_bin, "contact-add", contact_text, "--name", "BBB Target", "--json"], env=alias_env)
        run_json([launcher_bin, "contact-add", contact_text, "--name", "CCC Neighbor", "--json"], env=alias_env)
        alias_proc = subprocess.Popen(
            [
                launcher_bin,
                "request-join",
                "bbb-target",
                "--watch",
                "--name",
                "AliasGuest",
                "--client",
                client_bin,
                "--remember",
                "--",
                "--observe",
                "--frames",
                "1",
            ],
            env=alias_env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            a_req_id, _, _ = wait_for_pending_line(alias_proc)
            wait_for_join_request(launcher_bin, "living-room", a_req_id, op1_env)
            # Delete AAA First before approval so store.entries[] shifts in place
            run_json([launcher_bin, "forget-contact", "aaa-first", "--json"], env=alias_env)
            run_json([launcher_bin, "approve", "living-room", str(a_req_id), "watch", "--json"], env=op1_env)
            a_out, a_err = alias_proc.communicate(timeout=20)
            assert alias_proc.returncode == 0, (alias_proc.returncode, a_out, a_err)
        finally:
            if alias_proc.poll() is None:
                alias_proc.terminate()
                alias_proc.wait(timeout=5)
        alias_hosts = {
            h["slug"]: h
            for h in run_json([launcher_bin, "hosts", "--offline", "--json"], env=alias_env)["hosts"]
        }
        assert alias_hosts["bbb-target"]["has_return"] is True, alias_hosts
        assert alias_hosts["ccc-neighbor"]["has_return"] is False, alias_hosts
        assert not (tmp / "alias-guest-cfg" / "returns" / "ccc-neighbor.vtr").exists()

        # 8. Disable join requests -> clears listener, off after reboot
        off = run_json(
            [launcher_bin, "join-requests", "living-room", "off", "--json"],
            env=op1_env,
        )
        assert off.get("join_requests") is False, off
        assert off.get("join_port") == 0, off

        # Request while disabled must fail cleanly
        fail_req = run_cmd(
            [
                launcher_bin,
                "request-join",
                "living-room",
                "--watch",
                "--timeout",
                "2",
                "--client",
                client_bin,
            ],
            env=guest_env,
            expect_ok=False,
            timeout=10,
        )
        assert fail_req.returncode != 0

        # Enable again, then restart host -> must come back OFF by default
        run_json(
            [launcher_bin, "join-requests", "living-room", "on",
             str(join_port), "--json"],
            env=op1_env,
        )
        stop_host(host_proc, admin_bin, state_dir, base_env)
        host_proc = start_host(host_bin, admin_bin, state_dir, port, base_env)
        st = run_json([launcher_bin, "status", "living-room", "--json"], env=op1_env)
        assert st.get("join_requests") is False, st
        assert st.get("join_port") == 0, st

        # 9. Forget contact leaves return record untouched (strictly separated)
        run_json(
            [launcher_bin, "forget-contact", "living-room", "--json"],
            env=guest_env,
        )
        g_hosts = run_json([launcher_bin, "hosts", "--json"], env=guest_env)
        assert len(g_hosts["hosts"]) == 1, g_hosts
        assert g_hosts["hosts"][0]["has_contact"] is False, g_hosts
        assert g_hosts["hosts"][0]["has_return"] is True, g_hosts

        # 10. Server-side request timeout (short TTL host)
        ttl_state = tmp / "ttl-host-state"
        ttl_port = free_udp_port()
        ttl_join_port = free_udp_port()
        while ttl_join_port == ttl_port:
            ttl_join_port = free_udp_port()
        ttl_env = dict(base_env, VULTITAP_JOIN_REQUEST_TTL_MS="600")
        ttl_host_proc = start_host(host_bin, admin_bin, ttl_state, ttl_port, ttl_env)
        run_cmd(
            [admin_bin, "--socket", str(ttl_state / "control.sock"),
             "join-requests", "on", str(ttl_join_port)],
            env=ttl_env,
        )
        c_out = run_cmd(
            [admin_bin, "--socket", str(ttl_state / "control.sock"), "contact"],
            env=ttl_env,
        )
        ttl_contact = json.loads(c_out.stdout)["contact"]
        exp_res = run_cmd(
            [
                launcher_bin,
                "request-join",
                ttl_contact,
                "--watch",
                "--name",
                "Timeout Guest",
                "--timeout",
                "5",
                "--client",
                client_bin,
            ],
            env=guest_env,
            expect_ok=False,
            timeout=10,
        )
        assert "expired" in exp_res.stderr.lower(), (exp_res.stdout, exp_res.stderr)

        print("join-request smoke ok")
    finally:
        stop_host(ttl_host_proc, admin_bin, tmp / "ttl-host-state", base_env)
        stop_host(host_proc, admin_bin, state_dir, base_env)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if len(sys.argv) != 6:
        print(
            f"usage: {sys.argv[0]} <launcher> <host> <admin> <client> <helper>",
            file=sys.stderr,
        )
        sys.exit(2)
    main(*sys.argv[1:])
