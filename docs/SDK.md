# Build a Vultitap app

Give a rover a battery gauge. The rover publishes its charge twice a second.
A dashboard joins with a watch invite and warns you when the charge drops
to 20%. You can change the warning threshold or build a second dashboard
while the rover keeps running.

The first project uses a simulated battery, one terminal and two small C
programs. It runs entirely on your machine, without a display or special
hardware.

| Build this | Start with | Your code decides |
| --- | --- | --- |
| An app on the host | `vultitap-app` | What to publish, which inputs to accept and how the app behaves |
| A viewer, controller or agent | `vultitap-client` | Which streams to subscribe to and how to use them |

Vultitap runs the app in a separate process called a **helper**. The host
handles connections, invites and permissions. The helper and the dashboard
agree on a one-byte format called `battery-v1`, where each reading is an
unsigned value from 0 to 100.

Start with the [working demo](#getting-started). Then explore
[app design](#design-your-app), [streams and media](#publish-streams),
[controls and messages](#let-people-and-agents-interact),
[client behavior](#build-a-client), [stream graphs](#combine-sessions-in-one-app)
or [packaging](#package-and-ship).

## Getting started

### 1. Install the build tools

You'll need Git, a C11 compiler, GNU Make, `pkg-config` and OpenSSL
development files. The demo uses `jq` to pass an invite to the dashboard.
Pick the commands for your system.

**Debian or Ubuntu**

```sh
sudo apt update
sudo apt install build-essential git pkg-config libssl-dev jq
```

**Fedora**

```sh
sudo dnf install gcc make git pkgconf-pkg-config openssl-devel jq
```

**macOS with Homebrew**

Install Apple's Command Line Tools first if needed with
`xcode-select --install`. Once the installer finishes, run the following
in the terminal you'll use for the project.

```sh
brew install make pkgconf openssl@3 jq
export PATH="$(brew --prefix make)/libexec/gnubin:$PATH"
export PKG_CONFIG_PATH="$(brew --prefix openssl@3)/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
```

### 2. Build the host and stage the SDK

If you need a checkout, run `git clone https://github.com/sleepybishop/vultitap.git`
and then `cd vultitap`. Run all remaining commands
from the directory containing `Makefile`, `src/` and `docs/`. Keep this
terminal open so the paths you set below stay available. Use a checkout
path without spaces for the shell commands that expand `pkg-config` flags.

```sh
git submodule update --init --recursive
make CODECS=0 portable sdk-stage
export PKG_CONFIG_PATH="$PWD/build/sdk/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --modversion vultitap-app vultitap-client
```

You should see two version numbers. `portable` builds the local host and
command-line tools. `sdk-stage` puts headers, static libraries and
`pkg-config` files in `build/sdk`. This example sends data, so it skips
FFmpeg and Opus with `CODECS=0`. Neither SDK requires SDL.

### 3. Compile the two programs

The complete sources are in `docs/examples/`. Build them in a private
temporary directory. Keep your code outside `build/sdk` because staging
the SDK again replaces its contents.

```sh
demo=$(mktemp -d /tmp/vultitap-sdk.XXXXXX)
echo "$demo"
cc -std=c11 docs/examples/battery.c -o "$demo/battery" \
  $(pkg-config --cflags --libs vultitap-app)
cc -std=c11 docs/examples/dashboard.c -o "$demo/dashboard" \
  $(pkg-config --cflags --libs vultitap-client)
```

The compiler normally finishes without printing anything. Save the path
printed by `echo` in case you close the terminal before stopping the host.

### 4. Start the battery app

The launcher starts a local host, gives it its own identity in
`$demo/device` and starts the helper. The helper needs the sockets that
the host supplies at launch.

```sh
build/vultitap run --state-dir "$demo/device" --port 43019 \
  --app battery --helper "$demo/battery" --profile telemetry-v1
```

Look for `Running battery`. The host stays in the background and listens
only on this machine. You can now use the same terminal to join it.

### 5. Read the battery

Issue a single-use watch invite. The pipe delivers the token directly
to the dashboard on standard input.

```sh
build/vultitap-admin --socket "$demo/device/control.sock" invite watch battery |
  jq -er .token | "$demo/dashboard"
```

The dashboard prints six readings in about three seconds, then exits.
The battery cycles continuously, so your first value may differ.

```text
Rover battery   22%
Rover battery   21%
Rover battery   20%  LOW
Rover battery   19%  LOW
Rover battery   18%  LOW
Rover battery   23%
```

### 6. Make it yours

Make a copy of the dashboard so you can compare both versions.

```sh
cp docs/examples/dashboard.c "$demo/early-warning.c"
echo "$demo/early-warning.c"
```

Open the printed path in your editor. Change `LOW_PERCENT = 20` to
`LOW_PERCENT = 22` and save the file. Compile and run your new client.

```sh
cc -std=c11 "$demo/early-warning.c" -o "$demo/early-warning" \
  $(pkg-config --cflags --libs vultitap-client)
build/vultitap-admin --socket "$demo/device/control.sock" invite watch battery |
  jq -er .token | "$demo/early-warning"
```

You should now see `LOW` at 22%. Run the original dashboard again with
the command from step 5 and its threshold is still 20%. Each client
decides what the same reading means to its user.

### 7. Ask the app a question

The dashboard listens continuously. Sometimes you only want one answer.
Ask the running app for a reading through the owner socket.

```sh
build/vultitap-admin --socket "$demo/device/control.sock" app-message level
```

Look for a reply such as `{"ok":true,"reply":"21%"}`. Replace `level`
with `unknown` to see the app reject an unsupported request. Both
operations leave the stream running. The host knows how to route this
request. The meaning of `level` lives entirely in `battery_message`.

### Stop the demo

When you're finished, shut down just this host.

```sh
build/vultitap-admin --socket "$demo/device/control.sock" shutdown
```

Expect `"message":"shutting down"`. To run it again, repeat steps 4 and 5.
Copy any work you want to keep out of the temporary directory.

## How the two programs fit together

### Publish a reading

Open `docs/examples/battery.c`. The entry point calls `vt_helper_run` with
the app's callbacks. In `battery_open`, the helper describes one stream.

```c
const vt_stream_offer offer = {
    .name = "rover/battery/raw",
    .stream = "rover/battery",
    .label = "Rover battery",
    .type = QLINQ_CONTENT_DATA,
    .purpose = "telemetry",
    .schema = "battery-v1",
    .delivery = QLINQ_DELIVERY_DATAGRAM,
    .queue_mode = VT_STREAM_QUEUE_LATEST,
};
```

`stream` identifies what a client wants. `name` identifies the particular
track that carries it. `label` is what the dashboard prints. The host
assigns each run of an app a **generation**. The helper passes that value
unchanged when declaring streams and posting readings.

`battery_step` calculates each reading, publishes it, then schedules the
next wake-up half a second later.

```c
app->percent = (uint8_t)(23 - app->sequence % 6);
++app->sequence;
if (!vt_stream_source_post(app->streams, app->generation, 0, app->sequence,
                           now_ns, false, &app->percent,
                           sizeof(app->percent))) {
  return -1;
}
*next_wake_ns = now_ns + UINT64_C(500000000);
```

Slot `0` is the first offer in the declaration. Each sample gets an
increasing sequence number and a monotonic timestamp in nanoseconds.
`false` means the sample has no video keyframe flag. A newer reading can
replace an unsent one. If a datagram goes missing, the next reading still
gives the dashboard the current charge.

### Subscribe and react

Open `docs/examples/dashboard.c`. The dashboard tells the client SDK
which stream it wants and which data format it can read.

```c
const vt_stream_intent want = {
    .type = QLINQ_CONTENT_DATA,
    .stream = "rover/battery",
};
const vt_data_schema accepts = {.schema = "battery-v1"};
```

`vt_client_config` pairs this request with the `show_battery` callback.
`observe` skips seat requests and `discover` lets the client select streams
from the app's catalog. The host enforces the watch invite's read-only
access. An empty codec field accepts unencoded data.

After connecting with `vt_client_connect_invite`, the dashboard calls
`vt_client_step` in a loop. Each call services the connection and delivers
ready records. `show_battery` checks the payload length and value before
printing. The SDK owns the buffers. To keep any data, copy it before
returning from the callback.

## Troubleshooting the demo

| Symptom | What to do |
| --- | --- |
| Missing QLINQ or cmsgpack files | Run the submodule command from step 2, then rebuild. |
| `pkg-config` can't find a library | Run the export and version check from step 2 in the current terminal. Check that `build/sdk/lib/pkgconfig` contains both `.pc` files. |
| The helper exits immediately | Start it through `build/vultitap run` as in step 4. If your system blocks executables in `/tmp`, repeat step 3 with `demo=$(mktemp -d "$HOME/vt.XXXXXX")`. |
| The host can't open its listener | Choose a free UDP port in step 4. The invite carries the port automatically. |
| The terminal closed while the host was running | From the checkout root, restore `demo` to the directory printed in step 3. Check `build/vultitap-admin --socket "$demo/device/control.sock" status` before continuing. |
| The dashboard waits or exits early | Run the whole pipeline in step 5 for a fresh invite. Check that the host's active app is `battery` and both programs agree on `rover/battery` and `battery-v1`. After connecting, the dashboard waits up to ten seconds for six readings. |

## What to build next

- **Have a sensor?** Replace the simulated percentage in `battery_step`
  with a real reading. Keep the same byte format and both dashboards work.
- **Building an agent?** Have `show_battery` detect when the charge crosses
  the warning threshold. Queue one notification per crossing so the client
  can keep servicing the session while your program delivers the alert.
- **Want a second gauge?** Add a temperature offer and a second intent.
  Give temperature its own schema and use the callback's `offer` to choose
  the right decoder.

## Design your app

Start with a user action. Suppose a teammate wants to see a rover's
battery level, select a camera and save a bookmark when something
interesting happens. Those three actions have different lifetimes.

| User need | Primitive | What your app decides |
| --- | --- | --- |
| See the current charge | Latest-value stream | Units, update rate and how to represent missing readings |
| Record every change of operating mode | Ordered data stream | Event format and how a recorder recovers from a gap |
| Look through the rear camera | Client subscription | Which cameras are available and what each one shows |
| Steer the rover | Seat or named input | What each control does and how to return it to neutral |
| Save a bookmark | Request and private reply | How to validate the request and identify the saved bookmark |

Selecting a camera changes one client's subscriptions. Turning a physical
camera changes the world for everyone and needs an authorized input.
Decide which interaction you mean before you write the first callback.

### Follow the lifetime of a helper

Start from `docs/examples/battery.c`. Define `struct vt_app` for your
state, fill in `vt_app_ops_v1` with `.version = VT_APP_VERSION` and call
`vt_helper_run` from `main`. The helper owns its app state, while the
host owns the session and starts the executable with its control and
media sockets.

| Callback | What belongs here |
| --- | --- |
| `open` | Allocate state, read configuration, keep the stream source and generation and set the output app pointer. Clean up on failure. |
| `describe` | Fill a zeroed `vt_manifest` with the tick rate, profile, media settings and input endpoints your app supports. |
| `step` | Advance the app, publish samples and set the next absolute wake-up time in monotonic nanoseconds. |
| `input` | Check the device and endpoint, apply a supported event and return whether you accepted it. |
| `reset_seat` | Clear held buttons, axes and other state for that seat. Keep this safe to call repeatedly. |
| `close` | Stop workers, close resources and free your app state. |

All six callbacks are required, though a sensor-only app can use the
example's no-op reset and reject device inputs. Return zero for success
from `open`, `describe`, `step` and `reset_seat`, and `true` from boolean
callbacks.

If you need `vt_outputs` or config strings such as `save_dir` after
`open`, copy them and pass the supplied generation back unchanged. Read
settings from `config->config_text` with `vt_app_config_get`,
`vt_app_config_bool`, `vt_app_config_u32` or `vt_app_config_u64` (for
instance, `--config rate=5` on `vultitap run` passes a `rate` setting)
and validate their ranges before using them.

Because callbacks share the app thread, blocking in `step` also delays
inputs and commands. For a sensor with a readable file descriptor,
implement `wait_fd` to wake the loop early and read available samples
without blocking; for heavier work, push results from a worker thread
through a bounded queue and publish them from the app thread.

### Keep user data across runs

Store writable files under `save_dir` when provided and resolve packaged
read-only assets with `vt_app_bundle_path`, keeping the two separate so
deploying a new executable doesn't replace user data.

Optional `snapshot` and `restore` callbacks (supplied together) let the
host save and restore a checkpoint: return an allocated buffer and its
length from `snapshot`, and validate the format and version before
committing changes in `restore`. A separate `reconfigure` callback
handles live settings and should reject invalid values without disturbing
the current state.

## Publish streams

A **manifest** describes the app's broad capabilities. A **catalog**
lists the individual outputs, inputs and commands available now.
They answer different questions. The manifest can describe a camera app.
The catalog tells the dashboard that the rear camera just appeared.

### Add a second reading

To add temperature to the battery sample, make these changes together.

1. In `battery_open`, create a `vt_stream_offer` array. Put the existing
   battery offer first. Give the second offer a unique track name such
   as `rover/temperature/raw`, stream `rover/temperature`, label
   `Motor temperature` and schema `temp-c-v1`. Keep the same type,
   purpose, delivery and queue mode.
2. Declare both entries in one call. A declaration replaces the previous
   set. The last argument is the number of offers.
3. Publish the battery in slot 0 and the temperature in slot 1. Define
   `temp-c-v1` as one unsigned byte in whole degrees Celsius from 0 to
   125 for this example. Check the range before converting.
4. In the dashboard, give `vt_client_config` two intents and two accepted
   schemas. Set both counts to 2. Select the decoder using
   `offer->schema`. Apply the low-battery warning only to battery samples.

A declaration can also contain several ways to receive the same picture.
Use one logical `stream` for the camera and a distinct `name` and `codec`
per encoding. Use different stream IDs for different cameras. Keep
labels readable and use `purpose`, `facing` and `aggregation` for selection.
When changing an incompatible byte layout, change the schema version
and update both ends. Define byte order and units explicitly.

### Choose delivery policies, FEC and deadlines

Each declared track picks a QLINQ delivery mode and an app-side queue
mode based on whether losing an old sample or delaying a fresh one hurts
more.

| Data | Delivery | App queue |
| --- | --- | --- |
| Current battery, pose or controller display | `QLINQ_DELIVERY_DATAGRAM` | `VT_STREAM_QUEUE_LATEST` |
| Live video or loss-tolerant media | `QLINQ_DELIVERY_FIXEDRATE` (or `QLINQ_DELIVERY_RATELESS`) | `VT_STREAM_QUEUE_LATEST` |
| Ordered events such as score changes | `QLINQ_DELIVERY_RELIABLE` | `VT_STREAM_QUEUE_ORDERED` |

- **Forward error correction (FEC).** `QLINQ_DELIVERY_FIXEDRATE` and
  `QLINQ_DELIVERY_RATELESS` add erasure-coding repair packets so
  receivers recover packet loss inline without waiting a round-trip for
  retransmission. When multicast is enabled on the host, FEC also lets
  multicast viewers repair loss locally without flooding the host with
  retransmit requests.
- **Deadline-aware delivery.** Non-reliable `QLINQ_CONTENT_VIDEO` tracks
  and the host's main video stream attach a finite delivery deadline
  (`100 ms` by default, configurable with `VULTITAP_VIDEO_DEADLINE_MS`).
  Frames that miss their deadline are dropped instead of queuing up and
  stalling newer frames, while `QLINQ_DELIVERY_RELIABLE` tracks stay
  lossless and ordered.
- **Multicast sharing.** When a host runs with source-specific multicast
  (SSM), shared media is sent once to multicast subscribers while each
  client keeps its own unicast connection for control, inputs and
  automatic unicast fallback.

Latest-value slots can replace a pending sample before it leaves the app.
Use a self-contained payload. Ordered queues require reliable DATA and
strictly increasing, nonzero sequence numbers. Keep sequences contiguous
if a reader uses gaps to detect missed events.

For ordered events, use `vt_stream_source_post_ex`. On `VT_STREAM_POST_OK`,
advance the sequence. On `VT_STREAM_POST_FULL`, keep the pending event and
retry on a later wake-up without spinning. On `VT_STREAM_POST_ERROR`, check
the slot, generation, sequence and payload size. A successful post only
means the local handoff succeeded.

A recorder can still fall behind. Handle `on_stream_gap`, mark the
recording incomplete and reapply intents between client steps to resume
when a subscription is lost. If missing an event matters, design an
app-level snapshot or recovery request. The host doesn't replay history.

### Add sound or pictures

For a single display, copy `*outputs` during `open` and use its `video`
and `audio` callbacks from `step`. Pass the saved context and generation.
Here's what to supply for a simple first implementation.

| Output | Manifest | Data sent with each callback |
| --- | --- | --- |
| Video | `width`, `height`, `ticks_per_second` | `vt_video` with RGB565 pixels or planar `VT_PIXFMT_YUV420P` planes, pitch, increasing frame index and `pts_ns` |
| Audio | `audio_rate` in Hz | `vt_audio` with interleaved signed 16-bit stereo PCM, frame count, first sample index and `pts_ns` |

A stereo frame contains two samples. At 48 kHz, 10 ms of sound is 480
frames or 960 samples. Derive audio time from the running sample count
and use the same time origin as video. If you measure input latency,
copy accepted endpoint and sequence pairs into the frame's `echoes`.

For multiple displays, declare named video offers with dimensions and a
codec. Clients can select individual views through discovery. For an
already encoded source, the manifest has `encoded_video` and
`encoded_format`, and `vt_video` carries Annex B H.264 or HEVC bytes.
Mark keyframes accurately. Slices of one picture share an index and
timestamp, with `slice_more` set until the final slice. Check the limits in
`apps/app.h` for your chosen representation.

The manifest's `camera` and `microphone` flags advertise incoming media.
For single-owner media, use `bind_media` to track the current lease and
`media` to consume it, clearing retained media input when the lease
becomes zero. Set `multi_media` when multiple seated participants send
camera and microphone media concurrently: the host tags each `media`
delivery with the sender's `seat` and active seat lease, clients send
camera frames with `vt_client_send_camera_frame` (encoding asynchronously
in the background) and clients receive per-track remote audio through
`on_stream_audio`.

## Let people and agents interact

Choose the smallest interface that expresses the action. A one-off
question like "What's the charge?" needs a reply, while driving needs a
control that one participant holds, updates and releases.

### Answer a command

The battery app registers `.message = battery_message`, which advertises
message support automatically. Its callback checks for five bytes
matching `level`, copies a short response into the caller's buffer, sets
the actual reply length and returns `true`.

To add a second command, start with a read-only query such as `model`.
Check the request length before comparing bytes, keep both directions
within `VT_APP_MSG_MAX` (8192 bytes) and set `*reply_len` to zero if
rejecting without an error body (`*reply_len` holds the buffer capacity
on entry). The admin CLI uses text, while the SDK can carry binary
payloads.

An authorized client sends requests with `vt_client_send_app_message` and
matches `on_app_message_reply` by request ID (zero means the request
wasn't queued, and a nonzero ID can still resolve to a rejection). Only
the requesting client receives the reply. Watch guests cannot send app
messages, so use a player invite for interactive clients and keep the
app's own validation in place.

To advertise commands in discovery, include `vt_command_offer` entries
in `vt_stream_source_declare_catalog` with a name, label and request and
response schemas. Your message handler still parses the payload and
decides which operation to perform.

### Give someone a controller

For standard devices, describe endpoints in `vt_manifest`. This example
adds a keyboard and pointer to the same seat.

```c
manifest->endpoint_count = 2;
manifest->endpoints[0] = (vt_endpoint){1, 1, VT_DEVICE_KEYBOARD};
manifest->endpoints[1] = (vt_endpoint){1, 2, VT_DEVICE_POINTER};
```

The first number is the seat and the second identifies the endpoint.
The host checks ownership before delivery. In `input`, dispatch on the
device and endpoint. In `reset_seat`, clear both devices together.

On the client, use a player invite, keep `observe` false and set
`allow_play` if you use discovery. Forward window focus changes with
`vt_client_set_focused`. Request a seat with `vt_client_request_seat`
and wait for `on_seat_claimed`. Use the matching client calls.

| Device | Client API |
| --- | --- |
| Gamepad | `vt_client_set_pad_held` for buttons or `vt_client_set_pad_state` for buttons and axes |
| Keyboard | `vt_client_queue_key` for press and release |
| Pointer | `vt_client_queue_pointer` for relative motion, `vt_client_queue_pointer_abs` for normalized coordinates and `vt_client_queue_pointer_wheel` for scrolling |
| Touch | `vt_client_set_touch` with position and contact state |
| Pen | `vt_client_set_pen_state` with normalized position, pressure, tilt, flags and optional barrel axes |

On the app side, `VT_DEVICE_PEN` delivers `input->state.pen` (`vt_pen_state`)
with normalized `0..65535` `x`, `y` and `pressure`, centidegree `-9000..9000`
`tilt_x` and `tilt_y`, a `VT_PEN_*` flag mask (`DOWN`, `BUTTON_1..5`, `ERASER`,
`IN_PROXIMITY`) and optional `distance`, centidegree `-18000..18000`
`rotation`, `slider` and `tangential_pressure`.

Clear local input when control ends. Call `vt_client_release_seat` when
the user gives up the controller. Keep window and input handling separate
from how you render a particular app.

### Add a control that can be held independently

A navigator might point to a destination while the driver holds the
gamepad. Declare a named input for the navigator. Its grant is independent
of the driver's seat. This example represents a point as two unsigned
16-bit coordinates in big-endian order.

```c
const vt_input_offer target = {
    .name = "map/target",
    .label = "Map target",
    .purpose = "navigation",
    .schema = "point-u16be-v1",
    .contract = VT_INPUT_CONTRACT_LATEST,
    .max_bytes = 4,
};
```

1. **App.** Replace the battery example's output-only declaration with
   `vt_stream_source_declare_catalog(app->streams, app->generation, &offer, 1, &target, 1, NULL, 0)`.
   Keep the existing error check. Implement `input_data` and `input_reset`
   in your ops table. Require exactly four bytes and validate the point.
2. **Client.** Find `map/target` and its schema in `on_discovery`. Copy
   its current `binding` and request it with `vt_client_claim_input`.
3. **Client.** In `on_input_grant`, check the request ID and wait for
   `VT_INPUT_GRANT_GRANTED`. Copy the returned `vt_binding_grant`. Only
   one participant holds this input at a time.
4. **Client.** Pass the grant and encoded bytes to
   `vt_client_send_input_data`. Zero means the update wasn't queued.
   Call `vt_client_release_input` when done. Discard old grants after
   revocation, an app change or disconnect.
5. **App.** Clear stored state in `input_reset`. Confirm that a second
   client can claim the input once the first releases it.

Use `LATEST` for a replaceable value, `ORDERED` for a sequence of updates
or `HELD` for a control that must return to neutral if updates stop.
Only held inputs set `expiry_ms` (1 to 60000). A declared payload can be
at most `VT_INPUT_DATA_MAX` (4096 bytes). For hardware, keep motion
limits, interlocks and emergency stopping on the device.

## Build a client

The demo dashboard stops after six readings. A longer-running client
needs to handle startup, changes, missing data and shutdown explicitly.

1. **Configure.** Initialize `vt_client_config`, including callbacks and
   an `opaque` pointer to your own state. Call `vt_client_create`. Keep
   that state alive until the runtime is destroyed.
2. **Join.** Read a fresh invite and call `vt_client_connect_invite`.
   Handle immediate errors, then keep calling `vt_client_step`. Use
   `on_connected` to update connection status. Wait for app state or
   discovery before enabling commands or drawing data.
3. **Select.** Set `discover` for named streams. Opt into each DATA
   schema and codec you can decode. An intent matches all its nonempty
   fields. Use `all = true` to follow multiple logical streams. Use
   `codecs` to rank compatible encodings of one stream.
4. **React.** Borrowed catalog entries, buffers and frame pixels are
   valid during the callback. Copy what you need. Hand slow processing
   to a bounded queue. Keep calling `vt_client_step` while the user
   interacts or the client reconnects.
5. **Switch.** Call `vt_client_set_intents` between steps to replace
   the whole selection. Zero intents keeps just the catalog watch.
   On an app change, clear old views, grants and pending actions.
6. **Leave.** Release active controls, disconnect and destroy the
   runtime with `vt_client_destroy`. To support a later return, export
   a return record with `vt_client_export_return` while still joined,
   keep it private and use `vt_client_connect_return` on the next launch.
   Handle a rejected return by asking for a fresh invite.

### Handle discovery results

| Status | What the user should see |
| --- | --- |
| `PENDING` | Waiting for the app or its catalog. |
| `READY` | The selected feeds. Dispatch data to `on_stream_record`, selected video to `on_stream_video` and per-track audio to `on_stream_audio`. |
| `UNAVAILABLE` | Which source or format is missing. Clear stale readings and keep watching for changes. |
| `AMBIGUOUS` | A choice of sources. Refine the intent by stream ID or request all matches. |
| `ERROR` | A visible error with the failing selection and enough detail to diagnose it. |

For standard single-screen playback, use `on_video_frame` and
`on_audio_block`. A client with its own decoder can set `raw_encoded_video`
and supply `on_encoded_video`. Handle `on_audio_reset` when clearing or
switching playback. Use `on_state` and `on_roster` for the app and
participant list. Keep those views independent of the active media.

### Inspect a stream without writing another client

With the demo running, install SDL3 development files and build the
general client with `make CODECS=0 client`. Its observer mode runs
without opening a window. List the catalog once.

```sh
build/vultitap-admin --socket "$demo/device/control.sock" invite watch battery |
  jq -er .token | build/vultitap-client --invite-fd 0 --observe --list-streams --frames 1
```

Look for `rover/battery/raw` in the ready catalog. Then check that two
one-byte samples arrive. Each pipeline creates its own invite.

```sh
build/vultitap-admin --socket "$demo/device/control.sock" invite watch battery |
  jq -er .token | build/vultitap-client --invite-fd 0 --observe \
    --data-schema battery-v1 --intent type=data,stream=rover/battery --frames 2 |
  jq 'select(.event == "record") | {stream, sequence, bytes}'
```

If discovery succeeds but readings never reach your UI, compare the
schema, codec, byte count and generation with your own callback. To see
what the host is sending, run
`build/vultitap-admin --socket "$demo/device/control.sock" stats` while
a subscriber is connected.

## Combine sessions in one app

To build a fleet dashboard, start with the battery example. The dashboard
already knows how to read one rover. The helper already knows how to
publish a reading. Put those two roles in a single process to publish
the lowest charge across several rovers.

```text
Rover A host -- battery --> client A --+
                                      +--> fleet app -- fleet/min-charge --> console
Rover B host -- battery --> client B --+
```

1. Link your helper with both libraries using
   `pkg-config --cflags --libs vultitap-app vultitap-client`.
2. Create one client runtime per source. Join each with its own watch
   invite. Give each callback its own source ID, latest value and
   local receipt time. Both rovers can use the same stream name.
3. Service each client without blocking the helper. For a small demo,
   call `vt_client_step(client, 0)` for each source on frequent app
   wake-ups. Schedule publication separately at the desired update rate.
4. Compute the minimum only when both samples are fresh. Define what
   the console should show when a rover goes offline. For example, mark
   the result unavailable after two seconds without a sample. Avoid
   presenting the remaining rover's charge as a fleet-wide minimum.
5. Declare and publish your derived stream through the helper's own
   `config->streams` and generation. A console joins the fleet host with
   its own invite. It needs no credentials for either rover.

This is an app design you can build with the two SDKs. The app chooses
which results to expose. Subscribing to the fleet summary gives a
participant no control over the source devices.

## Package and ship

For development, the launcher can run the helper directly. Rebuilding a
file on disk leaves the running process unchanged. Stop the app with
`build/vultitap-admin --socket "$demo/device/control.sock" stop-app`,
recompile it, then repeat step 4 to pick up the new executable.

When you want to ship one file with libraries or assets, use a `.vtap`
bundle. Package the host app and distribute the dashboard separately to
the devices that need it. An operator can install the same app for many
participants, each running a client of their choice.

### Supported targets

On x86-64 and ARM64, app bundles support native Linux (glibc or musl),
native macOS (Darwin) and portable Cosmopolitan APE executables.

| Target | Manifest choices |
| --- | --- |
| Native Linux | `os = linux`, `arch = x86_64` or `aarch64`, `abi = glibc` or `musl` |
| Native macOS | `os = macos`, `abi = darwin` and `arch = x86_64`, `aarch64` or `any` for a universal binary with both slices |
| Cosmopolitan APE | `abi = ape` with `os = linux`, `macos`, `freebsd`, `openbsd`, `netbsd` or `any` and `arch = x86_64`, `aarch64` or `any`, matching what the executable supports |

### Package the battery app on Linux with glibc

Use an x86-64 or ARM64 Linux machine with glibc for this example. Keep
the compiled `$demo/battery` from step 3. Install `libzstd-dev` on Debian
or Ubuntu, or `libzstd-devel` on Fedora. Build the packer and a
bundle-enabled host in a separate directory.

```sh
make BUILD_DIR=build-pack CODECS=0 VTAP=1 portable pack
```

The following commands use your current architecture and glibc version
as a conservative target for a local build. Use the actual target and
minimum runtime of your build when cross-compiling.

```sh
mkdir -p "$demo/package/bin"
cp "$demo/battery" "$demo/package/bin/app"
cat > "$demo/package/manifest.ini" <<EOF
[bundle]
format = 1
id = battery
version = 1.0.0
ipc = 2

[target]
os = linux
arch = $(uname -m)
abi = glibc
abi_min = $(getconf GNU_LIBC_VERSION | awk '{print $2}')
EOF
build-pack/vultitap-pack create "$demo/package" "$demo/battery.vtap"
build-pack/vultitap-pack inspect "$demo/battery.vtap"
```

Check that the inventory contains `manifest.ini` and `bin/app`, and that
the reported ID, target, digest and byte count describe the build you
intend to distribute. The manifest's `ipc = 2` describes the helper
protocol. The C callback table has its own version, `VT_APP_VERSION`.

Keep release files under `lib/`, `assets/` or `licenses/` as needed.
Use paths relative to the bundle for library lookup. For example, a Linux
entry point can use `-Wl,-rpath,'$ORIGIN/../lib'` at link time. Bundle
validation checks the release and target. The host account still executes
your code with its own permissions.

### Try the packaged build

For a local deployment test, stop the original demo host first. Use
a fresh state directory and a private, temporary owner profile on your
own machine. This allows you to approve your own test executable. For a
shared device, have its owner approve the build and give the person doing
the upload an operator profile.

1. In a second terminal in the checkout, set `demo` to the path printed
   in step 3, for example `demo=/tmp/vultitap-sdk.abc123`. Start the
   bundle-enabled host and leave it running.

   ```sh
   build-pack/vultitap-host --state-dir "$demo/packed" --port 43019
   ```

2. Back in the first terminal, create a pairing in the private demo
   directory. Keep both files on this computer.

   ```sh
   sock="$demo/packed/control.sock"
   build-pack/vultitap-admin --socket "$sock" pair-create local-owner owner |
     jq -er .token > "$demo/pack.vtp"
   build-pack/vultitap-admin pair "$demo/pack.vtp" --profile "$demo/pack.profile" |
     jq .ok
   ```

3. After `true`, approve and transfer the bundle you just built. Check
   that the returned digest matches the one from `inspect`. Then install
   and activate it. Run each command only after the previous one succeeds.

   ```sh
   build-pack/vultitap-admin --profile "$demo/pack.profile" \
     push-app --approve battery "$demo/battery.vtap" profile=telemetry-v1
   build-pack/vultitap-admin --profile "$demo/pack.profile" deploy-app battery
   build-pack/vultitap-admin --profile "$demo/pack.profile" select battery none
   build-pack/vultitap-admin --socket "$sock" status |
     jq '{app, selection, running_artifact_sha256}'
   ```

4. Selection runs asynchronously. Repeat the status command until
   `selection.result` is `ok`. Check the running digest. Now use the
   same dashboard against the packaged app.

   ```sh
   build-pack/vultitap-admin --socket "$sock" app-message level
   build-pack/vultitap-admin --socket "$sock" invite watch battery |
     jq -er .token | "$demo/dashboard"
   build-pack/vultitap-admin --socket "$sock" shutdown
   ```

The battery app answers the query and the dashboard prints six readings.
The shutdown command ends the host in the second terminal. Keep the
release file if needed. The pairing profile is private test state.

## SDK reference

The staged headers live under `build/sdk/include/vultitap`. Use the
include names below with the flags from `pkg-config`. Keep the entire
staged directory together if you move it.

| Header | Start here for |
| --- | --- |
| `apps/app.h` | Helper callbacks, configuration, manifest, input events, video, audio and limits |
| `ipc/helper.h` | Helper entry point, config parsing and asset lookup |
| `fabric/stream_source.h` | Stream declarations, publishing and queue results |
| `fabric/discovery.h` | Catalog, offers, intents, selections and sample metadata |
| `fabric/grant.h` | Seats, named inputs, leases and expiry |
| `client/runtime.h` | Client options, callbacks, session lifecycle, messages and controls |
| `fabric/invite_token.h` | Invite parsing and file descriptor helpers |

For a standalone project, set `PKG_CONFIG_PATH` to the staged
`lib/pkgconfig` directory and use `pkg-config --cflags --libs vultitap-app`
or `pkg-config --cflags --libs vultitap-client`. Put link flags after your
objects. Keep host, helpers and clients on matching builds. Use
`make sdk-stage` without `CODECS=0` when you want automatic detection of
FFmpeg and Opus development libraries. The SDL frontend is separate from
the client library.

### Before handing your app to someone else

- Join with a second watch invite halfway through a session. Check that
  the view makes sense without earlier samples.
- Send a malformed command and verify that normal readings continue.
- Pause a client or disconnect it while it holds an input. Check that the
  app clears the old state and a second client can take control.
- Switch apps while the dashboard is open. Clear stale data, then follow
  the new catalog or explain that the stream is unavailable.
- Test the packaged build on the intended target with its real libraries
  and assets. Confirm that a restart preserves saves.

For more complete examples, `t/test_app.c` exercises media, input offers
and commands. `t/client_runtime_test.c` exercises multiple participants,
private replies and grant handoffs. Run `make CODECS=0 check-sdk-headers`
with a C++ compiler installed to check the public headers.
