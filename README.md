<h1 align="center">
  <img src="logo/vultitap-logo-net.png" alt="Vultitap" width="420">
</h1>

<p align="center"><em>Push the boundaries of human-machine interaction.</em></p>

## Overview

Vultitap is a lightweight virtual multitap that lets your devices share
audio, video, telemetry, inputs and app-defined data. You choose what to
see, hear and control on each device.

Imagine playing a dual-screen game with the top screen on your TV and the
touch screen on your handheld. A friend watches or plays on either or both
screens on a laptop. Optionally, an agent watches telemetry and assists
with commands or inputs. All of them share one game.

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/dual-screen-top.png" alt="Dual-screen top display with active gamepad buttons and mic meter" width="360"><br>
      <strong>Top screen (<code>screen/top</code>)</strong><br>
      <sub>Main video with live gamepad and mic input</sub><br><br>
      <img src="docs/images/badge-human-consumes.png" alt="Human consumes" width="150">
      <img src="docs/images/badge-human-creates.png" alt="Human creates" width="150">
    </td>
    <td align="center" width="50%">
      <img src="docs/images/dual-screen-bottom.png" alt="Dual-screen bottom touch grid with stylus trail" width="360"><br>
      <strong>Touch screen (<code>screen/bottom</code>)</strong><br>
      <sub>Secondary display with live stylus tracking</sub><br><br>
      <img src="docs/images/badge-human-consumes.png" alt="Human consumes" width="150">
      <img src="docs/images/badge-human-creates.png" alt="Human creates" width="150">
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/dual-screen-telemetry.png" alt="Telemetry stream card showing live JSON state" width="360"><br>
      <strong>Telemetry (<code>state/card</code>)</strong><br>
      <sub>Structured state stream emitted by the app</sub><br><br>
      <img src="docs/images/badge-agent-consumes.png" alt="Agent consumes" width="150">
    </td>
    <td align="center" width="50%">
      <img src="docs/images/dual-screen-messages.png" alt="App messages and declared assist input card" width="360"><br>
      <strong>Messages &amp; input (<code>card.*</code> / <code>assist/pad</code>)</strong><br>
      <sub>Commands and declared inputs sent back to the app</sub><br><br>
      <img src="docs/images/badge-agent-creates.png" alt="Agent creates" width="150">
    </td>
  </tr>
</table>

## Concepts

- A **host** runs one app at a time. Its **session** keeps everyone connected across app switches.
- An **app** runs on the host and defines the streams it publishes and the inputs it accepts. It can ship as a `.vtap` bundle containing its executable, libraries and assets.
- A **stream** is a named flow of data, such as a camera feed or battery readings. Apps can connect streams into **graphs** by combining or transforming them and publishing the results.
- A **client** connects to a host over QLINQ and subscribes to the streams it needs. It can run on the host itself or inside an app that joins another host's session.
- **Participants** can be people or software agents. A watch invite lets them observe. A player invite also lets them request a seat.
- A **seat** grants control of inputs such as a gamepad, stylus or camera. Switching apps releases all seats.

## Under the hood

**QLINQ** is a QUIC-based transport with per-stream delivery policies:
reliable for control and state, low-latency for live media.

Vultitap builds on it to manage sessions, subscriptions and access. Your
app decides what the data means and how to act on it.

## Topologies

Start simple with a **1:1 connection**, such as between a rover and its
operator. Add viewers to the same session, or connect hosts into a **tree
of sessions**. For example, each site can combine telemetry from its
rovers and send a summary to a fleet dashboard.

Mix unicast and multicast within any session. Each client keeps its own
connection to the host for input and feedback.

- **Unicast** - The host sends a separate copy to each subscriber.
- **Multicast** - On a supported network, the host sends shared media once
  for a group of subscribers.

## Stream graphs

A **stream graph** maps sources to the apps, views and recorders that
use them. To select a stream, give the client SDK an **intent** describing
what you need by stream ID, type or purpose. The SDK matches compatible
tracks and updates subscriptions as the catalog changes.

```text
Rover A -- telemetry --+               +-- fleet/map -----> Operator
                       +--> Fleet app -+
Rover B -- telemetry --+               +-- fleet/events --> Recorder
```

The fleet app combines telemetry from both rovers. Route `fleet/map` to
the operator's display and `fleet/events` to the recorder. You can add
an events panel to the display without changing the recorder's subscription.

## Apps and agents

Agents join as clients. An agent can subscribe to telemetry or video,
track trends over time and spot anomalies. With permission, it can send
feedback to the app for display on an operator's dashboard.

## What you can build

Build apps for your devices with the Vultitap SDK. You decide what each
device shares, who can control it and how people interact with it.

- **Remote play** - Play a game with controllers spread across the network.
- **Casting and live TV** - Route live feeds or mirror displays across any screen on your network.
- **Team collaboration** - Share a desktop and pass control between teammates during a live demo.
- **Live handwriting** - Sketch on a tablet while others follow along on a shared display.
- **Appliance control** - Monitor a 3D printer and pause a print from a phone.
- **Robotics** - Drive a rover or coordinate a fleet of robotic arms while other operators monitor camera feeds and telemetry.
- **CNC** - Load a program or jog an axis remotely, subject to the machine's local interlocks.

## Getting started

- **[Using Vultitap](docs/USAGE.md)** - Build the host and client, run the local test card, share over LAN and deploy apps.
- **[Build a Vultitap app](docs/SDK.md)** - Write a host app and client with the C SDK and package `.vtap` bundles.
