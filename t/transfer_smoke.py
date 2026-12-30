"""Deliver helpers over a paired admin connection to an empty device."""

import hashlib
import json
import os
from pathlib import Path
import re
from select import select as wait_readable
import shlex
import signal
import subprocess
import sys
import tempfile
import time

from provision_smoke import pick_port, run_admin, start_host, stop_host, wait_status


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def definition(app, path):
    return (f"[app.{app}]\ntype = helper\nartifact_sha256 = {digest(path)}\n"
            f"artifact_bytes = {path.stat().st_size}\n")


def eventually(predicate, message):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.01)
    raise AssertionError(message)


def main(host, admin, client, test_app):
    test_app = Path(test_app).resolve()
    with tempfile.TemporaryDirectory(prefix="vt-push-") as tmp:
        env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
                   XDG_CONFIG_HOME=tmp)
        env.pop("VULTITAP_STATE_DIR", None)
        root = Path(tmp)
        state = root / "device"
        profile = ["--profile", str(root / "field.profile")]
        approval = state / "approved.ini"
        store = state / "artifacts"
        staged = store / "staged" / digest(test_app)
        installed = store / "installed" / digest(test_app)
        source = root / "sender only"
        source.write_bytes(test_app.read_bytes())
        v2 = root / "survey-v2"
        v2.write_text(f"#!/bin/sh\nexec {shlex.quote(str(test_app))} \"$@\"\n")
        # Several credit windows, with a short final record.
        large = root / "large"
        large.write_bytes(b"vt" * (1024 * 1024) + b"!")
        base = (f"[app.quad-pad]\ntype = helper\nexecutable = {test_app}\n"
                "config.layout = quad-pad\n")
        allowed = base + definition("survey", source) + definition("large", large)

        def owner(*args, ok=True):
            return run_admin(admin, ["--socket", str(state / "control.sock"), *args],
                             env, expect_ok=ok)

        def remote(*args, ok=True):
            return run_admin(admin, [*profile, *map(str, args)], env, expect_ok=ok)

        def status(app):
            return wait_status(admin, profile, env,
                               lambda s: s["app"] == app and not s["switching"])

        def row(command, app="survey"):
            return next(e for e in remote(command)["apps"] if e["id"] == app)

        def approved(app):
            entry = row("list-approved", app)
            assert "executable" not in entry and str(state) not in str(entry)
            return entry["artifact_state"]

        def push(app, path, result):
            reply = remote("push-app", app, path)
            assert reply["transfer"] == result, reply
            assert reply["artifact_sha256"] == digest(path), reply
            assert reply["artifact_bytes"] == path.stat().st_size, reply
            assert str(path) not in str(reply)

        def interrupt_upload(action, expected_error, sender=profile):
            partial = store / "partial"
            with subprocess.Popen([admin, *sender, "push-app", "large", large],
                                  env=env, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as upload:
                try:
                    # On loopback a 10 ms file poll can miss the whole upload.
                    # Stop at the sender's first acknowledged write, before
                    # the final data and FINISH can both be in flight.
                    deadline = time.monotonic() + 8
                    progress = b""
                    while b"transferred " not in progress:
                        timeout = max(0, deadline - time.monotonic())
                        assert wait_readable([upload.stderr], [], [], timeout)[0], progress
                        data = os.read(upload.stderr.fileno(), 4096)
                        assert data, progress
                        progress += data
                    upload.send_signal(signal.SIGSTOP)
                    stopped = 0
                    try:
                        _, stopped = os.waitpid(upload.pid, os.WUNTRACED)
                        assert os.WIFSTOPPED(stopped), progress
                        assert any(0 < f.stat().st_size < large.stat().st_size
                                   for f in partial.iterdir()), progress
                        action(upload)
                    finally:
                        if os.WIFSTOPPED(stopped):
                            upload.send_signal(signal.SIGCONT)
                    out, err = upload.communicate(timeout=15)
                    assert upload.returncode != 0, (out, err)
                    reply = json.loads(out)
                    assert not reply["ok"] and expected_error in reply["error"], reply
                finally:
                    if upload.poll() is None:
                        upload.kill()
            eventually(lambda: not list(partial.iterdir()), "partial file retained")
            assert not (store / "staged" / digest(large)).exists()

        proc = start_host(host, ["--state-dir", str(state),
                                 "--port", pick_port()], env)
        try:
            pair = owner("pair-create", "field")
            run_admin(admin, ["pair", pair["token"], *profile], env)
            assert not remote("list")["apps"]
            for bad in (allowed + "executable = /ignored\n",
                        allowed.replace("artifact_bytes = ", "artifact_bytes = -"),
                        allowed.replace(digest(source), "abcd"),
                        allowed.replace(digest(source), ""),
                        allowed.replace(str(source.stat().st_size) + "\n", "536870913\n")):
                approval.write_text(bad)
                remote("list-approved", ok=False)
            approval.write_text(allowed)
            assert approved("survey") == "missing"
            remote("deploy-app", "survey", ok=False)
            for name in ("unknown", "quad-pad", "large"):
                remote("push-app", name, source, ok=False)
            wrong = root / "wrong"
            wrong.write_bytes(b"!" + source.read_bytes()[1:])
            remote("push-app", "survey", wrong, ok=False)
            remote("push-app", "survey", source, "/ignored", ok=False)
            assert not staged.exists() and not installed.exists()

            fifo = root / "fifo"
            os.mkfifo(fifo)
            link = root / "link"
            link.symlink_to(source)
            for item in (fifo, root, root / "absent", link):
                for opts in ([], ["--approve"]):
                    reply = remote("push-app", *opts, "survey", item, ok=False)
                    assert not reply["ok"] and str(root) not in str(reply)
            assert approval.read_text() == allowed

            def busy_then_cancel(upload):
                # A second service must fail before cleaning the live upload.
                other_host = subprocess.run([host, "--state-dir", state],
                                            env=env, text=True, capture_output=True, timeout=5)
                assert other_host.returncode and "state directory already in use" in other_host.stderr
                assert any(f.stat().st_size for f in (store / "partial").iterdir())
                assert "busy" in remote("push-app", "survey", source, ok=False)["error"]
                upload.send_signal(signal.SIGINT)

            interrupt_upload(busy_then_cancel, "cancelled")
            interrupt_upload(lambda _: approval.write_text(base), "unapproved")
            approval.write_text(allowed)
            interrupt_upload(lambda _: large.write_bytes(large.read_bytes() + b"x"),
                             "changed")
            large.write_bytes(large.read_bytes()[:-1])
            other = ["--profile", str(root / "other.profile")]
            pair = owner("pair-create", "other")
            run_admin(admin, ["pair", pair["token"], *other], env)
            op = next(o for o in owner("operators")["operators"] if o["name"] == "other")
            interrupt_upload(lambda _: owner("operator-revoke", str(op["id"])),
                             "disconnect", other)
            push("survey", source, "committed")
            assert approved("survey") == "staged"
            assert not installed.exists() and not remote("list")["apps"]
            assert staged.read_bytes() == source.read_bytes()
            assert not staged.stat().st_mode & 0o111
            push("survey", source, "have")
            approval.write_text(base)
            remote("deploy-app", "survey", ok=False)
            remote("push-app", "survey", source, ok=False)
            approval.write_text(allowed)
            # A conflict leaves both objects and the catalog intact. A
            # power loss after the staging name disappears remains resumable.
            installed.write_bytes(wrong.read_bytes())
            installed.chmod(0o500)
            remote("deploy-app", "survey", ok=False)
            assert approved("survey") == "invalid"
            assert not remote("list")["apps"] and installed.read_bytes() == wrong.read_bytes()
            installed.unlink()
            staged.rename(installed)
            assert approved("survey") == "checking"
            eventually(lambda: approved("survey") == "staged", "cold check failed")
            push("survey", source, "have")
            assert not staged.exists()
            remote("deploy-app", "quad-pad")
            remote("select", "quad-pad")
            pad = status("quad-pad")
            invite = remote("invite", "player", "quad-pad", "1", "nick=TransferP1")
            with subprocess.Popen([client, invite["token"], "--follow", "--frames", "240",
                                   "--name", "TransferP1"], env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as guest:
                def seated():
                    return any(m["seat"] == 1 and m["name"] == "TransferP1"
                               for m in owner("members")["members"])
                try:
                    eventually(seated, "player did not get seat 1")
                    push("large", large, "committed")
                    assert (store / "staged" / digest(large)).read_bytes() == large.read_bytes()
                    assert status("quad-pad")["catalog_revision"] == pad["catalog_revision"]
                    remote("deploy-app", "survey")
                    assert status("quad-pad")["generation"] == pad["generation"]
                    assert guest.poll() is None and seated()
                    out, _ = guest.communicate(timeout=12)
                    result = re.search(r"Presented (\d+) frames and received (\d+) (?:PCM|Opus) blocks", out)
                    assert guest.returncode == 0 and result, out
                    assert int(result[1]) >= 240 and int(result[2]) > 0, out
                finally:
                    if guest.poll() is None:
                        guest.terminate()
                        guest.wait(timeout=5)
            assert not staged.exists()
            assert installed.read_bytes() == source.read_bytes()
            assert installed.stat().st_mode & 0o100 and not installed.stat().st_mode & 0o222
            assert approved("survey") == "installed"
            push("survey", source, "have")
            remote("select", "survey", "none")
            active = status("survey")

            # Pin the old revision while another build of the same ID arrives.
            approval.write_text(base + definition("survey", v2) +
                                "width = 256\nheight = 224\n")
            assert active["running_artifact_sha256"] == digest(source)
            assert not row("list-approved")["active"] and row("list")["active"]
            push("survey", v2, "committed")
            rev = remote("deploy-app", "survey")["catalog_revision"]
            assert remote("deploy-app", "survey")["catalog_revision"] == rev
            assert not row("list")["active"]
            running = status("survey")
            assert running["generation"] == active["generation"]
            assert running["running_artifact_sha256"] == digest(source)
            assert installed.read_bytes() == source.read_bytes()
            remote("select", "quad-pad")
            status("quad-pad")
            remote("select", "survey")
            assert status("survey")["running_artifact_sha256"] == digest(v2)
            assert row("list")["active"]
            owner("catalog-rollback")
            assert not row("list")["active"]
            assert status("survey")["running_artifact_sha256"] == digest(v2)
            assert digest(source) in (state / "catalog.ini").read_text()
            assert str(state) not in (state / "catalog.ini").read_text()
            # Changing only the approved profile is a real deployment.
            approval.write_text(base + definition("survey", source) + "profile = updated-v1\n")
            remote("deploy-app", "survey")
            assert row("list")["profile"] == "updated-v1"
            owner("catalog-rollback")
            assert row("list")["profile"] != "updated-v1"

            # Replay an entire observer-first upgrade, then actually try the
            # new build. A failed helper must leave the old build restorable.
            broken = root / "broken"
            broken.write_text("#!/bin/sh\nexit 1\n")
            viewer = f"[observer.viewer]\nexecutable = {Path(client).resolve()}\n"
            approval.write_text(viewer + base + definition("survey", broken) +
                                "observer = viewer\n")
            push("survey", broken, "committed")
            remote("deploy-observer", "viewer")
            rev = remote("deploy-app", "survey")["catalog_revision"]
            assert remote("deploy-observer", "viewer")["catalog_revision"] == rev
            assert remote("deploy-app", "survey")["catalog_revision"] == rev
            attempt = remote("select", "survey", "none")
            failed = wait_status(admin, profile, env, lambda s: not s["switching"])
            selection = failed["selection"]
            assert failed["idle"] and selection["result"] == "failed", failed
            assert selection["app"] == "survey" and selection["error"]
            assert selection["generation"] == attempt["generation"] == failed["generation"]
            assert str(root) not in str(selection)
            owner("catalog-rollback")
            assert row("list")["artifact_sha256"] == digest(source)
            remote("select", "survey", "none")
            restored = status("survey")
            assert restored["running_artifact_sha256"] == digest(source)
            assert restored["selection"]["result"] == "ok" and not restored["selection"]["error"]

            # Artifact GC is owner-only, fails closed on bad approvals, keeps
            # staged approved builds, active/previous catalog entries and the
            # running helper binary, and reclaims unreferenced builds.
            remote("artifact-gc", ok=False)
            broken_approval = approval.read_text()
            approval.write_text("[app.survey]\nartifact_bytes = -1\n")
            owner("artifact-gc", ok=False)
            assert (store / "installed" / digest(v2)).exists()
            approval.write_text(broken_approval)
            gc = owner("artifact-gc")
            assert gc["removed"] == 2 and gc["kept"] == 2 and gc["skipped"] == 0, gc
            assert gc["reclaimed_bytes"] == (large.stat().st_size +
                                             v2.stat().st_size), gc
            assert not (store / "staged" / digest(large)).exists()
            assert not (store / "installed" / digest(v2)).exists()
            assert (store / "installed" / digest(source)).exists()
            assert (store / "installed" / digest(broken)).exists()

            # Stage an approved build; active (source), previous (broken) and
            # approved staged (extra) must all be kept.
            extra = root / "extra"
            extra.write_text("#!/bin/sh\nexit 2\n")
            approval.write_text(viewer + base + definition("survey", extra) +
                                "observer = viewer\n")
            push("survey", extra, "committed")
            gc = owner("artifact-gc")
            assert gc["removed"] == 0 and gc["kept"] == 3 and gc["skipped"] == 0, gc
            assert (store / "staged" / digest(extra)).exists()
            # Deploying extra evicts broken from the rollback slot so GC reclaims it.
            remote("deploy-app", "survey")
            gc = owner("artifact-gc")
            assert gc["removed"] == 1 and gc["kept"] == 2 and gc["skipped"] == 0, gc
            assert gc["reclaimed_bytes"] == broken.stat().st_size, gc
            assert not (store / "installed" / digest(broken)).exists()
            # Re-push and deploy broken: active is broken, previous is extra,
            # and the running session still pins source, so all 3 stay kept.
            approval.write_text(viewer + base + definition("survey", broken) +
                                "observer = viewer\n")
            push("survey", broken, "committed")
            remote("deploy-app", "survey")
            assert status("survey")["running_artifact_sha256"] == digest(source)
            gc = owner("artifact-gc")
            assert gc["removed"] == 0 and gc["kept"] == 3 and gc["skipped"] == 0, gc
            # Restore source as active so extra falls out of the rollback slot.
            approval.write_text(viewer + base + definition("survey", source) +
                                "observer = viewer\n")
            push("survey", source, "have")
            remote("deploy-app", "survey")
            gc = owner("artifact-gc")
            assert gc["removed"] == 1 and gc["kept"] == 2 and gc["skipped"] == 0, gc
            assert gc["reclaimed_bytes"] == extra.stat().st_size, gc
            assert not (store / "installed" / digest(extra)).exists()
            assert (store / "installed" / digest(source)).exists()
            assert (store / "installed" / digest(broken)).exists()

            owner("default-app", "survey")
            assert not list((store / "partial").iterdir())
        finally:
            stop_host(proc, admin, state / "control.sock")

        source.unlink()
        orphan = store / "partial" / "upload-abandoned"
        orphan.write_bytes(b"incomplete")
        moved = root / "moved"
        state.rename(moved)
        state = moved
        proc = start_host(host, ["--state-dir", str(state)], env)
        try:
            assert not (state / "artifacts" / "partial" / orphan.name).exists()
            assert status("survey")["running_artifact_sha256"] == digest(test_app)
            remote("select", "quad-pad")
            status("quad-pad")
            damaged = state / "artifacts" / "installed" / digest(test_app)
            # Both admin transports wait for an explicit cold preflight.
            for select in (remote, owner):
                damaged.chmod(0o700)
                damaged.chmod(0o500)
                select("select", "survey")
                status("survey")
                remote("select", "quad-pad")
                pad = status("quad-pad")
            damaged.chmod(0o700)
            damaged.write_bytes(wrong.read_bytes())
            damaged.chmod(0o500)
            remote("select", "survey", ok=False)
            assert status("quad-pad")["generation"] == pad["generation"]
            owner("default-app", "quad-pad")
        finally:
            stop_host(proc, admin, state / "control.sock")

        # After repair, the first cold selection must finish verification
        # and launch the restored bytes without requiring a new deployment.
        damaged.unlink()
        damaged.write_bytes(test_app.read_bytes())
        damaged.chmod(0o500)
        proc = start_host(host, ["--state-dir", str(state)], env)
        try:
            assert owner("status")["app"] == "quad-pad"
            owner("select", "survey")
            assert status("survey")["running_artifact_sha256"] == digest(test_app)
        finally:
            stop_host(proc, admin, state / "control.sock")
    print("Verified helper transfer, seated playback, deployment retries, rollback and relocation passed.")


if __name__ == "__main__":
    main(*sys.argv[1:])
