"""Check host provisioning, admin pairing, local display and UDS v2 streams."""

import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time


def pick_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return str(s.getsockname()[1])


def run_admin(admin_bin, args, env, expect_ok=True):
    res = subprocess.run(
        [admin_bin] + args, env=env, capture_output=True, text=True, timeout=15
    )
    if expect_ok:
        assert res.returncode == 0, f"admin failed ({args}): {res.stdout}{res.stderr}"
    else:
        assert res.returncode != 0, f"admin unexpectedly succeeded ({args}): {res.stdout}"
    line = res.stdout.strip().splitlines()[-1] if res.stdout.strip() else "{}"
    return json.loads(line) if line.startswith("{") else {"raw": line}


def wait_status(admin_bin, conn_args, env, predicate, timeout=10.0):
    deadline = time.monotonic() + timeout
    last = {}
    while time.monotonic() < deadline:
        last = run_admin(admin_bin, conn_args + ["status"], env)
        if predicate(last):
            return last
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for host status: {last!r}")


def start_host(host_bin, args, env, *, stdin=subprocess.DEVNULL):
    proc = subprocess.Popen(
        [host_bin] + args,
        env=env,
        stdin=stdin,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    seen = []
    while True:
        line = proc.stdout.readline()
        if not line:
            err = proc.stderr.read()
            raise AssertionError(
                f"host exited before ready: seen={seen!r} err={err!r}"
            )
        seen.append(line)
        if line.startswith("ready "):
            return proc


def stop_host(proc, admin_bin, sock):
    if proc.poll() is None:
        try:
            subprocess.run(
                [admin_bin, "--socket", str(sock), "shutdown"],
                capture_output=True,
                text=True,
                timeout=5,
            )
        except Exception:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=5)


def check_local_service(host_bin, admin_bin, client_bin, root, env):
    """The local socket must be usable even without a configured listener."""
    pattern_bin = str(Path(host_bin).resolve().with_name("vultitap-test-app"))
    state = root / "local-only"
    sock = state / "control.sock"
    base = ["--state-dir", str(state)]
    local = ["--socket", str(sock)]

    def command(*args, ok=True):
        return run_admin(admin_bin, local + list(args), env, expect_ok=ok)

    proc = start_host(host_bin, base, env)
    try:
        status = command("status")
        assert status["idle"] and status["checkpoint_result"] == "none"
        command("save-state", str(root / "idle.state"), ok=False)
        assert command("status")["checkpoint_result"] == "failed"
        assert not command("list")["apps"]
        command("deploy-app", "first", f"helper:{pattern_bin}", "config.layout=quad-pad")
        command("deploy-app", "second", f"helper:{pattern_bin}", "config.layout=quad-pad")
        command("catalog-rollback")
        staged = root / "staged.ini"
        staged.write_text(
            f"[app.later]\ntype = helper\nexecutable = {pattern_bin}\n"
            "config.layout = quad-pad\n"
        )
        command("catalog-stage", str(staged))
        command("deploy-app", "other", f"helper:{pattern_bin}", ok=False)
        command("deploy-observer", "viewer", client_bin, ok=False)
        assert command("status")["has_staged"]
        assert [app["id"] for app in command("list")["apps"]] == ["first"]
        command("catalog-discard")
        assert not command("status")["has_staged"]
        # Pipelined commands in one write must all receive JSON replies.
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(5.0)
            s.connect(str(sock))
            s.sendall(b"status\nlist\n")
            buf = b""
            while buf.count(b"\n") < 2:
                chunk = s.recv(4096)
                assert chunk
                buf += chunk
            lines = buf.decode().splitlines()
            assert len(lines) == 2
            assert json.loads(lines[0])["ok"] is True
            assert json.loads(lines[1])["ok"] is True
        # A misspelled or truncated option must not overwrite a deployment.
        before_revision = command("status")["catalog_revision"]
        command("deploy-app", "first", f"helper:{pattern_bin}", "profle=demo", ok=False)
        command("deploy-observer", "viewer", client_bin, "arg=--mute", ok=False)
        command("deploy-app", "first", f"helper:{pattern_bin}",
                *(f"config.k{i}=v" for i in range(30)), ok=False)
        command("deploy-app", "badprof", f"helper:{pattern_bin}", "profile=bad/prof", ok=False)
        command("deploy-app", "badcfg", f"helper:{pattern_bin}", "config.noequals", ok=False)
        command("status\nshutdown", ok=False)
        assert command("status")["catalog_revision"] == before_revision
        # Serialized lines of 1023 bytes survive reload; 1024 must fail
        # without publishing either a revision or a new persisted file.
        command("deploy-app", "line-boundary", f"helper:{pattern_bin}",
                "config.test=" + "x" * (1023 - len("config.test=")))
        command("catalog-reload", str(state / "catalog.ini"))
        before_file = (state / "catalog.ini").read_bytes()
        before_revision = command("status")["catalog_revision"]
        command("deploy-app", "line-boundary", f"helper:{pattern_bin}",
                "config.test=" + "x" * (1024 - len("config.test=")), ok=False)
        assert (state / "catalog.ini").read_bytes() == before_file
        assert command("status")["catalog_revision"] == before_revision
        command("remove-app", "line-boundary")

        # remove-app, remove-observer, and default-app commands.
        command("deploy-observer", "temp-obs", client_bin)
        command("remove-observer", "temp-obs")
        command("deploy-app", "temp-app", f"helper:{pattern_bin}")
        command("default-app", "temp-app")
        command("default-app", "none")
        command("remove-app", "temp-app")
        assert [app["id"] for app in command("list")["apps"]] == ["first"]
        # Write + search permits rename, but opening the directory for fsync
        # also requires read access. Privileged test users can bypass this.
        mode = state.stat().st_mode & 0o777
        state.chmod(0o300)
        try:
            if not os.access(state, os.R_OK):
                reply = command("deploy-app", "published", f"helper:{pattern_bin}", ok=False)
                assert "directory sync failed" in reply["error"], reply
                assert "published" in {app["id"] for app in command("list")["apps"]}
                assert "[app.published]" in (state / "catalog.ini").read_text()
        finally:
            state.chmod(mode)
        if any(app["id"] == "published" for app in command("list")["apps"]):
            command("remove-app", "published")
        # Staging a helper must not create its save_dir until activated.
        staged_helper = root / "staged-helper.ini"
        staged_helper.write_text(
            f"[app.ghost]\ntype = helper\nexecutable = {client_bin}\n"
        )
        command("catalog-stage", str(staged_helper))
        assert not (state / "saves" / "ghost").exists()
        command("catalog-discard")
        assert not (state / "saves" / "ghost").exists()
        command("shutdown")
        assert proc.wait(timeout=3) == 0
    finally:
        stop_host(proc, admin_bin, sock)

    # The startup checks must leave an inherited device profile alone.
    saved_profile = (state / "host.conf").read_bytes()
    subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("host_startup.py")),
                    host_bin, admin_bin],
                   env=dict(env, VULTITAP_STATE_DIR=str(state)),
                   check=True, timeout=15, capture_output=True, text=True)
    assert (state / "host.conf").read_bytes() == saved_profile

    # Relocating state_dir works because default paths are derived rather than frozen.
    relocated = root / "local-relocated"
    state.rename(relocated)
    state = relocated
    sock = state / "control.sock"
    base = ["--state-dir", str(state)]
    local = ["--socket", str(sock)]

    # Reject inconsistent listeners before any device identity is persisted.
    for name, extra in [
        ("wildcard", ["--port", pick_port(), "--bind", "0.0.0.0"]),
        ("local-wildcard", ["--bind", "0.0.0.0"]),
        ("broadcast", ["--port", pick_port(), "--advertise", "255.255.255.255"]),
        ("bad-advertise", ["--port", pick_port(), "--advertise", "0.0.0.0"]),
        ("ipv6-advertise", ["--port", pick_port(), "--advertise", "::1"]),
        ("bad-multicast", ["--port", pick_port(), "--multicast-group", "127.0.0.1"]),
        ("long-name", ["--port", pick_port(), "--tls-name", "a" * 254]),
        ("mixed", ["--listen-invites", pick_port(), "absent.crt", "absent.key", "absent.crt"]),
    ]:
        invalid_state = root / ("invalid-" + name)
        # --listen-invites is a positional prefix.
        args = (extra + ["--state-dir", str(invalid_state)]
                if name == "mixed" else
                ["--state-dir", str(invalid_state)] + extra)
        result = subprocess.run([host_bin] + args, env=env,
                                capture_output=True, text=True, timeout=5)
        assert result.returncode != 0, (name, result.stdout, result.stderr)
        assert not (invalid_state / "host.conf").exists()
        assert not (invalid_state / "device.crt").exists()
        assert not (invalid_state / "device.key").exists()
    # Partial TLS restores must fail without replacing the surviving identity.
    for surviving in ["device.key", "device.crt"]:
        partial = root / ("partial-" + surviving)
        partial.mkdir()
        original = b"preserve existing identity\n"
        (partial / surviving).write_bytes(original)
        result = subprocess.run(
            [host_bin, "--state-dir", str(partial), "--port", pick_port()],
            env=env, capture_output=True, text=True, timeout=5)
        assert result.returncode != 0, (result.stdout, result.stderr)
        assert (partial / surviving).read_bytes() == original
        other = "device.crt" if surviving == "device.key" else "device.key"
        assert not (partial / other).exists()
    for args in [
        ["--port", pick_port()],
        ["--listen-invites", pick_port(), "absent.crt", "absent.key", "absent.crt",
         "--port", pick_port()],
    ]:
        result = subprocess.run([host_bin] + args, env=env,
                                capture_output=True, text=True, timeout=5)
        assert result.returncode != 0

    # Invalid --tls-name must be rejected before creating device.crt.
    bad_tls_dir = root / "bad-tls"
    bad_tls = subprocess.run(
        [host_bin, "--state-dir", str(bad_tls_dir), "--port", pick_port(),
         "--tls-name", "bad,DNS:evil.com"],
        env=env, capture_output=True, text=True, timeout=5,
    )
    assert bad_tls.returncode != 0 and not (bad_tls_dir / "device.crt").exists()

    proc = start_host(host_bin, base, env)
    try:
        assert [app["id"] for app in command("list")["apps"]] == ["first"]
        command("select", "first")
        assert command("status")["app"] == "first"
        command("stop-app")
        # Force rename failure even when the suite runs as root.
        catalog = state / "catalog.ini"
        saved = state / "saved.ini"
        catalog.rename(saved)
        catalog.mkdir()
        try:
            command("deploy-app", "lost", f"helper:{pattern_bin}", ok=False)
            assert not command("status")["has_staged"]
            # A failed reload must neither create a stage nor replace one.
            command("catalog-reload", str(saved), ok=False)
            assert not command("status")["has_staged"]
            command("catalog-stage", str(staged))
            command("catalog-reload", str(saved), ok=False)
            assert command("status")["has_staged"]
            assert [app["id"] for app in command("list")["apps"]] == ["first"]
        finally:
            catalog.rmdir()
            saved.rename(catalog)
        command("catalog-activate")
        assert [app["id"] for app in command("list")["apps"]] == ["later"]
        command("catalog-rollback")
        assert [app["id"] for app in command("list")["apps"]] == ["first"]
    finally:
        stop_host(proc, admin_bin, sock)

    # Losing an optional viewer between boots must not take down the app or block later deploys.
    catalog.write_text(
        f"[observer.stale]\nexecutable = {root / 'absent-viewer'}\n"
        f"[app.first]\ntype = helper\nexecutable = {pattern_bin}\n"
        "config.layout = quad-pad\nobserver = stale\n"
    )
    proc = start_host(host_bin, base + ["--no-local-display"], env)
    try:
        command("select", "first")
        assert command("status")["app"] == "first"
        command("deploy-app", "second", f"helper:{pattern_bin}", "config.layout=quad-pad")
        command("deploy-observer", "newbad", str(root / "still-absent"), ok=False)
    finally:
        stop_host(proc, admin_bin, sock)


def check_catalog_recovery(host_bin, admin_bin, helper, root, env):
    pattern_bin = str(Path(host_bin).resolve().with_name("vultitap-test-app"))
    state = root / "before"
    installed = root / "installed"
    installed.symlink_to(helper)
    custom = root / "custom"
    custom.mkdir()

    def command(*args, ok=True):
        return run_admin(admin_bin, ["--socket", str(state / "control.sock"), *args], env, ok)

    def boot(*args):
        return start_host(host_bin, ["--state-dir", str(state), *args], env)

    host = boot()
    try:
        command("deploy-app", "good", f"helper:{pattern_bin}", "config.layout=quad-pad")
        command("deploy-app", "external", f"helper:{installed}")
        command("default-app", "external")
        command("deploy-app", "explicit", f"helper:{helper}", f"save_dir={custom}")
        catalog = (state / "catalog.ini").read_text()
        assert str(state / "saves") not in catalog and str(custom) in catalog
        # This empty directory should be recreated at the new root on boot.
        (state / "saves" / "external").rmdir()
    finally:
        stop_host(host, admin_bin, state / "control.sock")

    moved = root / "after"
    state.rename(moved)
    state = moved
    installed.unlink()
    host = boot()
    try:
        failed = command("status")
        assert failed["idle"] and failed["selection"]["app"] == "external"
        assert failed["selection"]["result"] == "invalid"
        assert failed["selection"]["error"] and str(root) not in str(failed["selection"])
        command("default-app", "none")
        assert (state / "saves" / "external").is_dir()
        assert not (root / "before").exists()
        assert not command("status")["has_previous"]
        command("catalog-rollback", ok=False)
        assert {a["id"]: a["available"] for a in command("list")["apps"]} == {
            "good": True, "external": False, "explicit": True,
        }
        command("select", "good")
        gen = command("status")["generation"]
        command("select", "external", ok=False)
        assert command("status")["generation"] == gen
        assert command("status")["app"] == "good"
        command("deploy-app", "other", f"helper:{pattern_bin}", "config.layout=quad-pad")
        command("deploy-app", "newbad", f"helper:{installed}", ok=False)
        command("deploy-app", "directory", f"helper:{root}", ok=False)
        installed.symlink_to(helper)
        assert all(a["available"] for a in command("list")["apps"])
    finally:
        stop_host(host, admin_bin, state / "control.sock")

    host = boot()
    try:
        assert {a["id"] for a in command("list")["apps"]} == {
            "good", "explicit", "other", "external",
        }
        assert not command("status")["has_previous"]
    finally:
        stop_host(host, admin_bin, state / "control.sock")

    # A failed parse must not turn a subsequent deploy into a catalog reset.
    path = state / "catalog.ini"
    saved = path.read_text()
    path.write_text("[app.invalid\n")
    host = boot()
    try:
        assert command("status")["catalog_recovery_required"]
        command("deploy-app", "other", f"helper:{pattern_bin}", ok=False)
        assert path.read_text() == "[app.invalid\n"
        path.write_text(saved)
        command("catalog-reload")
        status = command("status")
        assert not status["catalog_recovery_required"] and not status["has_previous"]
        assert len(command("list")["apps"]) == 4
    finally:
        stop_host(host, admin_bin, state / "control.sock")


def check_exclusive_display_handoff(host_bin, admin_bin, root, env):
    """Simulate a KMS/DRM exclusive display where only one process may hold the device lock."""
    drm_lock = root / "drm.lock"
    drm_log = root / "drm.log"
    release = root / "release"
    mock_disp = root / "mock_drm_display.py"
    mock_disp.write_text(
        "#!/usr/bin/env python3\n"
        "import fcntl, os, signal, sys, time\n"
        f"lock_path = {str(drm_lock)!r}\n"
        f"log_path = {str(drm_log)!r}\n"
        "stop = False\n"
        "def on_sig(s, f):\n"
        "    global stop\n"
        "    stop = True\n"
        "signal.signal(signal.SIGTERM, on_sig)\n"
        "signal.signal(signal.SIGINT, on_sig)\n"
        "fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)\n"
        "try:\n"
        "    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
        "except BlockingIOError:\n"
        "    sys.exit(2)\n"
        "tag = 'waiting' if '--waiting-screen' in sys.argv else sys.argv[-1]\n"
        "with open(log_path, 'a') as lf:\n"
        "    lf.write(tag + '\\n')\n"
        "ready_fd = os.environ.get('VULTITAP_READY_FD')\n"
        "if ready_fd:\n"
        "    os.write(int(ready_fd), b'READY\\n')\n"
        "    os.close(int(ready_fd))\n"
        "while not stop:\n"
        "    time.sleep(0.01)\n"
        f"while tag == 'obs-a' and not os.path.exists({str(release)!r}):\n"
        "    time.sleep(0.005)\n"
        "time.sleep(0.04)\n"
        "os.close(fd)\n"
    )
    mock_disp.chmod(0o755)
    state = root / "exclusive-drm"
    sock = state / "control.sock"
    port = pick_port()
    excl_env = dict(env, VULTITAP_DISPLAY_EXCLUSIVE="1")
    proc = start_host(
        host_bin,
        [
            "--state-dir",
            str(state),
            "--port",
            port,
            "--local-display",
            "--waiting-bin",
            str(mock_disp),
        ],
        excl_env,
    )
    try:
        local = ["--socket", str(sock)]
        st = wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["display_state"] == "waiting" and s["waiting_pid"] > 0,
        )
        wait_pid = st["waiting_pid"]
        # Calling observer-stop while already in waiting must not kill the waiting screen.
        run_admin(admin_bin, local + ["observer-stop"], excl_env)
        st2 = run_admin(admin_bin, local + ["status"], excl_env)
        assert st2["display_state"] == "waiting" and st2["waiting_pid"] == wait_pid

        run_admin(
            admin_bin,
            local + ["deploy-observer", "obs-a", str(mock_disp), "args=obs-a"],
            excl_env,
        )
        run_admin(
            admin_bin,
            local + ["deploy-observer", "obs-b", str(mock_disp), "args=obs-b"],
            excl_env,
        )
        pattern_bin = str(Path(host_bin).resolve().with_name("vultitap-test-app"))
        run_admin(
            admin_bin,
            local + ["deploy-app", "app-a", f"helper:{pattern_bin}", "config.layout=quad-pad", "observer=obs-a"],
            excl_env,
        )
        run_admin(
            admin_bin,
            local + ["deploy-app", "app-b", f"helper:{pattern_bin}", "config.layout=quad-pad", "observer=obs-b"],
            excl_env,
        )
        # Select app-a -> waiting releases DRM lock -> obs-a acquires it.
        run_admin(admin_bin, local + ["select", "app-a"], excl_env)
        st = wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["display_state"] == "active"
            and s["observer"] == "obs-a"
            and s["waiting_pid"] < 0,
        )
        # Live swap obs-a -> obs-b releases DRM lock directly without spawning waiting in between.
        before_waits = drm_log.read_text().splitlines().count("waiting")
        run_admin(admin_bin, local + ["observer-attach", "obs-b"], excl_env)
        # The old mock holds the exclusive lock until this control round trip.
        # A blocking handoff would have to kill it before returning.
        pending = run_admin(admin_bin, local + ["status"], excl_env)
        assert pending["display_state"] == "starting" and pending["observer_pid"] < 0, pending
        os.kill(st["observer_pid"], 0)
        release.touch()
        st = wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["display_state"] == "active"
            and s["observer"] == "obs-b"
            and s["waiting_pid"] < 0,
        )
        assert drm_log.read_text().splitlines().count("waiting") == before_waits
        obs_pid = st["observer_pid"]
        # App switch app-a -> app-b hands off cleanly to obs-b without DRM contention.
        run_admin(admin_bin, local + ["select", "app-b"], excl_env)
        st = wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: not s["switching"]
            and s["app"] == "app-b"
            and s["display_state"] == "active"
            and s["observer"] == "obs-b",
        )
        # Crash observer -> waiting screen re-acquires DRM lock cleanly.
        os.kill(st["observer_pid"], signal.SIGKILL)
        wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["display_state"] == "waiting"
            and s["waiting_pid"] > 0
            and s["observer_crash_count"] >= 1,
        )
        # Reattach obs-a then stop-app -> waiting screen returns cleanly.
        run_admin(admin_bin, local + ["observer-attach", "obs-a"], excl_env)
        wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["display_state"] == "active" and s["observer"] == "obs-a",
        )
        run_admin(admin_bin, local + ["stop-app"], excl_env)
        wait_status(
            admin_bin,
            local,
            excl_env,
            lambda s: s["idle"] and s["display_state"] == "waiting" and s["waiting_pid"] > 0,
        )
        assert obs_pid > 0
    finally:
        stop_host(proc, admin_bin, sock)

    # Inline selection can fail before or after retiring the active app.
    inline = dict(excl_env, VULTITAP_APP_THREAD="0")
    proc = start_host(host_bin, ["--state-dir", str(state)], inline)
    try:
        run_admin(
            admin_bin,
            local + ["deploy-app", "broken", f"helper:{pattern_bin}", "config.layout=invalid"],
            inline,
        )
        selected = run_admin(admin_bin, local + ["select", "app-b"], inline)
        assert not selected["pending"]
        active = wait_status(
            admin_bin,
            local,
            inline,
            lambda s: s["display_state"] == "active" and s["observer"] == "obs-b",
        )
        run_admin(admin_bin, local + ["select", "missing"], inline, expect_ok=False)
        st = run_admin(admin_bin, local + ["status"], inline)
        assert st["app"] == "app-b" and st["observer_pid"] == active["observer_pid"], st
        run_admin(admin_bin, local + ["select", "broken"], inline, expect_ok=False)
        st = wait_status(
            admin_bin,
            local,
            inline,
            lambda s: s["idle"] and s["display_state"] == "waiting" and s["waiting_pid"] > 0,
        )
        assert st["observer_pid"] < 0 and st["selection"]["result"] == "failed", st
    finally:
        stop_host(proc, admin_bin, sock)


def main(host_bin, admin_bin, client_bin, stream_helper):
    host_bin = os.path.abspath(host_bin)
    admin_bin = os.path.abspath(admin_bin)
    client_bin = os.path.abspath(client_bin)
    stream_helper = os.path.abspath(stream_helper)

    env = dict(
        os.environ,
        SDL_VIDEO_DRIVER="dummy",
        SDL_AUDIO_DRIVER="dummy",
    )

    env.pop("VULTITAP_STATE_DIR", None)
    with tempfile.TemporaryDirectory(prefix="vultitap-prov-") as tmp:
        root = Path(tmp)
        check_local_service(host_bin, admin_bin, client_bin, root, env)
        check_catalog_recovery(host_bin, admin_bin, stream_helper, root, env)
        check_exclusive_display_handoff(host_bin, admin_bin, root, env)
        state_dir = root / "state"
        sock = state_dir / "control.sock"
        admin_profile = root / "operator.profile"
        admin2_profile = root / "operator2.profile"
        port = pick_port()

        # 1. Boot idle in service mode with closed stdin, empty catalog, and local display.
        host_args = [
            "--state-dir",
            str(state_dir),
            "--port",
            port,
            "--tls-name",
            "testbox.example",
            "--local-display",
            "--waiting-bin",
            client_bin,
        ]
        host = start_host(host_bin, host_args, env)
        try:
            st = wait_status(
                admin_bin,
                ["--socket", str(sock)],
                env,
                lambda s: s["idle"] and s["display_state"] == "waiting" and s["waiting_pid"] > 0,
            )
            device_id = st["device_id"]
            assert len(device_id) == 32, st
            assert (state_dir / "device.crt").exists() and (state_dir / "device.key").exists()

            # 2. Pair two remote operators over QLINQ; verify single-use token cannot be reused.
            pair1 = run_admin(admin_bin, ["--socket", str(sock), "pair-create", "ops1"], env)
            assert pair1["token"].startswith("VTA1-"), pair1
            # A failed profile write must be detected before the one-time pairing.
            local = ["--socket", str(sock)]
            remote = ["--profile", str(admin_profile)]
            run_admin(admin_bin, ["pair", pair1["token"], "--profile",
                      str(root / "missing" / "ops.profile")], env, expect_ok=False)
            assert not run_admin(admin_bin, local + ["operators"], env)["operators"]
            # Failed operator-store commit must preserve the token and existing profile.
            store = state_dir / "operators.conf"
            store.mkdir()
            admin_profile.write_text("existing profile")
            try:
                run_admin(admin_bin, ["pair", pair1["token"]] + remote, env, expect_ok=False)
                assert not run_admin(admin_bin, local + ["operators"], env)["operators"]
                assert admin_profile.read_text() == "existing profile"
            finally:
                store.rmdir()
            p1 = run_admin(
                admin_bin,
                ["pair", pair1["token"], "--profile", str(admin_profile)],
                env,
            )
            assert p1["ok"] and p1["device_id"] == device_id
            assert admin_profile.stat().st_mode & 0o077 == 0
            # Second redemption of same one-time token must fail.
            run_admin(
                admin_bin,
                ["pair", pair1["token"], "--profile", str(root / "dup.profile")],
                env,
                expect_ok=False,
            )

            pair2 = run_admin(admin_bin, ["--socket", str(sock), "pair-create", "ops2"], env)
            run_admin(
                admin_bin,
                ["pair", pair2["token"], "--profile", str(admin2_profile)],
                env,
            )
            ops = run_admin(admin_bin, ["--profile", str(admin_profile), "operators"], env)
            assert len(ops["operators"]) == 2, ops
            # Concurrent vultitap-admin calls using the same operator profile must all succeed.
            burst = [
                subprocess.Popen(
                    [admin_bin, "--profile", str(admin_profile), "status"],
                    env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                )
                for _ in range(5)
            ]
            for bp in burst:
                bout, berr = bp.communicate(timeout=10)
                assert bp.returncode == 0 and json.loads(bout.strip())["ok"], bout + berr
        finally:
            stop_host(host, admin_bin, sock)

        # 3. Restart host: persisted device identity and paired operator trust survive reboot.
        host = start_host(host_bin, ["--state-dir", str(state_dir)], env)
        try:
            st = run_admin(admin_bin, ["--profile", str(admin_profile), "status"], env)
            assert st["device_id"] == device_id and st["idle"]
            assert st["display_state"] != "disabled"
            assert not run_admin(admin_bin, ["--socket", str(sock), "list"], env)["apps"]

            # Only the local owner can change operator trust or host state.
            ops = run_admin(admin_bin, ["--profile", str(admin_profile), "operators"], env)
            op2_id = next(o["id"] for o in ops["operators"] if o["name"] == "ops2")
            for command in (
                ["pair-create", "third"],
                ["operator-revoke", str(op2_id)],
                ["shutdown"],
                ["catalog-stage", str(state_dir / "catalog.ini")],
                ["catalog-reload"],
                ["catalog-rollback"],
                ["catalog-activate"],
                ["catalog-discard"],
                ["default-app", "none"],
                ["remove-app", "quad-pad"],
                ["remove-observer", "video-viewer"],
                ["save-state", str(root / "guest.state")],
                ["load-state", str(root / "guest.state")],
            ):
                reply = run_admin(admin_bin, remote + command, env, expect_ok=False)
                assert reply.get("error") == "owner authorization required", (command, reply)
            assert host.poll() is None and not (root / "guest.state").exists()
            owner_st = run_admin(admin_bin, local + ["status"], env)
            op_st = run_admin(admin_bin, ["--profile", str(admin2_profile), "status"], env)
            assert owner_st["role"] == "owner" and op_st["role"] == "operator"
            tgt = op_st["target"]
            assert tgt["os"] in ("linux", "macos") and tgt["arch"] in ("x86_64", "aarch64", "arm")
            assert tgt["ipc_version"] == 2 and "raw" in tgt["artifact_formats"]
            run_admin(admin_bin, local + ["operator-revoke", str(op2_id)], env)
            run_admin(admin_bin, ["--profile", str(admin2_profile), "status"], env, expect_ok=False)

            # 4. The owner approves complete definitions. Remote deploy uses only IDs.
            pattern_bin = str(Path(host_bin).resolve().with_name("vultitap-test-app"))
            approved = state_dir / "approved.ini"
            run_admin(admin_bin, remote + ["deploy-app", "quad-pad"], env, expect_ok=False)
            approved.write_text(
                f"[observer.video-viewer]\nexecutable = {client_bin}\nprofile = av-v1\n"
                "args = --local-observer --mute\n"
                f"[observer.cam-viewer]\nexecutable = {client_bin}\n"
                "args = --local-observer --intent type=video,purpose=camera,facing=front\n"
                f"[observer.telemetry-dash]\nexecutable = {client_bin}\n"
                "args = --local-observer --data-schema samples-v1 --intent type=data,purpose=telemetry,aggregation=combined\n"
                f"[app.quad-pad]\ntype = helper\nexecutable = {pattern_bin}\n"
                "profile = av-v1\nconfig.layout = quad-pad\n"
                f"[app.sensors]\ntype = helper\nexecutable = {stream_helper}\n"
                "profile = telemetry-v1\nconfig.kind = streams\nconfig.mode = both\n"
            )
            choices = run_admin(admin_bin, remote + ["list-approved"], env)
            assert {a["id"] for a in choices["apps"]} == {"quad-pad", "sensors"}
            assert all("executable" not in o for o in choices["observers"])
            for command in (
                ["deploy-app", "unknown"],
                ["deploy-observer", "unknown"],
                ["deploy-app", "sensors", f"helper:{stream_helper}"],
                ["deploy-app", "sensors", "config.mode=front"],
                ["deploy-app", "quad-pad", f"helper:{pattern_bin}"],
                ["deploy-observer", "video-viewer", client_bin, "args=--mute"],
            ):
                run_admin(admin_bin, remote + command, env, expect_ok=False)
            empty = run_admin(admin_bin, remote + ["list"], env)
            assert not empty["apps"] and not empty["observers"]
            for viewer in ("video-viewer", "cam-viewer", "telemetry-dash"):
                run_admin(admin_bin, remote + ["deploy-observer", viewer], env)
            for app in ("quad-pad", "sensors"):
                run_admin(admin_bin, remote + ["deploy-app", app], env)
            # Only identical deployments are no-ops. Changing the observer's
            # arguments alone must publish the approved revision.
            allowed = approved.read_text()
            before = run_admin(admin_bin, remote + ["status"], env)["catalog_revision"]
            deploy_viewer = remote + ["deploy-observer", "video-viewer"]
            approved.write_text(allowed.replace("--local-observer --mute", "--local-observer", 1))
            changed = run_admin(admin_bin, deploy_viewer, env)["catalog_revision"]
            assert changed > before
            approved.write_text(allowed)
            assert run_admin(admin_bin, deploy_viewer, env)["catalog_revision"] > changed
            # A published but unsynced approved revision must remain a failed
            # retry until its parent directory can be synced again.
            approved.write_text(allowed.replace("--local-observer --mute", "--local-observer", 1))
            mode = state_dir.stat().st_mode & 0o777
            state_dir.chmod(0o300)
            tested_sync_retry = False
            try:
                if not os.access(state_dir, os.R_OK):
                    tested_sync_retry = True
                    first = run_admin(admin_bin, deploy_viewer, env, expect_ok=False)
                    published = run_admin(admin_bin, remote + ["status"], env)["catalog_revision"]
                    second = run_admin(admin_bin, deploy_viewer, env, expect_ok=False)
                    assert "directory sync failed" in first["error"], first
                    assert "directory sync failed" in second["error"], second
                    assert run_admin(admin_bin, remote + ["status"], env)["catalog_revision"] == published
            finally:
                state_dir.chmod(mode)
            before_retry = run_admin(admin_bin, remote + ["status"], env)["catalog_revision"]
            if tested_sync_retry:
                assert run_admin(admin_bin, deploy_viewer, env)["catalog_revision"] == before_retry
            approved.write_text(allowed)
            # Removing approval stops redeployment immediately without changing active entries.
            approved.write_text(allowed + "[observer.too-long]\nexecutable = " + client_bin +
                                "\nargs = " + "a" * 512 + "\n")
            run_admin(admin_bin, remote + ["deploy-observer", "too-long"], env, expect_ok=False)
            approved.write_text("# no approvals\n")
            run_admin(admin_bin, remote + ["deploy-app", "sensors"], env, expect_ok=False)
            assert len(run_admin(admin_bin, remote + ["list"], env)["apps"]) == 2
            approved.unlink()
            run_admin(admin_bin, remote + ["deploy-observer", "video-viewer"], env, expect_ok=False)
            approved.write_text(
                allowed + f"[app.extra-pad]\ntype = helper\nexecutable = {pattern_bin}\n"
                "config.layout = quad-pad\n"
            )

            assert (state_dir / "saves" / "sensors").is_dir()

            # The presentation hint must work for operator-defined app IDs.
            # Use a catalog-only entry and leave the invite unredeemed.
            local = ["--socket", str(sock)]
            run_admin(admin_bin, local + ["deploy-app", "two-screens",
                      f"helper:{pattern_bin}", "profile=dual-screen-v1"], env)
            guest = run_admin(admin_bin, local + ["invite", "watch", "two-screens"], env)
            wrong = subprocess.run(
                [client_bin, guest["token"], "--frames", "1"],
                env=env, capture_output=True, text=True, timeout=5,
            )
            assert wrong.returncode and "dual-screen-v1" in wrong.stderr, wrong.stderr
            pending = run_admin(admin_bin, local + ["invites"], env)["invites"]
            assert any(i["id"] == guest["id"] for i in pending)

            # Invalid catalog file must be rejected without disturbing active revision.
            bad_cat = root / "bad.ini"
            bad_cat.write_text("[app.bad]\ntype = helper\nexecutable = /nonexistent/bin\n")
            before_rev = run_admin(admin_bin, ["--profile", str(admin_profile), "status"], env)[
                "catalog_revision"
            ]
            run_admin(
                admin_bin,
                local + ["catalog-reload", str(bad_cat)],
                env,
                expect_ok=False,
            )
            assert (
                run_admin(admin_bin, ["--profile", str(admin_profile), "status"], env)[
                    "catalog_revision"
                ]
                == before_rev
            )

            # Test rollback after staging a valid catalog change.
            run_admin(
                admin_bin,
                [
                    "--profile",
                    str(admin_profile),
                    "deploy-app",
                    "extra-pad",
                ],
                env,
            )
            lst = run_admin(admin_bin, ["--profile", str(admin_profile), "list"], env)
            assert any(a["id"] == "extra-pad" for a in lst["apps"]), lst
            run_admin(
                admin_bin,
                local + ["catalog-rollback"],
                env,
            )
            lst = run_admin(admin_bin, ["--profile", str(admin_profile), "list"], env)
            assert not any(a["id"] == "extra-pad" for a in lst["apps"]), lst

            # Failed app startup must leave host alive and manageable in idle.
            broken_bin = root / "broken.sh"
            broken_bin.write_text("#!/bin/sh\nexit 1\n")
            broken_bin.chmod(0o755)
            run_admin(
                admin_bin,
                [
                    "--socket",
                    str(sock),
                    "deploy-app",
                    "broken",
                    f"helper:{broken_bin}",
                ],
                env,
            )
            run_admin(admin_bin, ["--profile", str(admin_profile), "select", "broken"], env)
            wait_status(
                admin_bin,
                ["--profile", str(admin_profile)],
                env,
                lambda s: not s["switching"] and s["idle"] and s["display_state"] == "waiting",
            )

            # 5. Run quad-pad remotely WITHOUT a local observer: waiting screen stays visible.
            run_admin(admin_bin, ["--profile", str(admin_profile), "select", "quad-pad"], env)
            st = wait_status(
                admin_bin,
                ["--profile", str(admin_profile)],
                env,
                lambda s: not s["switching"] and s["app"] == "quad-pad",
            )
            gen_pad = st["generation"]
            assert st["display_state"] == "waiting" and st["waiting_pid"] > 0

            inv = run_admin(
                admin_bin,
                ["--profile", str(admin_profile), "invite", "player", "quad-pad", "1", "nick=RemoteP1"],
                env,
            )
            with subprocess.Popen(
                [client_bin, inv["token"], "--follow", "--mute", "--name", "RemoteP1"],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            ) as player:
                try:
                    # Wait for RemoteP1 to hold Seat 1.
                    deadline = time.monotonic() + 8.0
                    while time.monotonic() < deadline:
                        m = run_admin(admin_bin, ["--profile", str(admin_profile), "members"], env)
                        if any(x["name"] == "RemoteP1" and x["seat"] == 1 for x in m["members"]):
                            break
                        time.sleep(0.05)
                    else:
                        raise AssertionError("RemoteP1 did not claim seat 1")

                    # Attach local observer while RemoteP1 holds seat 1.
                    run_admin(
                        admin_bin,
                        ["--profile", str(admin_profile), "observer-attach", "video-viewer"],
                        env,
                    )
                    st = wait_status(
                        admin_bin,
                        ["--profile", str(admin_profile)],
                        env,
                        lambda s: s["display_state"] == "active" and s["observer"] == "video-viewer",
                    )
                    assert st["generation"] == gen_pad and st["observer_pid"] > 0
                    obs_pid = st["observer_pid"]
                    run_admin(admin_bin, ["--socket", str(sock), "select", "missing"],
                              env, expect_ok=False)
                    unchanged = run_admin(admin_bin, ["--socket", str(sock), "status"], env)
                    assert unchanged["selection"]["app"] == "missing"
                    assert unchanged["selection"]["result"] == "unknown"
                    assert unchanged["selection"]["error"] == "unknown app"
                    assert unchanged["generation"] == gen_pad
                    assert unchanged["observer_pid"] == obs_pid
                    assert unchanged["display_state"] == "active"
                    m = run_admin(admin_bin, ["--profile", str(admin_profile), "members"], env)
                    assert any(x["name"] == "RemoteP1" and x["seat"] == 1 for x in m["members"])

                    # Crash (SIGKILL) local observer: generation & seat survive, waiting screen returns!
                    os.kill(obs_pid, signal.SIGKILL)
                    st = wait_status(
                        admin_bin,
                        ["--profile", str(admin_profile)],
                        env,
                        lambda s: s["display_state"] == "waiting" and s["observer_crash_count"] >= 1,
                    )
                    assert st["generation"] == gen_pad and st["waiting_pid"] > 0
                    m = run_admin(admin_bin, remote + ["members"], env)
                    guest, = (x for x in m["members"] if x["name"] == "RemoteP1" and x["seat"] == 1)
                    assert {"has_quality", "video_dropped", "rtt_ms"} <= guest.keys()
                    stats = run_admin(admin_bin, remote + ["stats"], env)
                    assert stats["generation"] == gen_pad and not stats["streams_truncated"]
                    assert any(t["type"] == "video" and t["sent"] for t in stats["streams"])
                    member_id = str(guest["id"])
                    run_admin(admin_bin, remote + ["nickname", member_id, "Remote Guest"], env)
                    roster = run_admin(admin_bin, local + ["members"], env)["members"]
                    assert any(x["id"] == guest["id"] and x["name"] == "Remote Guest" for x in roster)
                    run_admin(admin_bin, remote + ["release-member-seat", member_id], env)
                finally:
                    player.terminate()
                    player.wait(timeout=5)

            # 6. Reconfigure the external helper and switch observers over UDS v2.
            run_admin(
                admin_bin,
                ["--profile", str(admin_profile), "select", "sensors", "cam-viewer"],
                env,
            )
            st = wait_status(
                admin_bin,
                ["--profile", str(admin_profile)],
                env,
                lambda s: not s["switching"]
                and s["app"] == "sensors"
                and s["display_state"] == "active"
                and s["observer"] == "cam-viewer",
            )
            gen_sensors = st["generation"]

            # Read telemetry from a headless observer, then reconfigure the helper.
            tel_inv = run_admin(
                admin_bin,
                ["--profile", str(admin_profile), "invite", "watch", "sensors"],
                env,
            )
            tel_obs = subprocess.run(
                [
                    client_bin,
                    tel_inv["token"],
                    "--observe",
                    "--data-schema",
                    "samples-v1",
                    "--intent",
                    "type=data,purpose=telemetry,aggregation=combined",
                    "--frames",
                    "2",
                ],
                env=env,
                capture_output=True,
                text=True,
                timeout=12,
            )
            assert tel_obs.returncode == 0 and "speed_mm_s" in tel_obs.stdout, (
                tel_obs.stdout + tel_obs.stderr
            )
            run_admin(
                admin_bin,
                remote + ["reconfigure", "padding=" + "x" * 1300, "mode=front"],
                env,
            )
            run_admin(
                admin_bin,
                remote + ["reconfigure", "mode=both"],
                env,
            )

            # Swap the camera viewer for a telemetry dashboard in the same generation.
            run_admin(
                admin_bin,
                ["--profile", str(admin_profile), "observer-attach", "telemetry-dash"],
                env,
            )
            st = wait_status(
                admin_bin,
                ["--profile", str(admin_profile)],
                env,
                lambda s: s["display_state"] == "active" and s["observer"] == "telemetry-dash",
            )
            assert st["generation"] == gen_sensors, st

            # Unload app -> returns to idle + waiting screen, listener stays up!
            run_admin(admin_bin, ["--profile", str(admin_profile), "stop-app"], env)
            st = wait_status(
                admin_bin,
                ["--profile", str(admin_profile)],
                env,
                lambda s: s["idle"] and s["display_state"] == "waiting",
            )
        finally:
            stop_host(host, admin_bin, sock)

        # 7. Verify HDMI unplugged / display unavailable AND display disabled still serve remote play!
        for mode_name, extra_args, expected_disp in [
            ("unavailable", ["--local-display", "--waiting-bin", client_bin, "--display-driver", "nonexistent_drv_xyz"], "unavailable"),
            ("disabled", ["--no-local-display"], "disabled"),
        ]:
            p2 = pick_port()
            s2 = root / f"state-{mode_name}"
            cat2 = root / f"catalog-{mode_name}.ini"
            cat2.write_text(
                f"[app.quad-pad]\ntype = helper\nexecutable = {pattern_bin}\n"
                "config.layout = quad-pad\n"
            )
            sock2 = s2 / "control.sock"
            h2 = start_host(
                host_bin,
                [
                    "--state-dir",
                    str(s2),
                    "--catalog",
                    str(cat2),
                    "--port",
                    p2,
                    "--select",
                    "quad-pad",
                ]
                + extra_args,
                env,
            )
            try:
                st2 = wait_status(
                    admin_bin,
                    ["--socket", str(sock2)],
                    env,
                    lambda s: s["display_state"] == expected_disp and s["app"] == "quad-pad",
                )
                inv2 = run_admin(
                    admin_bin,
                    ["--socket", str(sock2), "invite", "watch", "quad-pad"],
                    env,
                )
                cli = subprocess.run(
                    [client_bin, inv2["token"], "--mute", "--frames", "6"],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=12,
                )
                assert cli.returncode == 0 and "Presented 6 frames" in cli.stdout, (
                    cli.stdout + cli.stderr
                )
            finally:
                stop_host(h2, admin_bin, sock2)

    print(
        "Host provisioning checks passed: idle service, persisted pairing across reboot, "
        "catalog validation/rollback, failed-start recovery, external UDS v2 streams, "
        "waiting screen, observer crash recovery/swap, and display-unavailable fallback."
    )


if __name__ == "__main__":
    main(*sys.argv[1:])
