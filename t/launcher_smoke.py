#!/usr/bin/env python3
"""End-to-end check for Slice C (vultitap launcher: pair, run-on, open, play/watch, members)."""

import base64
import json
import os
import shutil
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


def main(launcher_bin, host_bin, admin_bin, client_bin, helper_bin):
    launcher_bin = os.path.abspath(launcher_bin)
    host_bin = os.path.abspath(host_bin)
    admin_bin = os.path.abspath(admin_bin)
    client_bin = os.path.abspath(client_bin)
    helper_bin = os.path.abspath(helper_bin)

    tmp = Path(tempfile.mkdtemp(prefix="vt-launcher-"))
    state_dir = tmp / "host-state"
    cfg_dir = tmp / "launcher-cfg"
    env = dict(
        os.environ,
        SDL_VIDEODRIVER="dummy",
        SDL_AUDIODRIVER="dummy",
        XDG_CONFIG_HOME=str(tmp / "xdg-cfg"),
        VULTITAP_LAUNCHER_DIR=str(cfg_dir),
    )
    port = free_udp_port()
    host = None
    try:
        # Unlinking a directory fails even when the test runs as root.
        blocked = tmp / "blocked"
        (blocked / "returns" / "room.vtr").mkdir(parents=True)
        index = blocked / "hosts.ini"
        original = "[host.room]\nreturn_file = room.vtr\n"
        index.write_text(original)
        failed = run_json(
            [launcher_bin, "--config-dir", str(blocked), "forget-return", "room", "--json"],
            env=env,
            expect_ok=False,
        )
        assert "could not remove" in failed["error"], failed
        assert index.read_text() == original

        host = start_host(host_bin, admin_bin, state_dir, port, env)
        sock = state_dir / "control.sock"

        # 1. Pair once as operator, save private profile, survive host reboot.
        contact = run_json([admin_bin, "--socket", str(sock), "contact"], env=env)
        run_json([launcher_bin, "contact-add", contact["contact"],
                  "--name", "Living Room", "--json"], env=env)
        pair_res = run_json(
            [admin_bin, "--socket", str(sock), "pair-create", "living-ops"], env=env
        )
        paired = run_json(
            [launcher_bin, "pair", pair_res["token"], "--name", "Living Room", "--json"],
            env=env,
        )
        assert paired["slug"] == "living-room", paired
        assert paired["role"] == "operator", paired
        dev_id = paired["device_id"]
        assert dev_id
        assert (cfg_dir / "hosts.ini").stat().st_mode & 0o777 == 0o600
        paired_profiles = list((cfg_dir / "profiles").iterdir())
        assert len(paired_profiles) == 1
        assert paired_profiles[0].stat().st_mode & 0o777 == 0o600
        run_json([launcher_bin, "forget-contact", "living-room", "--json"], env=env)

        # Before first approval, listing apps succeeds with an empty approved list
        # and stats exposes video_deadline_skips.
        pre_apps = run_json([launcher_bin, "apps", "living-room", "--json"], env=env)
        assert pre_apps["approved"]["apps"] == [], pre_apps
        assert pre_apps["approved"]["observers"] == [], pre_apps
        stats = run_json([admin_bin, "--socket", str(sock), "stats"], env=env)
        assert isinstance(stats.get("video_deadline_skips"), int), stats

        # Malformed approved.ini must remain distinguishable from an absent file.
        (state_dir / "approved.ini").write_text("[app.broken\n")
        bad_apps = run_json(
            [launcher_bin, "apps", "living-room", "--json"], env=env, expect_ok=False
        )
        assert bad_apps.get("error"), bad_apps

        # Owner approves quad-pad (av-v1), dual-card (dual-screen-v1) and bad-app.
        (state_dir / "approved.ini").write_text(
            f"[app.quad-pad]\ntype = helper\nexecutable = {helper_bin}\n"
            "profile = av-v1\nconfig.layout = quad-pad\n\n"
            f"[app.dual-card]\ntype = helper\nexecutable = {helper_bin}\n"
            "profile = dual-screen-v1\nconfig.layout = dual-pad\n\n"
            f"[app.bad-app]\ntype = helper\nexecutable = {helper_bin}\n"
            "config.width = 320\nconfig.height = 224\n"
        )

        second_state = tmp / "second-device"
        second = start_host(host_bin, admin_bin, second_state, free_udp_port(), env)
        try:
            local = [admin_bin, "--socket", str(second_state / "control.sock")]
            second_id = run_json(local + ["status"], env=env)["device_id"]
            token = run_json(local + ["pair-create", "test-operator"], env=env)["token"]
            conflict = run_json(
                [launcher_bin, "pair", token, "--name", "Living Room", "--json"],
                env=env, expect_ok=False,
            )
            assert "another device" in conflict["error"], conflict
            recovery = Path(conflict["error"].split("recovery profile at ", 1)[1])
            assert run_json([admin_bin, "--profile", str(recovery), "status"], env=env)["device_id"] == second_id
            assert run_json([launcher_bin, "status", "living-room", "--json"], env=env)["device_id"] == dev_id
            recovery.unlink()
        finally:
            stop_host(second, admin_bin, second_state, env)

        # A restored host.conf may reuse an ID on a host with its own key.
        conf = second_state / "host.conf"
        conf.write_text(conf.read_text().replace(second_id, dev_id))
        second = start_host(host_bin, admin_bin, second_state, free_udp_port(), env)
        try:
            assert run_json(local + ["status"], env=env)["device_id"] == dev_id
            token = run_json(local + ["pair-create", "clone"], env=env)["token"]
            conflict = run_json(
                [launcher_bin, "pair", token, "--name", "Clone", "--json"],
                env=env, expect_ok=False,
            )
            assert "different saved TLS identity" in conflict["error"], conflict
            assert paired_profiles[0].exists()
            recovery = Path(conflict["error"].split("recovery profile at ", 1)[1])
            assert run_json([admin_bin, "--profile", str(recovery), "status"],
                            env=env)["device_id"] == dev_id
            recovery.unlink()
            assert run_json([launcher_bin, "status", "living-room", "--json"],
                            env=env)["device_id"] == dev_id
        finally:
            stop_host(second, admin_bin, second_state, env)

        hosts = run_json([launcher_bin, "hosts", "--json"], env=env)["hosts"]
        assert len(hosts) == 1 and hosts[0]["online"] and hosts[0]["idle"], hosts
        assert hosts[0]["role"] == "operator" and hosts[0]["device_id"] == dev_id

        # Reboot the host: pairing persists and host stays manageable.
        stop_host(host, admin_bin, state_dir, env)
        host = start_host(host_bin, admin_bin, state_dir, port, env)
        hosts = run_json([launcher_bin, "hosts", "--json"], env=env)["hosts"]
        assert hosts[0]["online"] and hosts[0]["device_id"] == dev_id, hosts

        # 2. Run on...: operator cannot approve new code; deploys approved builds;
        #    reuses active revision; guards displacement; surfaces startup errors.
        unappr = run_json(
            [launcher_bin, "run-on", "living-room", "unknown-app", "--json"],
            env=env,
            expect_ok=False,
        )
        assert "owner approval" in unappr["error"], unappr

        r1 = run_json(
            [launcher_bin, "run-on", "living-room", "quad-pad", "--json"], env=env
        )
        assert r1["deployed"] and not r1["reused_app"] and r1["app"] == "quad-pad", r1
        gen1 = r1["generation"]

        r1_again = run_json(
            [launcher_bin, "run-on", "living-room", "quad-pad", "--json"], env=env
        )
        assert not r1_again["deployed"] and r1_again["reused_app"], r1_again
        assert r1_again["generation"] == gen1

        declined = run_json(
            [launcher_bin, "run-on", "living-room", "dual-card", "--json"],
            env=env,
            expect_ok=False,
        )
        assert declined.get("displaced_declined") is True, declined
        st = run_json([launcher_bin, "status", "living-room", "--json"], env=env)
        assert st["app"] == "quad-pad" and st["generation"] == gen1

        bad = run_json(
            [launcher_bin, "run-on", "living-room", "bad-app", "--replace", "--json"],
            env=env,
            expect_ok=False,
        )
        assert "320x224" in bad["error"] or "startup failed" in bad["error"], bad

        # Recover back to quad-pad.
        rec = run_json(
            [launcher_bin, "run-on", "living-room", "quad-pad", "--json"], env=env
        )
        assert rec["app"] == "quad-pad"

        # 3. Self-join via play / watch (private --invite-fd handoff).
        play_proc = run_cmd(
            [
                launcher_bin,
                "play",
                "living-room",
                "--seat",
                "1",
                "--",
                "--mute",
                "--frames",
                "12",
            ],
            env=env,
        )
        assert "Presented 12 frames" in play_proc.stdout, play_proc.stdout

        watch_proc = run_cmd(
            [
                launcher_bin,
                "watch",
                "living-room",
                "--",
                "--observe",
                "--frames",
                "3",
            ],
            env=env,
        )
        assert '"event":"frame"' in watch_proc.stdout, watch_proc.stdout

        # 4. Single-entry 'open' dispatcher: av-v1 works, missing dual-screen-v1
        #    leaves the single-use invite UNSPENT, and installing a handler works!
        vti = tmp / "watch.vti"
        run_cmd(
            [
                launcher_bin,
                "invite",
                "living-room",
                "watch",
                "quad-pad",
                "--out",
                str(vti),
            ],
            env=env,
        )
        assert vti.stat().st_mode & 0o777 == 0o600
        opened = run_cmd(
            [launcher_bin, "open", str(vti), "--", "--mute", "--frames", "12"],
            env=env,
        )
        assert "Presented 12 frames" in opened.stdout, opened.stdout

        # Deploy dual-card into catalog without switching active app, then issue dual-screen invite.
        run_json(
            [admin_bin, "--socket", str(sock), "deploy-app", "dual-card"], env=env
        )
        dual_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "dual-card", "--json"],
            env=env,
        )
        # Ensure no dual-screen-v1 handler is found on PATH for this check.
        no_handler_env = dict(env, PATH="/usr/bin:/bin")
        missing_handler = run_cmd(
            [launcher_bin, "open", dual_inv["token"]], env=no_handler_env, expect_ok=False
        )
        assert "dual-screen-v1" in missing_handler.stderr, missing_handler.stderr
        # Single-use invite MUST still be pending (unspent)!
        pending = run_json(
            [launcher_bin, "invites", "living-room", "--json"], env=env
        )["invites"]
        assert any(i["id"] == dual_inv["id"] for i in pending), pending

        # Register two handlers for dual-screen-v1 with [defaults] placed
        # BEFORE the [handler.*] sections, selecting the second handler.
        mock_dual_first = tmp / "mock-dual-first"
        mock_dual_first.write_text(
            "#!/usr/bin/env python3\n"
            "print('MOCK_DUAL_FIRST')\n"
        )
        os.chmod(mock_dual_first, 0o755)
        mock_dual = tmp / "mock-dual-client"
        mock_dual.write_text(
            "#!/usr/bin/env python3\n"
            "import os, sys\n"
            "assert all('VT1-' not in a for a in sys.argv), sys.argv\n"
            "i = sys.argv.index('--invite-fd')\n"
            "fd = int(sys.argv[i + 1])\n"
            "tok = os.read(fd, 8192).decode().strip()\n"
            "assert tok.startswith('VT1-'), tok\n"
            "print('MOCK_DUAL_OK', len(tok))\n"
        )
        os.chmod(mock_dual, 0o755)
        (cfg_dir / "handlers.ini").write_text(
            "[defaults]\ndual-screen-v1 = dual-screen-client\n\n"
            f"[handler.dual-screen-first]\nprofile = dual-screen-v1\nexecutable = {mock_dual_first}\n\n"
            f"[handler.dual-screen-client]\nprofile = dual-screen-v1\nexecutable = {mock_dual}\n"
        )
        dual_open = run_cmd([launcher_bin, "open", dual_inv["token"]], env=no_handler_env)
        assert "MOCK_DUAL_OK" in dual_open.stdout, dual_open.stdout

        # Revoke that unspent dual-screen invite via launcher.
        run_json(
            [launcher_bin, "revoke-invite", "living-room", str(dual_inv["id"]), "--json"],
            env=env,
        )
        pending_after = run_json(
            [launcher_bin, "invites", "living-room", "--json"], env=env
        )["invites"]
        assert not any(i["id"] == dual_inv["id"] for i in pending_after), pending_after

        # 5. Participant management: release seat + remove offline member.
        p_inv = run_json(
            [
                launcher_bin,
                "invite",
                "living-room",
                "player",
                "quad-pad",
                "--seat",
                "1",
                "--nick",
                "Alex",
                "--json",
            ],
            env=env,
        )
        guest = subprocess.Popen(
            [client_bin, p_inv["token"], "--seat", "1", "--mute"],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            alex = None
            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline:
                members = run_json(
                    [launcher_bin, "members", "living-room", "--json"], env=env
                )["members"]
                for m in members:
                    if m["name"] == "Alex" and m["seat"] == 1:
                        alex = m
                        break
                if alex:
                    break
                time.sleep(0.1)
            assert alex is not None, "guest did not claim seat 1"
            # Slow local and remote app-message callbacks (>2s seat lease) must
            # complete asynchronously without expiring the active seated client.
            slow_local = subprocess.Popen(
                [admin_bin, "--socket", str(sock), "app-message", "sleep:2300"],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            slow_remote = run_cmd(
                [launcher_bin, "message", "living-room", "sleep:2300"],
                env=env,
            )
            assert slow_remote.stdout.strip() == "slept", slow_remote.stdout
            loc_out, loc_err = slow_local.communicate(timeout=10)
            assert slow_local.returncode == 0, (loc_out, loc_err)
            assert json.loads(loc_out)["reply"] == "slept", loc_out
            members_after_slow = run_json(
                [launcher_bin, "members", "living-room", "--json"], env=env
            )["members"]
            assert any(
                m["id"] == alex["id"] and m["online"] and m["seat"] == 1
                for m in members_after_slow
            ), members_after_slow
            run_json(
                [launcher_bin, "release-seat", "living-room", str(alex["id"]), "--json"],
                env=env,
            )
        finally:
            guest.terminate()
            guest.wait(timeout=5)
        # Wait briefly for disconnect, then remove offline member.
        run_json(
            [launcher_bin, "remove-member", "living-room", str(alex["id"]), "--json"],
            env=env,
        )
        members_after = run_json(
            [launcher_bin, "members", "living-room", "--json"], env=env
        )["members"]
        assert not any(m["id"] == alex["id"] for m in members_after), members_after

        # 6. Slice D: opt-in persistent guest Return across client exit/relaunch,
        #    seat contention, app switch, offline removal, and host reboot.
        ret_inv = run_json(
            [
                launcher_bin,
                "invite",
                "living-room",
                "player",
                "quad-pad",
                "--seat",
                "1",
                "--nick",
                "Jordan",
                "--json",
            ],
            env=env,
        )
        first_join = run_cmd(
            [
                launcher_bin,
                "open",
                ret_inv["token"],
                "--remember",
                "Living Room",
                "--",
                "--seat",
                "1",
                "--mute",
                "--frames",
                "12",
            ],
            env=env,
        )
        assert "Presented 12 frames" in first_join.stdout, first_join.stdout
        ret_file = cfg_dir / "returns" / "living-room.vtr"
        assert ret_file.exists() and (ret_file.stat().st_mode & 0o777) == 0o600
        hosts_with_ret = run_json([launcher_bin, "hosts", "--json"], env=env)["hosts"]
        assert hosts_with_ret[0]["has_profile"] and hosts_with_ret[0]["has_return"], hosts_with_ret
        assert hosts_with_ret[0]["last_app"] == "quad-pad", hosts_with_ret
        assert hosts_with_ret[0]["last_profile"] == "av-v1", hosts_with_ret

        # Replace the VTR1 record with one omitting both optional app hints.
        # The launcher must clear the indexed hints and still allow return.
        record = bytearray(ret_file.read_bytes())
        assert record[:4] == b"VTR1"
        address_len, tls_len, app_len, profile_len = record[15:19]
        app_offset = 54 + address_len + tls_len  # VTR1 header is 54 bytes
        del record[app_offset : app_offset + app_len + profile_len]
        record[17:19] = b"\0\0"
        ret_file.write_bytes(record)
        refreshed = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"][0]
        assert refreshed["has_return"], refreshed
        assert not refreshed["last_app"] and not refreshed["last_profile"], refreshed

        # Locate Jordan's single roster entry.
        members_before = run_json(
            [launcher_bin, "members", "living-room", "--json"], env=env
        )["members"]
        jordans = [m for m in members_before if m["name"] == "Jordan"]
        assert len(jordans) == 1, members_before
        jordan_id = jordans[0]["id"]

        # Return in a brand-new process without any new invite: reuses SAME member_id!
        rejoined = run_cmd(
            [
                launcher_bin,
                "return",
                "living-room",
                "--",
                "--seat",
                "1",
                "--mute",
                "--frames",
                "12",
            ],
            env=env,
        )
        assert "Presented 12 frames" in rejoined.stdout, rejoined.stdout
        members_after_ret = run_json(
            [launcher_bin, "members", "living-room", "--json"], env=env
        )["members"]
        jordans_after = [m for m in members_after_ret if m["name"] == "Jordan"]
        assert len(jordans_after) == 1 and jordans_after[0]["id"] == jordan_id, members_after_ret

        # Remove Jordan while offline: next return MUST fail (exit 3), clear
        # returns/living-room.vtr, and preserve the operator profile!
        run_json(
            [launcher_bin, "remove-member", "living-room", str(jordan_id), "--json"],
            env=env,
        )
        removed_ret = run_cmd(
            [
                launcher_bin,
                "return",
                "living-room",
                "--",
                "--seat",
                "1",
                "--mute",
                "--frames",
                "12",
            ],
            env=env,
            expect_ok=False,
        )
        assert removed_ret.returncode == 3, (removed_ret.returncode, removed_ret.stderr)
        assert not ret_file.exists()
        hosts_post_rm = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"]
        assert len(hosts_post_rm) == 1 and hosts_post_rm[0]["has_profile"]
        assert not hosts_post_rm[0]["has_return"]

        # Watcher return survives exit/relaunch, then ends cleanly across host reboot
        # while operator pairing survives.
        w_inv = run_json(
            [
                launcher_bin,
                "invite",
                "living-room",
                "watch",
                "quad-pad",
                "--nick",
                "Sam",
                "--json",
            ],
            env=env,
        )
        w1 = run_cmd(
            [
                launcher_bin,
                "open",
                w_inv["token"],
                "--remember",
                dev_id,  # existing host alias must reuse the same slug
                "--",
                "--observe",
                "--frames",
                "2",
            ],
            env=env,
        )
        assert '"event":"frame"' in w1.stdout, w1.stdout
        w2 = run_cmd(
            [launcher_bin, "return", "living-room", "--", "--observe", "--frames", "2"],
            env=env,
        )
        assert '"event":"frame"' in w2.stdout, w2.stdout
        sams = [
            m
            for m in run_json([launcher_bin, "members", "living-room", "--json"], env=env)["members"]
            if m["name"] == "Sam"
        ]
        assert len(sams) == 1 and not sams[0]["player"], sams

        # Attaching a nonexistent observer to an already-running app must fail.
        run_json(
            [
                launcher_bin,
                "run-on",
                "living-room",
                "quad-pad",
                "--observer",
                "no-such-observer",
                "--json",
            ],
            env=env,
            expect_ok=False,
        )

        # A distinct label that normalizes to living-room needs a new file.
        # Detached open must still index it immediately.
        original_return = ret_file.stat().st_ino
        d_inv = run_json(
            [
                launcher_bin,
                "invite",
                "living-room",
                "watch",
                "quad-pad",
                "--nick",
                "DetachedGuest",
                "--json",
            ],
            env=env,
        )
        run_cmd(
            [
                launcher_bin,
                "open",
                d_inv["token"],
                "--remember",
                "Living_Room",
                "--detach",
                "--",
                "--observe",
                "--frames",
                "4",
            ],
            env=env,
        )
        det_file = cfg_dir / "returns" / "living-room-2.vtr"
        wait_det = time.monotonic() + 8.0
        while not det_file.exists() and time.monotonic() < wait_det:
            time.sleep(0.05)
        assert det_file.exists(), "detached --remember did not write .vtr"
        assert ret_file.stat().st_ino == original_return
        det_hosts = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"]
        assert any(
            h["slug"] == "living-room-2" and h["has_return"] for h in det_hosts
        ), det_hosts
        assert any(
            h["name"] == "Living Room" and h["has_return"] and h["has_profile"]
            for h in det_hosts
        ), det_hosts
        time.sleep(0.2)
        d_ret = run_cmd(
            [
                launcher_bin,
                "return",
                "living-room-2",
                "--",
                "--observe",
                "--frames",
                "2",
            ],
            env=env,
        )
        assert '"event":"frame"' in d_ret.stdout, d_ret.stdout
        run_json([launcher_bin, "forget-return", "living-room-2", "--json"], env=env)

        # Rejected detached open --remember must NOT create a phantom host/return entry.
        run_cmd(
            [
                launcher_bin,
                "open",
                d_inv["token"],  # already spent above
                "--remember",
                "Ghost Room",
                "--detach",
                "--",
                "--observe",
                "--frames",
                "2",
            ],
            env=env,
        )
        time.sleep(0.5)
        assert not (cfg_dir / "returns" / "ghost-room.vtr").exists()
        ghost_hosts = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"]
        assert not any(h["slug"] == "ghost-room" for h in ghost_hosts), ghost_hosts

        # Concurrent foreground open --remember sessions must preserve both saved hosts.
        c1_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--nick", "ConcA", "--json"],
            env=env,
        )
        c2_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--nick", "ConcB", "--json"],
            env=env,
        )
        proc_a = subprocess.Popen(
            [
                launcher_bin,
                "open",
                c1_inv["token"],
                "--remember",
                "Concurrent A",
                "--",
                "--observe",
                "--frames",
                "5",
            ],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            time.sleep(0.2)
            run_cmd(
                [
                    launcher_bin,
                    "open",
                    c2_inv["token"],
                    "--remember",
                    "Concurrent B",
                    "--",
                    "--observe",
                    "--frames",
                    "1",
                ],
                env=env,
            )
            _, err_a = proc_a.communicate(timeout=10)
            assert proc_a.returncode == 0, (proc_a.returncode, err_a)
        finally:
            if proc_a.poll() is None:
                proc_a.terminate()
                proc_a.wait(timeout=5)
        conc_hosts = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"]
        conc_slugs = {h["slug"]: h for h in conc_hosts}
        assert "concurrent-a" in conc_slugs and conc_slugs["concurrent-a"]["has_return"], conc_hosts
        assert "concurrent-b" in conc_slugs and conc_slugs["concurrent-b"]["has_return"], conc_hosts
        assert conc_slugs["concurrent-a"]["name"] == "Concurrent A", conc_hosts
        assert conc_slugs["concurrent-b"]["name"] == "Concurrent B", conc_hosts
        run_json([launcher_bin, "forget-return", "concurrent-a", "--json"], env=env)
        run_json([launcher_bin, "forget-return", "concurrent-b", "--json"], env=env)

        # Concurrent --remember with colliding slugs (Room A vs Room_A) must keep both.
        s1_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--nick", "RoomA", "--json"],
            env=env,
        )
        s2_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--nick", "Room_A", "--json"],
            env=env,
        )
        proc_s = subprocess.Popen(
            [
                launcher_bin,
                "open",
                s1_inv["token"],
                "--remember",
                "Room A",
                "--",
                "--observe",
                "--frames",
                "5",
            ],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            time.sleep(0.2)
            run_cmd(
                [
                    launcher_bin,
                    "open",
                    s2_inv["token"],
                    "--remember",
                    "Room_A",
                    "--",
                    "--observe",
                    "--frames",
                    "1",
                ],
                env=env,
            )
            _, err_s = proc_s.communicate(timeout=10)
            assert proc_s.returncode == 0, (proc_s.returncode, err_s)
        finally:
            if proc_s.poll() is None:
                proc_s.terminate()
                proc_s.wait(timeout=5)
        col_hosts = run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"]
        col_slugs = {h["slug"]: h for h in col_hosts}
        assert "room-a" in col_slugs and col_slugs["room-a"]["has_return"], col_hosts
        assert "room-a-2" in col_slugs and col_slugs["room-a-2"]["has_return"], col_hosts
        col_names = {col_slugs["room-a"]["name"], col_slugs["room-a-2"]["name"]}
        assert col_names == {"Room A", "Room_A"}, col_hosts
        run_json([launcher_bin, "forget-return", "room-a", "--json"], env=env)
        run_json([launcher_bin, "forget-return", "room-a-2", "--json"], env=env)

        # Malformed, tampered-TLS, revoked, and raced single-use VT1 invites.
        # A pre-existing empty --remember file passed directly must not be deleted on failure.
        user_empty = tmp / "user-empty.vtr"
        user_empty.write_bytes(b"")
        bad_file = tmp / "bad.vti"
        bad_file.write_text("VT2-abcd")
        failed_keep = run_cmd(
            [
                client_bin,
                "--invite-file",
                str(bad_file),
                "--remember",
                str(user_empty),
                "--frames",
                "2",
            ],
            env=env,
            expect_ok=False,
        )
        assert "VT1 invite" in failed_keep.stderr, failed_keep.stderr
        assert user_empty.exists(), "client deleted pre-existing empty --remember file"

        for bad_tok in ("VT2-abcd", "VT1-!", "VT1-" + "A" * 7000):
            bad_file = tmp / "bad.vti"
            bad_file.write_text(bad_tok)
            failed = run_cmd(
                [client_bin, "--invite-file", str(bad_file), "--frames", "2"],
                env=env,
                expect_ok=False,
            )
            assert "VT1 invite" in failed.stderr, failed.stderr

        # Tampered TLS name inside an otherwise valid VT1 token must fail TLS.
        tls_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--json"],
            env=env,
        )
        raw = bytearray(
            base64.urlsafe_b64decode(
                tls_inv["token"][4:] + "=" * (-len(tls_inv["token"][4:]) % 4)
            )
        )
        tls_off = 39 + raw[2]
        raw[tls_off : tls_off + raw[3]] = b"wrong.host.x"[: raw[3]]
        bad_tls_tok = "VT1-" + base64.urlsafe_b64encode(raw).decode().rstrip("=")
        bad_tls = run_cmd(
            [client_bin, bad_tls_tok, "--mute", "--frames", "2"],
            env=env,
            expect_ok=False,
        )
        assert "QLINQ connected" not in bad_tls.stdout, bad_tls.stdout

        # Revoked invite is rejected by the live host.
        run_json(
            [launcher_bin, "revoke-invite", "living-room", str(tls_inv["id"]), "--json"],
            env=env,
        )
        rev_res = run_cmd(
            [client_bin, tls_inv["token"], "--mute", "--frames", "2"],
            env=env,
            expect_ok=False,
        )
        assert "expired, revoked, or already used" in rev_res.stderr, rev_res.stderr

        # Concurrent race on a single-use VT1 token admits exactly one client.
        race_inv = run_json(
            [launcher_bin, "invite", "living-room", "watch", "quad-pad", "--json"],
            env=env,
        )
        race_cmd = [client_bin, race_inv["token"], "--mute", "--frames", "6"]
        with subprocess.Popen(
            race_cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        ) as pa, subprocess.Popen(
            race_cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        ) as pb:
            outs = [pa.communicate(timeout=15), pb.communicate(timeout=15)]
            assert sorted((pa.returncode, pb.returncode)) == [0, 1], outs
            assert sum("Presented 6 frames" in o for o, _ in outs) == 1, outs
            assert sum(
                "expired, revoked, or already used" in e for _, e in outs
            ) == 1, outs

        # Reboot host: operator pairing survives, guest return is rejected & cleared!
        stop_host(host, admin_bin, state_dir, env)
        host = start_host(host_bin, admin_bin, state_dir, port, env)
        run_json([launcher_bin, "status", "living-room", "--json"], env=env)
        reboot_ret = run_cmd(
            [launcher_bin, "return", "living-room", "--", "--observe", "--frames", "2"],
            env=env,
            expect_ok=False,
        )
        assert reboot_ret.returncode == 3, (reboot_ret.returncode, reboot_ret.stderr)
        assert not ret_file.exists()

        # Operator cannot shut down host, but can stop-app cleanly.
        run_json(
            [launcher_bin, "shutdown", "living-room", "--json"],
            env=env,
            expect_ok=False,
        )
        run_json([launcher_bin, "stop", "living-room", "--json"], env=env)
        st_stopped = run_json(
            [launcher_bin, "status", "living-room", "--json"], env=env
        )
        assert st_stopped["idle"], st_stopped

        # Forget host removes stored management profile cleanly.
        run_json([launcher_bin, "forget", "living-room", "--json"], env=env)
        assert not list((cfg_dir / "profiles").iterdir())
        assert run_json([launcher_bin, "hosts", "--offline", "--json"], env=env)["hosts"] == []

        print(
            "Launcher smoke passed: pair once across reboot, run-on approval/reuse/"
            "displacement/error handling, self-join via --invite-fd, single-entry "
            "profile dispatch with unspent-invite preservation, guest Return across "
            "relaunch/removal/reboot, and member/invite controls."
        )
    finally:
        stop_host(host, admin_bin, state_dir, env)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if len(sys.argv) != 6:
        sys.exit(
            "usage: launcher_smoke.py <vultitap> <vultitap-host> <vultitap-admin> "
            "<vultitap-client> <vultitap-test-app>"
        )
    main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5])
