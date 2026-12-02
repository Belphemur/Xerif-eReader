# Dev builds & going back to stable

Beyond the normal updates, Xerif also publishes **development builds**:
work-in-progress firmware for trying out brand-new features before they
reach a stable release. This page explains what they are, how to install
one, and — the important part — how to get back to the stable version
whenever you want.

## What dev builds are

- Dev builds are made automatically from the newest code in the
  development branch, and from open pull requests. They are only published
  after the full test suite for every device passes on that exact code —
  an unfinished build never makes it to the channel.
- They change often (several can appear in a week), are less tested in
  daily use than stable, and may still have rough edges.
- Your books, reading positions, and settings carry over. Dev builds and
  stable releases install side by side on the device; you're never forced
  to choose one forever.

## Installing a dev build

1. Open **Settings › General › Dev channel**.
2. Connect to Wi-Fi (the reader walks you through it the first time).
3. A list appears, newest first, in two groups: **Pull requests** and
   **Dev builds**. Each row shows the build's version and the date it was
   made. Entries older than the newest few aren't listed — the channel
   keeps a rolling window of recent builds.
4. Pick one and confirm. The reader downloads it, checks it against the
   channel's checksum, verifies the image itself, and installs it.

Two notes before it installs:

- **Battery:** the install needs at least 20% battery — it won't start on
  less.
- **Stable must be current:** if your stable firmware is too old to run
  the install handoff, the reader tells you to update stable first
  ([how to update](/docs/ota-updates)).

While a dev build runs, **Settings › General › Firmware slots** shows both
installed firmwares and which one the reader started from. You can boot
the other one from there at any time.

## Going back to stable — anytime

You are never locked in. Two ways, both take a minute:

**Switch slots (nothing is downloaded):** open
**Settings › General › Firmware slots**, pick the stable slot, and confirm
"Boot this slot?". The reader simply restarts into the stable firmware
that's already on the device — the dev build stays installed, so you can
switch back later.

**Update to the newest stable:** run the normal update
(**Settings › General › Check for updates** — see
[OTA updates](/docs/ota-updates)). Installing a stable release puts it
back in the stable slot; your dev build keeps its own place.

## How the device keeps the two apart

The reader stores firmware in two slots: the **stable slot** and the
**dev slot**. Whichever one you're running, updates for that channel are
written to their own slot — installing a dev build never overwrites your
stable firmware, and installing a stable release never touches the dev
slot. If a new firmware doesn't boot properly, the reader automatically
falls back to the version that was working before.

If the reader ever seems stuck, the recovery options in
[Troubleshooting](/docs/troubleshooting) cover slot-related problems too.

## Are dev builds for me?

Try them if you want new features as soon as they exist and don't mind an
occasional bug. If you'd rather have steady and predictable, stay on the
stable channel — it's the default, and dev builds are always optional.
