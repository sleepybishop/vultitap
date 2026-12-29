"""Exercise the VT1 listener with real QLINQ peers and the SDL spectator."""

import base64
import json
import os
import select
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading

from host_service import issue_invite, loopback_env, loopback_identity, pattern_binary, running_host, write_pattern_catalog
from provision_smoke import pick_port


def run(args, env):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=16)


def check_invite_export(reply, path, env):
    share = Path(__file__).resolve().parents[1] / "scripts" / "share-invite.py"
    saved = path / "shared.vti"

    def export(data, target, success):
        result = subprocess.run([sys.executable, share, "-", "--save", target],
                                input=json.dumps(data), env=env, capture_output=True,
                                text=True, timeout=5)
        assert (result.returncode == 0) == success
        assert data["token"] not in result.stdout + result.stderr

    export(reply, saved, True)
    assert saved.stat().st_mode & 0o777 == 0o600
    export(dict(reply, token="VT1-other"), saved, False)
    assert saved.read_text() == reply["token"] + "\n"
    rejected = path / "rejected.vti"
    export(dict(reply, token="VTA1-pairing"), rejected, False)
    export(dict(reply, ok=False), rejected, False)
    assert not rejected.exists()
    return saved.read_text().strip()


def decode_invite(token):
    assert token.startswith("VT1-")
    encoded = token[4:]
    return bytearray(base64.urlsafe_b64decode(encoded + "=" * (-len(encoded) % 4)))


def encode_invite(data):
    return "VT1-" + base64.urlsafe_b64encode(data).decode().rstrip("=")


def check_revoke(admin, path, probe, env):
    for ttl in ("0", "3601"):
        failed = admin("invite", "watch", "quad-pad", f"ttl_s={ttl}", ok=False)
        assert "ttl_s" in failed["error"], failed
    revoked = path / "revoked.vti"
    invite_id = issue_invite(admin, revoked, "player", "quad-pad", 2, "nick=Alex", "ttl_s=300")
    pending, = (entry for entry in admin("invites")["invites"] if entry["id"] == invite_id)
    assert "token" not in pending and 270 < pending["ttl_s"] <= 300
    assert pending["app"] == "quad-pad" and pending["name"] == "Alex"
    assert pending["player"] and pending["seat_hint"] == 2
    admin("revoke-invite-id", str(invite_id))
    assert all(entry["id"] != invite_id for entry in admin("invites")["invites"])
    subprocess.run([probe, "reject", str(revoked)], env=env, check=True, timeout=10)


def check_discovery(client_binary, issue, path, env, video_track):
    def observe(invite, *args):
        return run([client_binary, str(invite), "--observe", *args], env)

    listing = issue("list.vti")
    # Invalid options must fail locally, leaving the single-use invite valid.
    for spec in ("purpose=camera", "type=video,type=data", "type=data,typo=combined",
                 "type=video,prefer=zstd||rgb565", "type=audio,select=some"):
        bad = observe(listing, "--intent", spec, "--frames", "1")
        assert bad.returncode and "Invalid stream intent" in bad.stderr, bad.stderr
    listed = observe(listing, "--list-streams", "--frames", "1")
    assert listed.returncode == 0, listed.stdout + listed.stderr
    events = [json.loads(line) for line in listed.stdout.splitlines()]
    assert not any(e["event"] in ("frame", "record", "selection") for e in events), events
    catalog, = [e for e in events if e["event"] == "catalog" and e["status"] == "ready"]
    assert catalog["generation"] == 1
    assert {t["stream"] for t in catalog["tracks"]} == {"video/main", "audio/main"}

    image = path / "display.ppm"
    display = observe(issue("display.vti"), "--intent", "type=video,purpose=display,prefer=rgb565|zstd",
                      "--sample-file", str(image), "--frames", "1")
    assert display.returncode == 0, display.stdout + display.stderr
    events = [json.loads(line) for line in display.stdout.splitlines()]
    frame, = [e for e in events if e["event"] == "frame"]
    assert frame["stream"] == frame["track"] == "video/main" and frame["image"] == str(image)
    assert image.read_bytes().startswith(b"P6\n256 224\n255\n")

    mixed = observe(issue("mixed.vti"), "--intent", "type=video,purpose=display,prefer=zstd|rgb565",
                    "--intent", "type=video,purpose=camera,facing=aft", "--frames", "3")
    assert mixed.returncode == 0, mixed.stdout + mixed.stderr
    events = [json.loads(line) for line in mixed.stdout.splitlines()]
    picks = {e["intent"]: e for e in events if e["event"] == "selection"}
    assert picks[0]["status"] == "ready" and picks[0]["tracks"] == [video_track], picks
    assert picks[1]["status"] == "unavailable" and not picks[1]["tracks"], picks
    assert [e["track"] for e in events if e["event"] == "frame"] == [video_track] * 3
    audio = observe(issue("audio.vti"), "--intent", "type=audio,purpose=sound", "--frames", "2")
    assert audio.returncode == 0, audio.stdout + audio.stderr
    events = [json.loads(line) for line in audio.stdout.splitlines()]
    assert [e["stream"] for e in events if e["event"] == "record"] == ["audio/main"] * 2
    assert not any(e["event"] == "frame" for e in events)
    print("Observer listed streams, selected display and sound, and kept an unavailable aft view separate.")


def check_media_traces(host_path, client_path, video_track):
    def frames(path, event):
        return {(row["generation"], row["sequence"]): row
                for line in path.read_text().splitlines()
                if (row := json.loads(line))["event"] == event}

    host = frames(host_path, "video_tx")
    client = frames(client_path, "video_rx")
    assert len(client) == 14
    for key, rx in client.items():
        tx = host[key]
        assert tx["frame"] == rx["frame"]
        assert 0 < tx["capture_ns"] <= tx["queued_ns"] <= tx["encode_start_ns"]
        assert tx["encode_start_ns"] <= tx["encode_end_ns"] <= tx["publish_ns"]
        assert 0 < rx["arrival_ns"] <= rx["decode_start_ns"] <= rx["decode_end_ns"] <= rx["present_ns"]
        assert tx["raw_bytes"] > 0 and rx["payload_bytes"] > 0
        assert (tx["compact_bytes"] > 0) == (video_track == "video/compact")
        assert tx["app_steps"] >= 1 and tx["app_step_ns"] > 0
        assert rx["observer"] and rx["video_sequence_missing"] == 0
    print("Matched 14 observer frames to host capture and encode timings.")


def check_network_reconnect(client_binary, invite, healthy_invite, port, env, discover=False):
    """Drop both UDP directions until the same client begins reconnecting."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as front, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as back:
        front.bind(("127.0.0.1", 0))
        back.connect(("127.0.0.1", int(port)))
        data = decode_invite(invite.read_text().strip())
        data[:2] = front.getsockname()[1].to_bytes(2, "big")
        token = encode_invite(data)
        blocked, finished = threading.Event(), threading.Event()

        def forward():
            client = None
            while not finished.is_set():
                readable, _, _ = select.select([front, back], [], [], 0.05)
                for incoming in readable:
                    payload, address = incoming.recvfrom(65535)
                    if incoming is front:
                        client = address
                        if not blocked.is_set():
                            back.send(payload)
                    elif client and not blocked.is_set():
                        front.sendto(payload, client)

        options = ["--intent", "type=video,purpose=display,prefer=zstd|rgb565"] if discover else ["--mute"]
        expected = "Presented 120 video frames." if discover else "Presented 120 frames"
        relay = threading.Thread(target=forward)
        relay.start()
        try:
            with subprocess.Popen(
                [client_binary, token, *options, "--follow", "--frames", "120"],
                env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            ) as client:
                try:
                    assert select.select([client.stdout], [], [], 5)[0], "client never connected"
                    assert client.stdout.readline().strip() == "QLINQ connected"
                    assert client.stdout.readline().strip() == "Playing quad-pad (generation 1)"
                    blocked.set()
                    healthy = subprocess.run(
                        [client_binary, "--invite-file", str(healthy_invite), "--mute", "--frames", "90"],
                        env=env, capture_output=True, text=True, timeout=4,
                    )
                    assert healthy.returncode == 0, healthy.stdout + healthy.stderr
                    assert "Presented 90 frames and received 0 PCM blocks." in healthy.stdout
                    assert select.select([client.stdout], [], [], 8)[0], "client never detected the outage"
                    assert client.stdout.readline().strip() == "QLINQ reconnecting"
                    blocked.clear()
                    out, err = client.communicate(timeout=12)
                    assert client.returncode == 0, out + err
                    assert "QLINQ connected" in out and expected in out, out + err
                finally:
                    if client.poll() is None:
                        client.kill()
        finally:
            finished.set()
            relay.join()


def run_test(host_binary, client_binary, probe, test_app=None, zstd="0"):
    video_track = "video/compact" if zstd == "1" else "video/main"
    with tempfile.TemporaryDirectory(prefix="vultitap-vt1-") as directory:
        path = Path(directory)
        if test_app is None:
            test_app = pattern_binary(host_binary)
        test_app = os.path.abspath(test_app)
        catalog_path = path / "catalog.ini"
        catalog_path.write_text(
            f"[app.quad-pad]\ntype = helper\nexecutable = {test_app}\n"
            "config.layout = quad-pad\n\n"
            f"[app.sensors]\ntype = helper\nexecutable = {test_app}\n"
            "profile = telemetry-v1\nconfig.kind = streams\n"
        )
        cert, key = loopback_identity(path)
        port = pick_port()
        env = dict(loopback_env(), SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
        listener = ["--listen-invites", port, cert, key, cert]
        # Advertising an address must not change where the listener binds.
        args = [*listener, "--catalog", str(catalog_path),
                "--advertise", "192.0.2.1", "--tls-name", "127.0.0.1", "--select", "quad-pad"]
        with running_host(host_binary, path, args, env) as admin:
            reply = admin("invite", "watch", "quad-pad")
            data = decode_invite(check_invite_export(reply, path, env))
            assert data[39 : 39 + data[2]] == b"192.0.2.1"
            data[39 : 39 + data[2]] = b"127.0.0.1"
            local = encode_invite(data)
            result = run([client_binary, local, "--mute", "--frames", "1"], env)
            assert result.returncode == 0, result.stdout + result.stderr

        expired = path / "expired.vti"
        subprocess.run([probe, "expiry", cert, str(expired)], env=env, check=True)
        assert expired.stat().st_mode & 0o777 == 0o600
        host_trace, client_trace = path / "host-trace.jsonl", path / "observer-trace.jsonl"
        args = [*listener, "--catalog", str(catalog_path), "--select", "quad-pad"]
        with running_host(host_binary, path, args, dict(env, VULTITAP_TRACE_FILE=str(host_trace))) as admin:
            def issue(name, role="watch", app="quad-pad", seat=None):
                invite_file = path / name
                issue_invite(admin, invite_file, role, app, seat)
                return invite_file

            def playback(args):
                return run([client_binary, *args, "--frames", "12"], env)

            live = admin("status")
            assert live["app"] == "quad-pad" and live["generation"] == 1, live
            check_discovery(client_binary, issue, path, env, video_track)

            invalid = path / "bad.vti"
            for bad_text in ("VT2-abcd", "VT1-!", "VT1-" + "A" * 7000):
                invalid.write_text(bad_text)
                failed = playback(["--invite-file", str(invalid)])
                assert failed.returncode and "Invalid VT1 invite" in failed.stderr

            invite_file = issue("live.vti")
            token = invite_file.read_text().strip()
            # Preserve the credential and trust anchor while changing the expected TLS name.
            data = decode_invite(token)
            offset = 39 + data[2]
            assert data[3] == len(b"wrong.tld")
            data[offset : offset + data[3]] = b"wrong.tld"
            wrong = encode_invite(data)
            failed = playback([wrong])
            assert failed.returncode and "QLINQ connected" not in failed.stdout

            result = playback([token])
            assert result.returncode == 0, result.stdout + result.stderr
            assert "Presented 12 frames and received" in result.stdout
            print(result.stdout, end="")
            subprocess.run([probe, "reject", str(invite_file)], env=env, check=True, timeout=10)

            # Deliver a fresh VT1 privately over an inherited pipe fd.
            fd_invite = issue("fd.vti").read_text().strip()
            rfd, wfd = os.pipe()
            try:
                os.write(wfd, (fd_invite + "\n").encode("ascii"))
                os.close(wfd)
                wfd = -1
                fd_res = subprocess.run(
                    [client_binary, "--invite-fd", str(rfd), "--frames", "12"],
                    env=env,
                    pass_fds=(rfd,),
                    capture_output=True,
                    text=True,
                    timeout=20,
                )
            finally:
                if wfd >= 0:
                    os.close(wfd)
                os.close(rfd)
            assert fd_res.returncode == 0, fd_res.stdout + fd_res.stderr
            assert "Presented 12 frames and received" in fd_res.stdout
            bad_fd = playback(["--invite-fd", "notanumber"])
            assert bad_fd.returncode and "Invalid VT1 invite" in bad_fd.stderr

            admin("video-fps", "10")
            stats = admin("stats")
            assert stats["video_fps_cap"] == 10 and stats["generation"] == 1
            assert not stats["streams_truncated"]
            tracks = {s["track"]: s for s in stats["streams"]}
            assert tracks[video_track]["type"] == "video" and tracks[video_track]["sent"] > 0
            assert tracks["audio/main"]["type"] == "audio" and tracks["audio/main"]["sent"] > 0
            audio, = admin("stats", "audio/main")["streams"]
            assert audio["track"] == "audio/main" and audio["sent"] >= tracks["audio/main"]["sent"]
            capped = run([client_binary, "--invite-file", str(issue("capped.vti")),
                          "--observe", "--sample-hz", "60", "--frames", "14"],
                         dict(env, VULTITAP_TRACE_FILE=str(client_trace)))
            assert capped.returncode == 0, capped.stdout + capped.stderr
            frames = [event for line in capped.stdout.splitlines()
                      if (event := json.loads(line))["event"] == "frame"]
            assert len(frames) == 14 and frames[-1]["stream"] == video_track, frames
            first, last = frames[1], frames[-1]
            elapsed = (last["pts_us"] - first["pts_us"]) / 1_000_000
            video_fps = (len(frames) - 2) / elapsed
            app_fps = (last["frame"] - first["frame"]) / elapsed
            assert 8 <= video_fps <= 12 and 55 <= app_fps <= 65, (video_fps, app_fps)
            assert not any('"event":"gap"' in line for line in capped.stdout.splitlines())
            print(f"Capped video: {video_fps:.1f} FPS published; app still {app_fps:.1f} FPS.")
            admin("video-fps", "0")
            assert admin("stats")["video_fps_cap"] == 0

            check_network_reconnect(
                client_binary, issue("network-reconnect.vti"), issue("healthy-viewer.vti"), port, env,
            )

            check_network_reconnect(
                client_binary, issue("intent-reconnect.vti"), issue("peer.vti"), port, env, discover=True,
            )

            check_revoke(admin, path, probe, env)

            denied = issue("watch.vti")
            subprocess.run([probe, "watch", str(denied)], env=env, check=True, timeout=10)

            race = issue("race.vti")
            command = [client_binary, "--invite-file", str(race), "--frames", "12"]
            with subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True) as a, \
                 subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True) as b:
                messages = [a.communicate(timeout=16), b.communicate(timeout=16)]
                assert sorted((a.returncode, b.returncode)) == [0, 1], messages
                assert sum("Presented 12 frames" in out for out, _ in messages) == 1
                assert sum("Invitation expired, revoked, or already used. Ask for a new one." in err
                           for _, err in messages) == 1

            spectator = issue("spectator.vti")
            player = issue("player.vti", "player", seat=2)

            def wait_line(process, expected):
                readable, _, _ = select.select([process.stdout], [], [], 12)
                assert readable, f"client did not report {expected}"
                assert process.stdout.readline().strip() == expected

            def start_client(invite):
                return subprocess.Popen(
                    [client_binary, "--invite-file", str(invite), "--mute"],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
                )

            with start_client(spectator) as watcher, subprocess.Popen(
                [probe, "player", str(player)], stdout=subprocess.PIPE, text=True, env=env,
            ) as joined:
                try:
                    wait_line(watcher, "QLINQ connected")
                    wait_line(joined, "Seat 2 input echoed after reconnect with a fresh grant")
                    busy = issue("busy.vti", "player", seat=2)
                    subprocess.run([probe, "busy", str(busy)], env=env, check=True, timeout=10)
                    members = admin("members")["members"]
                    player_id, = (m["id"] for m in members
                                  if m["online"] and m["player"] and m["name"] == "Player2Renamed")
                    admin("release-member-seat", str(player_id))
                    admin("nickname", str(player_id), "FormerPlayer")
                    member, = (m for m in admin("members")["members"] if m["id"] == player_id)
                    assert member["online"] and member["seat"] == 0 and member["name"] == "FormerPlayer"
                    admin("remove-member", str(player_id))
                    assert joined.wait(timeout=12) == 0
                    assert watcher.poll() is None
                finally:
                    watcher.terminate()
                    if joined.poll() is None:
                        joined.terminate()

            selected = admin("select", "sensors")
            assert selected["generation"] == 2, selected
            telemetry = run([client_binary, str(issue("sensors.vti", app="sensors")),
                             "--observe", "--data-schema", "samples-v1",
                             "--intent", "type=data,purpose=telemetry,aggregation=combined",
                             "--frames", "3"], env)
            assert telemetry.returncode == 0, telemetry.stdout + telemetry.stderr
            events = [json.loads(line) for line in telemetry.stdout.splitlines()]
            assert not any(e["event"] == "frame" for e in events), events
            records = [e for e in events if e["event"] == "record"]
            assert len(records) == 3, events
            stats = admin("stats")
            tracks = {s["track"]: s for s in stats["streams"]}
            assert stats["generation"] == 2 and video_track not in tracks
            assert tracks["sensors/summary"]["type"] == "data"
            assert tracks["sensors/summary"]["sent"] >= len(records)
            assert admin("stats", "audio/main")["streams"] == []
            for record in records:
                assert record["generation"] == 2 and record["stream"] == "telemetry/samples"
                payload = json.loads(record["data"])
                assert payload["speed_mm_s"] > 0 and payload["battery_mv"] > 0
            print("Telemetry-only observer received speed and battery samples.")
            panel = run([client_binary, str(issue("rear.vti", app="sensors")),
                         "--intent", "type=video,purpose=camera,facing=aft,prefer=zstd|rgb565",
                         "--frames", "3"], env)
            assert panel.returncode == 0, panel.stdout + panel.stderr
            assert "Presented 3 video frames." in panel.stdout and "Claimed seat" not in panel.stdout
        check_media_traces(host_trace, client_trace, video_track)
    print("VT1 checks passed: admission, Seat 2 input, busy seat, reconnect and member removal.")


if __name__ == "__main__":
    run_test(*sys.argv[1:])
