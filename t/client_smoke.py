"""Run the SDL3 client against the actual QLINQ host with dummy A/V devices."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile

from host_service import issue_invite, loopback_env, running_host, write_pattern_catalog
from provision_smoke import pick_port


def main(host_binary, client_binary, mode=None):
    with tempfile.TemporaryDirectory(prefix="vultitap-client-") as directory:
        path = Path(directory)
        env = dict(loopback_env(), SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
        env["VULTITAP_CODECS"] = {None: "0", "--codecs": "1"}[mode]
        codecs = mode is not None
        trace = path / "client.jsonl"
        host_trace = path / "host.jsonl"
        catalog = write_pattern_catalog(path, host_binary, "video-only")
        with catalog.open("a") as config:
            config.write("config.audio = 0\n")
        args = ["--state-dir", str(path), "--catalog", str(catalog),
                "--port", pick_port(), "--select", "quad-pad"]

        def watch(admin, app, delay=0):
            invite = path / f"{app}-{delay}.vti"
            issue_invite(admin, invite, app=app)
            result = subprocess.run(
                [client_binary, "--invite-file", invite, "--frames", "12",
                 "--playout-ms", str(delay)],
                env=dict(env, VULTITAP_TRACE_FILE=str(trace)),
                capture_output=True, text=True, timeout=15,
            )
            if result.returncode:
                raise RuntimeError(result.stdout + result.stderr)
            records = [json.loads(line) for line in trace.read_text().splitlines()]
            video = [row for row in records if row["event"] == "video_rx"]
            assert len(video) == 12 and "Presented 12 frames" in result.stdout, result.stdout
            if app == "video-only":
                assert "received 0 PCM blocks" in result.stdout
                assert all(a["sequence"] < b["sequence"] for a, b in zip(video, video[1:]))
            else:
                if codecs:
                    assert "Opus blocks" in result.stdout
                # The helper timestamps audio with host time, independently
                # of its zero-based sample counter. Both codecs must keep it.
                audio = [row for row in records
                         if row["event"] == "audio_rx" and row["pts_ns"]]
                assert audio, result.stdout
                for row in audio:
                    duration = row["samples"] * 1_000_000_000 // row["sample_rate"]
                    assert row["pushed_end_ns"] == row["pts_ns"] + duration, row
            if codecs:
                assert all(row["codec"] == "h264" for row in video)
            print(result.stdout, end="")
            return video

        with running_host(host_binary, path, args, dict(env, VULTITAP_TRACE_FILE=str(host_trace))) as admin:
            assert admin("status")["app"] == "quad-pad"
            video = watch(admin, "quad-pad")
            watch(admin, "quad-pad", 40)
            admin("select", "video-only")
            watch(admin, "video-only", 250)
        if codecs:
            # The decoder can replace a decoded keyframe with a newer frame
            # before SDL presents it. Verify the start of the encoded chain.
            first = next(row for line in host_trace.read_text().splitlines()
                         if (row := json.loads(line))["event"] == "video_tx"
                         and row["h264_bytes"] and row["h264_send"] in (0, 1, 3))
            assert first["keyframe"] and first["h264_sequence"] <= video[0]["sequence"], first
            assert video[0]["keyframe"] or video[0]["decoder_output_replaced"] > 0, video[0]


if __name__ == "__main__":
    main(*sys.argv[1:])
