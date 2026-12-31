# Using Vultitap

**Already have an invite?** With Vultitap installed, run `vultitap-client`
and paste the `VT1-` token, or run `vultitap open ~/Downloads/guest.vti`
with the file you received. You don't need to set up a host. If building
from source, follow steps 1 and 2 below and use `build/vultitap open`.

| I want to... | Start here |
| --- | --- |
| Try Vultitap on one computer | [Getting started](#getting-started) |
| Play from a second device | [Share on your local network](#share-on-your-local-network) |
| Manage a headless host from my laptop | [Pair a managing device](#pair-a-managing-device) |
| Invite friends or approve requests | [Manage guests](#manage-guests) |
| Share one feed with several LAN viewers | [Try multicast](#try-multicast) |
| Send a new app to the host | [Deploy an app over QLINQ](#deploy-an-app-over-qlinq) |
| Fix a problem | [Troubleshooting](#troubleshooting) |

## Getting started

You'll start a four-player test card, join as Player 1 and see your
key presses light up on screen. Everything runs on one computer. You need
a terminal, a keyboard and a display. No account or second device is
required. There's a terminal-only option in step 4.

### 1. Install the tools

Choose one set of commands. The host needs a C11 compiler, GNU Make,
Git and OpenSSL development files. The graphical client uses SDL3.
The examples use `jq` to read the host's replies.

**Fedora**

```sh
sudo dnf install gcc make git pkgconf-pkg-config openssl openssl-devel SDL3-devel jq
```

**Debian or Ubuntu**

```sh
sudo apt update
sudo apt install build-essential git pkg-config openssl libssl-dev libsdl3-dev jq
```

If your release lacks `libsdl3-dev`, omit it for a host-only build.
For a client, install SDL3 development files and check that
`pkg-config --modversion sdl3` prints a 3.x version. SDL2 won't work.

**macOS with Homebrew**

If needed, run `xcode-select --install` and finish the installer first.
Use the same terminal for the exports and the build.

```sh
brew install make pkgconf openssl@3 sdl3 jq
export PATH="$(brew --prefix make)/libexec/gnubin:$(brew --prefix openssl@3)/bin:$PATH"
export PKG_CONFIG_PATH="$(brew --prefix openssl@3)/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
```

### 2. Get the source and build

For a new checkout, run these commands. If you already have the source,
open a terminal in the folder containing `Makefile` and skip the clone.

```sh
git clone https://github.com/sleepybishop/vultitap.git
cd vultitap
```

From the checkout root, build the host and client. Stay in this directory
for the rest of the guide.

```sh
git submodule update --init --recursive
make portable client
ls build/vultitap*
```

Look for `vultitap` (launcher), `vultitap-host`, `vultitap-admin`,
`vultitap-test-app` and `vultitap-client`. The first build also compiles
QLINQ. A dedicated host can use `make portable` and skip SDL3. Build the
client on the device where you'll watch or play.

### 3. Start the test card

```sh
build/vultitap run --state-dir build/demo --port 43015 \
  --app quad-pad --helper build/vultitap-test-app --config layout=quad-pad
```

Look for `Running quad-pad`. The launcher starts a background host on
loopback and returns you to the prompt. The window opens in the next step.
Running the command again reuses the host and app.

The demo keeps its identity, catalog and private control socket in
`build/demo`. Use this disposable directory only for practice. Cleaning
the build can erase it.

### 4. Join and try the controls

Copy the entire block. It creates a player invite and sends it straight to
the client. There's no token to copy or save.

```sh
build/vultitap-admin --socket build/demo/control.sock invite player quad-pad |
  jq -er .token | build/vultitap-client --invite-fd 0
```

Click the window to focus it. Look for color bars, a moving marker and
four controller panels. Press **Z** or an arrow key. The corresponding
button on the first free controller should light up. A periodic flash
and click let you check picture and sound together.

| Action | How |
| --- | --- |
| Play | Use a gamepad, or the arrow keys, **Z X C A S D**, **Enter** and **Right Shift**. |
| See who's connected | Press **Esc**, choose **Participants** and press **Enter**. |
| Change seats | Press **Esc** and choose **Take Player** for a free seat. Losing window focus releases control. |
| Toggle fullscreen | Press **F11**. |
| Disconnect | Choose **Leave session** in the **Esc** menu or close the window. The host keeps running. |

**No display?** With the client built, run this instead. It prints two
`frame` events and saves the most recent picture in `build/latest.ppm`.
Observer mode takes no seat.

```sh
build/vultitap-admin --socket build/demo/control.sock invite watch quad-pad |
  jq -er .token | build/vultitap-client --invite-fd 0 --observe \
    --frames 2 --sample-file build/latest.ppm
```

### 5. Add a spectator, then finish

For a terminal-only session, skip to the shutdown command below.

Leave the player open. In a second terminal in the same folder, run
the following to watch the same app. The spectator can't send input.
Click back into the player window to resume control.

```sh
build/vultitap-admin --socket build/demo/control.sock invite watch quad-pad |
  jq -er .token | build/vultitap-client --invite-fd 0 --mute
```

Close both windows. Shut down the demo host and look for `shutting down`.

```sh
build/vultitap-admin --socket build/demo/control.sock shutdown
```

To play again, repeat steps 3 and 4. Each join needs a fresh invite.

## Share on your local network

Use two computers on the same network. The **host** runs the app. The
**guest** needs the launcher and a compatible client. Use matching
Vultitap builds. The following example uses the bundled test card.

### 1. Host - choose a reachable address

Find the host's IPv4 address on its active Wi-Fi or Ethernet connection.
On Linux try `ip -br -4 addr`. On macOS open **System Settings > Network**
and check the active connection's details. Use the address of that
interface, for example `192.168.1.42`. A guest on another device can't
reach the host at `127.0.0.1`.

Replace the example IP below **before the first launch**. This uses a
fresh, persistent directory outside the checkout so the host creates
its identity for the LAN address. Allow inbound **UDP 43016** from the
local network if the host firewall asks.

```sh
build/vultitap run --state-dir "$HOME/.vultitap-lan" \
  --bind 192.168.1.42 --port 43016 --set-default \
  --app quad-pad --helper build/vultitap-test-app --config layout=quad-pad
build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" status |
  jq '{app, switching, selection}'
```

Wait for `app` to be `quad-pad`, `switching` to be `false` and
`selection.result` to be `ok`. The owner socket lets you manage the host
locally without pairing. Keep the state directory private.

### 2. Host - create a guest invite

Run this once per guest, choosing a new filename each time. The subshell
keeps the file private and refuses to overwrite an existing file.

```sh
(
  umask 077
  set -C
  build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" \
    invite player quad-pad | jq -er .token > guest.vti
)
```

Send `guest.vti` privately to the guest. Use `watch` in place of `player`
for a spectator. Invites are single-use and expire in 15 minutes by
default. A player can request a seat. A busy seat stays with its holder.

### 3. Guest - open the invite

Save the file in Downloads. From your checkout, run the following. Adjust
the path if you saved the file elsewhere.

```sh
build/vultitap open "$HOME/Downloads/guest.vti" --remember game-night
```

You should see the same test card as in the local demo. If you have a
token instead of a file, open `build/vultitap-client` and paste it on the
launch screen. Choose one way to join. Redeeming the invite consumes it.

After leaving, a guest who used `--remember` can return to the live
session without asking for another invite.

```sh
build/vultitap return game-night
```

Returning as a player requires a fresh seat. A host restart or membership
removal ends saved access. Use `build/vultitap forget-return game-night`
to remove the local record.

### 4. Host - stop and restart

Leave the host running if you want to pair a managing device next.
When you're done, stop the host from its own terminal.

```sh
build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" shutdown
```

To restart later, run this in the foreground.

```sh
build/vultitap-host --state-dir "$HOME/.vultitap-lan"
```

`--set-default` in step 1 saved `quad-pad` as the startup app. Keep
the helper executable at its original path. Starting the host at
system boot is a separate OS setting. Use another terminal for owner
commands while the foreground host runs.

## Pair a managing device

Pair a laptop once to manage the LAN host without returning to its
terminal for each guest. Skip this for ordinary players and spectators.

| File | Who gets it | What it does |
| --- | --- | --- |
| `.vti` | One guest | Joins a running session once. |
| `.vtp` | A trusted manager | Creates a persistent management profile when redeemed. |
| `.vtc` | A prospective guest | Lets someone request access when requests are enabled. |

### 1. Host - issue an operator pairing

With the LAN host running, create a private file and transfer it to the
laptop. The default operator can manage sessions and deploy approved
apps. Only give owner authority to someone you trust to approve native
code and manage the device itself.

```sh
(
  umask 077
  set -C
  build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" \
    pair-create laptop | jq -er .token > laptop.vtp
)
```

### 2. Laptop - save the host

From the laptop's checkout, pair once and give the device a local name.

```sh
build/vultitap pair "$HOME/Downloads/laptop.vtp" --name living-room
build/vultitap hosts
build/vultitap status living-room --json | jq '{role, app, online_count, target}'
```

Look for `role=operator` in the pairing confirmation and `quad-pad` in
the status. Pairing survives a host restart. Future commands use
`living-room`. You can discard the redeemed pairing file.

### 3. Laptop - choose what to do

Run one command at a time. Close the client window to get the prompt back,
or use another terminal in the same checkout.

| Goal | Command |
| --- | --- |
| Join the current app | `build/vultitap play living-room` |
| Watch without claiming a seat | `build/vultitap watch living-room` |
| Check the running test card | `build/vultitap message living-room ping` should print `pong`. |
| Stop the app and keep the host available | `build/vultitap stop living-room` |
| Start the installed card again | `build/vultitap run-on living-room quad-pad` |

Switching apps affects everyone. The session stays connected, seats
are released and clients need a compatible view for the next app.
Use `build/vultitap forget living-room` only when you want to remove
the saved device from this laptop.

## Manage guests

Start with a paired laptop and a running app. Choose a direct invite for
one visit or a reusable contact if guests should be able to ask to join.

### Send a direct invite

On the laptop, choose one command per guest. The second asks for Player 2
when the guest joins. Use an available app ID in place of `quad-pad` if
you switched apps.

```sh
build/vultitap invite living-room watch quad-pad --out spectator.vti
build/vultitap invite living-room player quad-pad --seat 2 --out player2.vti
```

Send each file privately to its intended guest. The guest opens it with
`build/vultitap open` followed by its path. For a five-minute invite,
add `--ttl 300`. To let someone follow the active app without an app
hint, omit the app ID. A hint selects the initial view. Membership lasts
across app switches, so remove a guest before switching to a private app.

### Let a guest ask to join

1. **Laptop.** Enable requests and create a contact. Allow inbound UDP
   43017 on the host from the guest's network as well as the session port
   43016. Send `living-room.vtc` to the guest. It grants no access by itself.

   ```sh
   build/vultitap join-requests living-room on 43017
   build/vultitap contact living-room --out living-room.vtc
   ```

2. **Guest.** Save the file in Downloads. Ask to watch, or change `--watch`
   to `--play`. Leave the terminal open and tell the operator the displayed
   code.

   ```sh
   build/vultitap request-join "$HOME/Downloads/living-room.vtc" --watch --name Alex
   ```

3. **Laptop.** List pending requests. Match the guest's code and name.
   Check `ttl_s` for time remaining. If it expires, ask them to try again.

   ```sh
   build/vultitap join-requests living-room
   ```

4. **Laptop.** Replace `7` below with the matching request's `id`.
   Approving launches the guest's client. Use `player` to allow play
   or `build/vultitap decline living-room 7` to decline.

   ```sh
   build/vultitap approve living-room 7 watch
   ```

Keep the contact for next time. To stop accepting new requests, run
`build/vultitap join-requests living-room off`.

### Free a seat or end access

Use `build/vultitap invites living-room` to get a **pending invite ID**.
Use `build/vultitap members living-room` for a **member ID** after the
guest joins. Substitute the correct ID for the example number.

| What you want | Command on the laptop |
| --- | --- |
| Cancel unused invite 3 | `build/vultitap revoke-invite living-room 3` |
| Let member 5 keep watching but free the seat | `build/vultitap release-seat living-room 5` |
| Disconnect member 5 and end their return access | `build/vultitap remove-member living-room 5` |

## Try multicast

Start with a working LAN session. Unicast is the default. When several
viewers want the same media, source-specific multicast (SSM) lets the
host send a single copy on networks that support it. Each viewer still
needs a separate invite and keeps its own unicast connection for input,
control and feedback. Unicast and multicast viewers can join together.

QLINQ pairs multicast with inline forward error correction (FEC) so
viewers recover lost packets locally without sending retransmit storms
back to the host. If a viewer's network path drops SSM, QLINQ falls back
to unicast for that client automatically without interrupting the rest
of the session.

1. **Host.** Wait until everyone's finished, then shut down the LAN host.
   Restart with the saved state and an unused multicast port. Replace
   `192.168.1.42` with the host's LAN address. Leave this terminal open.

   ```sh
   build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" shutdown
   build/vultitap-host --state-dir "$HOME/.vultitap-lan" \
     --multicast-group 232.42.42.25 --multicast-port 43018 \
     --multicast-interface 192.168.1.42
   ```

2. **Paired laptop.** Run `build/vultitap invite living-room watch quad-pad --out screen.vti`
   and send the new invite to the viewer. Repeat with a different name
   for each additional viewer.
3. **Viewer.** Allow incoming multicast on UDP 43018. Use the viewer's
   own LAN address in place of `192.168.1.55`. Omit everything after
   the filename to use unicast.

   ```sh
   build/vultitap open "$HOME/Downloads/screen.vti" -- \
     --multicast --multicast-interface 192.168.1.55
   ```

4. **Host.** In another terminal, check delivery while viewers are
   connected. Run this twice a few seconds apart.

   ```sh
   build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" stats |
     jq '{multicast, group_native_packets_sent, group_fallbacks, video_deadline_skips}'
   ```

An increasing `group_native_packets_sent` means the host is sending
multicast. Check playback on each viewer. A fallback means a receiver
switched to unicast. If needed, check the selected network interfaces
and whether the network carries SSM. To return to the original setup,
restart the host without the multicast flags.

### Loss recovery and deadlines

Live video streams use inline FEC and a finite delivery deadline (`100 ms`
by default) so lost packets are repaired without waiting a round-trip and
late frames are dropped instead of piling up behind congestion. Control,
inputs and session state remain reliable.

- Set `VULTITAP_VIDEO_DEADLINE_MS` (`1` to `1000`) on the host to tighten
  or relax the per-frame video deadline. Watch `video_deadline_skips` in
  `vultitap-admin stats` to see whether frames are being dropped for
  lateness.
- Set `VULTITAP_AUDIO_FEC=1` on the host to protect Opus audio with
  inline FEC on lossy Wi-Fi or WAN links. This requires a codec-enabled
  build (`CODECS=1`, built with FFmpeg and Opus development libraries);
  lean `CODECS=0` hosts reject the setting.

## Deploy an app over QLINQ

Try sending a two-player version of the test card while the four-player
app runs. The host owner approves the exact executable. An operator
uploads and installs it. You decide when to switch.

### 1. Laptop - identify the build

Check the host target before sending code. This example assumes your
laptop's test helper runs on the host. For a different target, use a
helper built for that host in both the measurement and upload steps.

```sh
build/vultitap status living-room --json | jq .target
openssl dgst -sha256 build/vultitap-test-app
wc -c < build/vultitap-test-app
```

Give the owner the SHA-256 digest (64 hex characters) and the byte count.
The owner should verify them against a build they trust. The helper runs
with the host account's permissions.

### 2. Host - approve the file and pair the deployment tool

Paste the digest and byte count in place of the two example values.
This approves the app ID `dual-pad` and its two-controller layout.

```sh
build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" \
  approve-app dual-pad sha256=PASTE_DIGEST bytes=PASTE_COUNT config.layout=dual-pad
```

Look for `"approved":"dual-pad"`. `vultitap-admin` uses its own profile
file for uploads, separate from the launcher's saved host. Create a
**new** operator pairing for it once, then send the file privately to
the laptop. The earlier pairing was consumed by the launcher.

```sh
(
  umask 077
  set -C
  build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" \
    pair-create deployer | jq -er .token > deployer.vtp
)
```

### 3. Laptop - upload and install

Redeem the pairing once. Keep the resulting profile private and outside
your checkout. Reuse it for later uploads.

```sh
build/vultitap-admin pair "$HOME/Downloads/deployer.vtp" --profile "$HOME/.vultitap-deploy.profile"
```

Upload the same file you measured. Look for `"transfer":"committed"` or
`"transfer":"have"` when the host already has it. Stop if the upload fails.

```sh
build/vultitap-admin --profile "$HOME/.vultitap-deploy.profile" \
  push-app dual-pad build/vultitap-test-app
```

Install the approved definition and check that `dual-pad` appears in the
installed catalog. The active app is still `quad-pad`.

```sh
build/vultitap-admin --profile "$HOME/.vultitap-deploy.profile" deploy-app dual-pad
build/vultitap apps living-room --json | jq .installed.apps
```

### 4. Laptop - switch and verify

Warn anyone playing, then confirm the switch at the prompt.

```sh
build/vultitap run-on living-room dual-pad
build/vultitap status living-room --json | jq '{app, selection, running_artifact_sha256}'
build/vultitap play living-room
```

Check for `dual-pad`, `selection.result` of `ok`, the digest from step 1
and two controller panels. To switch back, close the client and run
`build/vultitap run-on living-room quad-pad`. The saved startup app is
unchanged.

**Using an app bundle?** Install Zstandard development files and build
the host with `make VTAP=1 portable` before starting it. Confirm that
`target.artifact_formats` includes `vtap-v1`. Measure the whole `.vtap`
file, add `format=vtap-v1` to the approval and upload the bundle in
step 3. Use the bundle's app ID and settings throughout.

## Troubleshooting

| If you see... | Try this |
| --- | --- |
| Missing QLINQ or cmsgpack headers | Run `git submodule update --init --recursive` from the repository root, then build again. |
| SDL3 missing | Check `pkg-config --modversion sdl3` in the same terminal as `make`. Install the development package if missing. |
| `could not open QLINQ listener` | Check the bind address belongs to the host and the UDP port is free. Look in `build/demo/host.log` or `$HOME/.vultitap-lan/host.log` for launcher errors. |
| No control socket | Use the same state directory you started with. Run `build/vultitap-admin --socket build/demo/control.sock status` for the local demo. Restart the host if it stopped. |
| Guest can't connect | Check that the host is running, the invited address is reachable and UDP 43016 is allowed. A loopback invite only works on the host. For a fresh LAN setup, use the separate LAN directory and issue a new invite. |
| Invite rejected or file already exists | Check the file type, create a fresh invite with a new filename and redeem it once. |
| Connected but waiting for an app | Check `build/vultitap status living-room --json`. Start the hinted app, or issue an invite for the running app. |
| Picture works but controls don't | Focus the player window and check **Esc > Participants**. A watch invite is read-only. A player can take an available seat. |
| Audio device fails | Append `--mute` to the client command. With the launcher use `build/vultitap open guest.vti -- --mute` on a fresh invite. |
| `could not query host app lists` | On a new host the approval catalog may not exist yet. Use `status` for the running app or `build/vultitap-admin --socket "$HOME/.vultitap-lan/control.sock" list` locally. Retry `apps` after the first approval. |
| Upload or selection fails | Check the exact file, digest, size, app ID and host target. Inspect `selection.error` in `status`. Return to `quad-pad` while correcting the new build. |
