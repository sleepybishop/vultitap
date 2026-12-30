#!/usr/bin/env python3
"""End-to-end acceptance tests for .vtap v1 app bundles."""

import json
import os
import platform
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("VULTITAP_")}
    if extra:
        env.update(extra)
    return env


def run_cmd(args, check=True, env=None):
    res = subprocess.run(args, capture_output=True, text=True, env=env if env is not None else clean_env())
    if check and res.returncode != 0:
        raise RuntimeError(
            f"command failed ({res.returncode}): {' '.join(args)}\n"
            f"stdout: {res.stdout}\nstderr: {res.stderr}"
        )
    return res


def admin_json(admin_bin, args, expect_ok=True):
    res = subprocess.run([admin_bin] + args, capture_output=True, text=True, env=clean_env())
    text = res.stdout.strip()
    data = json.loads(text) if text else {}
    if expect_ok and (res.returncode != 0 or not data.get("ok")):
        raise RuntimeError(
            f"admin failed: {args}\nstdout: {res.stdout}\nstderr: {res.stderr}"
        )
    if not expect_ok and (res.returncode == 0 and data.get("ok")):
        raise RuntimeError(f"admin unexpectedly succeeded: {args}\n{res.stdout}")
    return data


def start_host(host_bin, state_dir, port, cwd):
    proc = subprocess.Popen(
        [
            host_bin,
            "--state-dir",
            state_dir,
            "--port",
            str(port),
            "--no-local-display",
        ],
        cwd=cwd,
        env=clean_env(),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        line = proc.stdout.readline()
        if line.startswith("ready "):
            return proc
        if proc.poll() is not None:
            err = proc.stderr.read()
            raise RuntimeError(f"host exited early ({proc.returncode}): {err}")
    proc.terminate()
    raise RuntimeError("timed out waiting for host ready")


def stop_host(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def build_bundle(pack_bin, workdir, name, app_id, lib_tag, asset_text, cc,
                 app_sdk):
    arch = platform.machine()
    src_dir = os.path.join(workdir, f"src-{name}")
    os.makedirs(os.path.join(src_dir, "bin"), exist_ok=True)
    os.makedirs(os.path.join(src_dir, "lib"), exist_ok=True)
    os.makedirs(os.path.join(src_dir, "assets"), exist_ok=True)
    os.makedirs(os.path.join(src_dir, "licenses"), exist_ok=True)

    lib_path = os.path.join(src_dir, "lib", "libvtap_fixture.so.1")
    run_cmd([
        cc,
        "-std=c11",
        "-O2",
        "-fPIC",
        "-shared",
        f'-DVTAP_FIXTURE_TAG="{lib_tag}"',
        "-Wl,-soname,libvtap_fixture.so.1",
        "t/vtap_fixture_lib.c",
        "-o",
        lib_path,
    ])
    san_flags = os.environ.get("VT_SANITIZE_FLAGS", "").split()
    bin_path = os.path.join(src_dir, "bin", "app")
    run_cmd([
        cc,
        "-std=c11",
        "-O2",
        *san_flags,
        "-pthread",
        "-Isrc",
        "-isystem",
        "deps/qlinq/src/common",
        "t/vtap_fixture_main.c",
        app_sdk,
        lib_path,
        "-Wl,-rpath,$ORIGIN/../lib",
        "-o",
        bin_path,
    ])
    with open(os.path.join(src_dir, "assets", "banner.txt"), "w") as f:
        f.write(asset_text + "\n")
    with open(os.path.join(src_dir, "licenses", "fixture.txt"), "w") as f:
        f.write("MIT\n")
    with open(os.path.join(src_dir, "manifest.ini"), "w") as f:
        f.write(
            "[bundle]\n"
            "format = 1\n"
            f"id = {app_id}\n"
            f"version = {name}\n"
            "ipc = 2\n\n"
            "[target]\n"
            "os = linux\n"
            f"arch = {arch}\n"
            "abi = glibc\n"
            "abi_min = 2.17\n"
        )
    out_vtap = os.path.join(workdir, f"{name}.vtap")
    res = run_cmd([pack_bin, "create", src_dir, out_vtap])
    meta = {}
    for line in res.stdout.splitlines():
        if " = " in line:
            k, v = line.split(" = ", 1)
            meta[k.strip()] = v.strip()
    return out_vtap, meta["artifact_sha256"], int(meta["artifact_bytes"])


def observe_telemetry(client_bin, invite_token, expect_lib, expect_asset,
                      expect_counter):
    proc = subprocess.Popen(
        [
            client_bin,
            invite_token,
            "--observe",
            "--data-schema",
            "samples-v1",
            "--intent",
            "type=data,purpose=telemetry,select=one",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    deadline = time.monotonic() + 8.0
    found = None
    try:
        while time.monotonic() < deadline:
            line = proc.stdout.readline()
            if not line:
                if proc.poll() is not None:
                    break
                time.sleep(0.05)
                continue
            try:
                ev = json.loads(line)
            except json.JSONDecodeError:
                continue
            if ev.get("event") == "record":
                raw = ev.get("data")
                try:
                    payload = json.loads(raw) if isinstance(raw, str) else None
                except json.JSONDecodeError:
                    payload = None
                if isinstance(payload, dict) and payload.get("lib") == expect_lib:
                    found = payload
                    break
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    if not found:
        err = proc.stderr.read()
        raise RuntimeError(
            f"did not observe expected telemetry ({expect_lib}/{expect_asset}/{expect_counter}); stderr={err}"
        )
    assert found["lib"] == expect_lib, found
    assert found["asset"] == expect_asset, found
    assert found["counter"] == expect_counter, found


def write_approved(state_dir, app_id, sha, size, fmt="vtap-v1"):
    path = os.path.join(state_dir, "approved.ini")
    format_line = f"artifact_format = {fmt}\n" if fmt else ""
    with open(path, "w") as f:
        f.write(
            f"[app.{app_id}]\n"
            "type = helper\n"
            f"{format_line}"
            f"artifact_sha256 = {sha}\n"
            f"artifact_bytes = {size}\n"
            "profile = telemetry-v1\n"
        )


def wait_selected(admin_bin, prof, app_id, expected_sha=None):
    deadline = time.monotonic() + 5.0
    st = {}
    while time.monotonic() < deadline:
        st = admin_json(admin_bin, ["--profile", prof, "status"])
        if not st.get("switching") and st.get("app") == app_id:
            if not expected_sha or st.get("running_artifact_sha256") == expected_sha:
                return st
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {app_id}: {st}")


def pair_operator(admin_bin, sock_path, profile_path):
    res = admin_json(admin_bin, ["--socket", sock_path, "pair-create", "ops"])
    run_cmd([admin_bin, "pair", res["token"], "--profile", profile_path])


def main():
    if len(sys.argv) != 7:
        print(
            "usage: vtap_smoke.py <vtap-host> <lean-host> <admin> <client> "
            "<pack> <app-sdk>",
            file=sys.stderr,
        )
        return 2
    vtap_host, lean_host, admin_bin, client_bin, pack_bin, app_sdk = [
        os.path.abspath(p) for p in sys.argv[1:]
    ]
    cc = os.environ.get("CC", "cc")
    tmp = tempfile.mkdtemp(prefix="vt-vtap-e2e-")
    try:
        v1_path, v1_sha, v1_bytes = build_bundle(
            pack_bin, tmp, "1.0.0", "bundle-fx", "lib-v1", "asset-v1", cc,
            app_sdk
        )
        v2_path, v2_sha, v2_bytes = build_bundle(
            pack_bin, tmp, "2.0.0", "bundle-fx", "lib-v2", "asset-v2", cc,
            app_sdk
        )
        assert v1_sha != v2_sha

        # 1. Verify VTAP=0 host rejects vtap-v1 cleanly without crashing.
        lean_state = os.path.join(tmp, "lean-state")
        lean_port = free_udp_port()
        lean_cwd = os.path.join(tmp, "lean-cwd")
        os.makedirs(lean_cwd, exist_ok=True)
        h_lean = start_host(lean_host, lean_state, lean_port, lean_cwd)
        try:
            lean_sock = os.path.join(lean_state, "control.sock")
            lean_prof = os.path.join(tmp, "lean.profile")
            pair_operator(admin_bin, lean_sock, lean_prof)
            write_approved(lean_state, "bundle-fx", v1_sha, v1_bytes)
            lst = admin_json(admin_bin, ["--profile", lean_prof, "list-approved"])
            assert lst["apps"][0]["artifact_state"] == "unsupported", lst
            push = admin_json(
                admin_bin,
                ["--profile", lean_prof, "push-app", "bundle-fx", v1_path],
                expect_ok=False,
            )
            assert not push.get("ok")
            lean_st = admin_json(admin_bin, ["--profile", lean_prof, "status"])
            assert lean_st["role"] == "operator"
            assert lean_st["target"]["artifact_formats"] == ["raw"], lean_st
            dep = admin_json(
                admin_bin,
                ["--profile", lean_prof, "deploy-app", "bundle-fx"],
                expect_ok=False,
            )
            assert "not supported" in dep.get("error", ""), dep
        finally:
            stop_host(h_lean)

        # 2. Full VTAP=1 host lifecycle from a separate working directory.
        state_dir = os.path.join(tmp, "state")
        run_cwd = os.path.join(tmp, "other-cwd")
        os.makedirs(run_cwd, exist_ok=True)
        port = free_udp_port()
        prof = os.path.join(tmp, "ops.profile")
        sock = os.path.join(state_dir, "control.sock")

        pattern_bin = os.path.join(
            os.path.dirname(os.path.abspath(vtap_host)), "vultitap-test-app"
        )
        host = start_host(vtap_host, state_dir, port, run_cwd)
        try:
            pair_operator(admin_bin, sock, prof)

            # Start quad-pad and ensure upload + deploy leave it undisturbed.
            admin_json(
                admin_bin,
                [
                    "--socket",
                    sock,
                    "deploy-app",
                    "quad-pad",
                    f"helper:{pattern_bin}",
                    "config.layout=quad-pad",
                ],
            )
            admin_json(admin_bin, ["--profile", prof, "select", "quad-pad", "none"])
            st0 = wait_selected(admin_bin, prof, "quad-pad")
            gen0 = st0["generation"]

            # Mismatched manifest id vs approved app id must fail deploy.
            write_approved(state_dir, "wrong-id", v1_sha, v1_bytes)
            admin_json(admin_bin, ["--profile", prof, "push-app", "wrong-id", v1_path])
            # Listing a cold unrelated bundle returns its own checking state,
            # leaving an available app selectable immediately.
            cold_choices = admin_json(admin_bin, ["--profile", prof, "list-approved"])
            assert cold_choices["ok"] and any(
                a["id"] == "wrong-id" for a in cold_choices["apps"]
            ), cold_choices
            admin_json(admin_bin, ["--profile", prof, "select", "quad-pad", "none"])
            gen0 = wait_selected(admin_bin, prof, "quad-pad")["generation"]
            bad = admin_json(
                admin_bin,
                ["--profile", prof, "deploy-app", "wrong-id"],
                expect_ok=False,
            )
            assert "manifest id" in bad.get("error", ""), bad

            # Install identical bytes as raw first, then change representation.
            # A raw executable must never count as an extracted installation.
            write_approved(state_dir, "bundle-fx", v1_sha, v1_bytes, "")
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"])

            # Approve v1 under matching id; push sees HAVE (already staged),
            # then deploy extracts on worker and activates.
            write_approved(state_dir, "bundle-fx", v1_sha, v1_bytes)
            p1 = admin_json(
                admin_bin, ["--profile", prof, "push-app", "bundle-fx", v1_path]
            )
            assert p1["transfer"] == "have", p1
            d1 = admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"])
            rev1 = d1["catalog_revision"]
            # Duplicate deploy preserves catalog revision.
            d1_dup = admin_json(
                admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"]
            )
            assert d1_dup["catalog_revision"] == rev1

            assert os.path.isfile(os.path.join(
                state_dir, "artifacts", "bundles", v1_sha, "bin", "app"))

            # Nested additions invalidate warm verification; removing the
            # unexpected file invalidates the negative result as well.
            assets = os.path.join(state_dir, "artifacts", "bundles", v1_sha, "assets")
            extra = os.path.join(assets, "unexpected")
            os.chmod(assets, 0o700)
            with open(extra, "w") as f:
                f.write("unexpected")
            os.chmod(extra, 0o400)
            os.chmod(assets, 0o500)
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"],
                       expect_ok=False)
            os.chmod(assets, 0o700)
            os.unlink(extra)
            os.chmod(assets, 0o500)
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"])

            # Active app and generation stayed intact through push + deploy.
            st1 = admin_json(admin_bin, ["--profile", prof, "status"])
            assert st1["app"] == "quad-pad" and st1["generation"] == gen0
            assert st1["role"] == "operator"
            assert st1["target"]["artifact_formats"] == ["raw", "vtap-v1"], st1
            assert st1["target"]["ape"] is True, st1
            st_owner = admin_json(admin_bin, ["--socket", sock, "status"])
            assert st_owner["role"] == "owner"

            # Launch v1 and verify private lib + asset + save counter = 1.
            admin_json(admin_bin, ["--profile", prof, "select", "bundle-fx", "none"])
            st_v1 = wait_selected(admin_bin, prof, "bundle-fx", v1_sha)
            inv1 = admin_json(
                admin_bin, ["--profile", prof, "invite", "watch", "bundle-fx"]
            )
            observe_telemetry(client_bin, inv1["token"], "lib-v1", "asset-v1", 1)

            # Upgrade to v2 and verify save counter persists (counter = 2).
            write_approved(state_dir, "bundle-fx", v2_sha, v2_bytes)
            admin_json(admin_bin, ["--profile", prof, "push-app", "bundle-fx", v2_path])
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"])
            admin_json(admin_bin, ["--profile", prof, "select", "bundle-fx", "none"])
            st_v2 = wait_selected(admin_bin, prof, "bundle-fx", v2_sha)
            inv2 = admin_json(
                admin_bin, ["--profile", prof, "invite", "watch", "bundle-fx"]
            )
            observe_telemetry(client_bin, inv2["token"], "lib-v2", "asset-v2", 2)

            # Tamper with private library inside installed v2 bundle:
            # select must detect modification and refuse to launch v2.
            tamper_dir = os.path.join(state_dir, "artifacts", "bundles", v2_sha, "lib")
            tamper_lib = os.path.join(tamper_dir, "libvtap_fixture.so.1")
            bundle_root = os.path.dirname(tamper_dir)
            root_stat = os.stat(bundle_root)
            os.chmod(tamper_dir, 0o700)
            os.chmod(tamper_lib, 0o600)
            with open(tamper_lib, "ab") as f:
                f.write(b"X")
            os.chmod(tamper_lib, 0o400)
            os.chmod(tamper_dir, 0o500)
            assert os.stat(bundle_root).st_mtime_ns == root_stat.st_mtime_ns

            sel_bad = admin_json(
                admin_bin,
                ["--profile", prof, "select", "bundle-fx", "none"],
                expect_ok=False,
            )
            assert not sel_bad.get("ok"), sel_bad
            # Running generation stays alive when preflight rejects select!
            st_after_bad = admin_json(admin_bin, ["--profile", prof, "status"])
            assert st_after_bad["generation"] == st_v2["generation"]
        finally:
            stop_host(host)

        # 3. Restart host, restore v1 approval, redeploy v1, GC tampered v2.
        host2 = start_host(vtap_host, state_dir, port, run_cwd)
        try:
            # Cold check after restart also sees v2 as invalid.
            sel_cold = admin_json(
                admin_bin,
                ["--profile", prof, "select", "bundle-fx", "none"],
                expect_ok=False,
            )
            assert not sel_cold.get("ok"), sel_cold

            # Return to earlier v1 build via approved.ini + push + deploy.
            write_approved(state_dir, "bundle-fx", v1_sha, v1_bytes)
            p_ret = admin_json(
                admin_bin, ["--profile", prof, "push-app", "bundle-fx", v1_path]
            )
            assert p_ret["transfer"] == "have", p_ret
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-fx"])
            admin_json(admin_bin, ["--profile", prof, "select", "bundle-fx", "none"])
            st_ret = wait_selected(admin_bin, prof, "bundle-fx", v1_sha)
            inv3 = admin_json(
                admin_bin, ["--profile", prof, "invite", "watch", "bundle-fx"]
            )
            observe_telemetry(client_bin, inv3["token"], "lib-v1", "asset-v1", 3)

            # Also verify an APE-targeted .vtap bundle (os=any, arch=any, abi=ape)
            # packs, deploys, and runs via the helper adapter's APE launcher.
            ape_src = os.path.join(tmp, "ape-bundle-src")
            os.makedirs(os.path.join(ape_src, "bin"), exist_ok=True)
            v1_real_bin = os.path.join(
                state_dir, "artifacts", "bundles", v1_sha, "bin", "app"
            )
            with open(os.path.join(ape_src, "bin", "app"), "w") as f:
                f.write(
                    "MZqFpD='\n'\n"
                    f"exec '{v1_real_bin}' \"$@\"\n"
                    "# --------------------------------------------------------\n"
                )
            with open(os.path.join(ape_src, "manifest.ini"), "w") as f:
                f.write(
                    "[bundle]\n"
                    "format = 1\n"
                    "id = bundle-ape\n"
                    "version = 1.0.0\n"
                    "ipc = 2\n\n"
                    "[target]\n"
                    "os = any\n"
                    "arch = any\n"
                    "abi = ape\n"
                    "abi_min = 1.0\n"
                )
            ape_vtap = os.path.join(tmp, "bundle-ape.vtap")
            ape_res = run_cmd([pack_bin, "create", ape_src, ape_vtap])
            ape_meta = dict(
                line.split(" = ", 1)
                for line in ape_res.stdout.splitlines()
                if " = " in line
            )
            ape_sha = ape_meta["artifact_sha256"].strip()
            ape_bytes = int(ape_meta["artifact_bytes"].strip())
            with open(os.path.join(state_dir, "approved.ini"), "a") as f:
                f.write(
                    "\n[app.bundle-ape]\n"
                    "type = helper\n"
                    "artifact_format = vtap-v1\n"
                    f"artifact_sha256 = {ape_sha}\n"
                    f"artifact_bytes = {ape_bytes}\n"
                    "profile = telemetry-v1\n"
                )
            admin_json(admin_bin, ["--profile", prof, "push-app", "bundle-ape", ape_vtap])
            admin_json(admin_bin, ["--profile", prof, "deploy-app", "bundle-ape"])
            admin_json(admin_bin, ["--profile", prof, "select", "bundle-ape", "none"])
            wait_selected(admin_bin, prof, "bundle-ape", ape_sha)
            inv_ape = admin_json(
                admin_bin, ["--profile", prof, "invite", "watch", "bundle-ape"]
            )
            observe_telemetry(client_bin, inv_ape["token"], "lib-v1", "asset-v1", 1)
            admin_json(admin_bin, ["--profile", prof, "select", "bundle-fx", "none"])
            wait_selected(admin_bin, prof, "bundle-fx", v1_sha)
            admin_json(admin_bin, ["--socket", sock, "remove-app", "bundle-ape"])

            # Collect unreferenced artifacts: v2 stays in previous catalog slot
            # until overwritten; trigger another catalog update (or stop + reload)
            # so v2 is unreferenced, then gc-artifacts removes v2 archive+bundle.
            admin_json(admin_bin, ["--socket", sock, "remove-app", "quad-pad"])
            gc = admin_json(admin_bin, ["--socket", sock, "artifact-gc"])
            assert gc["removed"] >= 2, gc
            assert not os.path.exists(
                os.path.join(state_dir, "artifacts", "archives", v2_sha)
            )
            assert not os.path.exists(
                os.path.join(state_dir, "artifacts", "bundles", v2_sha)
            )
            assert os.path.exists(
                os.path.join(state_dir, "artifacts", "archives", v1_sha)
            )
            assert os.path.exists(
                os.path.join(state_dir, "artifacts", "bundles", v1_sha, "bin", "app")
            )
        finally:
            stop_host(host2)

        print(
            "VTAP end-to-end acceptance passed: VTAP=0 rejection, private "
            "lib + asset launch, save persistence across upgrade, modified "
            "library detection, restart cold check, rollback to earlier build "
            "and artifact GC."
        )
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
