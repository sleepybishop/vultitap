#!/bin/sh
# Check the linked frontend and every SDK member, including unused objects.
set -eu
nm=$1
shift
for file do
    symbols=$("$nm" -g "$file")
    is_archive=0
    case "$file" in *.a) is_archive=1 ;; esac
    # Accept Mach-O's leading underscore and ELF symbol versions.
    printf '%s\n' "$symbols" | awk -v file="$file" -v is_archive="$is_archive" '
        {
            name = $NF
            sub(/^_/, "", name)
            sub(/@.*/, "", name)
            if (name ~ /^vt_(net_host_|session_|router_|invites_|invite_write_file$|operators_|transfer_|app_runner_|outputs_net_|stream_source_|wake_|spawn_|provision_|catalog_store_|artifact_|vtap_|display_|control_|join_requests_|admin_|upload_|ipc_(read|write|send|flush|drop|latest|enqueue|pending|queue_free))/ ||
                name ~ /^(posix_spawn.*|waitpid|socketpair|eventfd.*)$/ ||
                (is_archive && name == "pipe2")) {
                print file ": unexpected host dependency " name
                failed = 1
            }
            if (is_archive && name ~ /^vt_(client_prefs_|pad_button_|sdl_|av_sync_)/) {
                print file ": unexpected viewer UI dependency " name
                failed = 1
            }
        }
        END { exit failed }
    '
done
echo 'Client and SDK are free of host session and helper-process symbols.'
