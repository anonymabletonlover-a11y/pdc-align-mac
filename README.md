# PDC Align for Mac

Makes tempo-synced plugins in Ableton Live follow the song position correctly when devices before them add latency.

> **Unofficial and experimental.** Not affiliated with, endorsed by or supported by Ableton. It changes how Live behaves in memory while it runs. Use it at your own risk, save your work first, and do not report problems to Ableton that you only see with this patch.

## The problem

Live delays audio to compensate for plugin latency, but a synced plugin placed *after* a device with latency still gets the current song position. The audio it receives is late, so LFOs, gates, sequencers and other synced effects run ahead of it. PDC Align gives each plugin the position that matches the audio it is processing.

## What works

| | Status |
|---|---|
| VST3 plugins | Loads and applies corrections in real sessions |
| VST2 plugins | Implemented, needs testing |
| Auto Pan-Tremolo, Auto Filter, Phaser-Flanger, Echo, Delay, Roar, Shifter, Auto Shift | Basic start, stop, jump and tempo sync; needs testing |
| Audio Units, other built-in devices | Not supported |

"Applies corrections" means that the code runs and shifts the timing. It has not been confirmed with a null test yet.

## Requirements

- A Mac with Apple Silicon and macOS 14 or later
- **Ableton Live 12.4.15**, exactly this build. Any other build is opened without the patch, because internal addresses change with every update.

**Not every copy may work.** macOS ignores added libraries in apps signed with a hardened runtime that does not allow them. If that happens, the app tells you. Please do not re-sign or modify Live to get around it.

## Use

1. Download the app from Releases, or build it yourself.
2. Open **PDC Align** and click your Live version. Live opens with the patch.
3. Always start Live from PDC Align. Live's own icon starts it without the patch.

You can also drop an `.als` project on the PDC Align icon. Open PDC Align while Live is running to see whether the patch is active.

The app is not notarized, so macOS warns about an unknown developer. After the first attempt to open it, go to **System Settings → Privacy & Security** and click **Open Anyway**. If you would rather not trust a download, build it from source.

## Uninstall

Open **Settings → Remove Patch…** in the app, then move the app to the Trash. Live itself is never changed on disk.

## Build

Needs the Xcode Command Line Tools.

```bash
bash build.sh
```

This runs the tests and writes `build/PDC Align.app`.

## Privacy

No network access, no telemetry, and no license data is read. The app writes only to `~/Library/Application Support/PDC Align` and its own preferences.

## Reporting problems

Please include your macOS version, the plugin and its format, the device before it and its latency, and `status.txt` and `macOS.log` from the folder above. The log contains file paths, so remove your user name first. Do not upload any Ableton files.

How it works: [docs/TECHNICAL.md](docs/TECHNICAL.md).

## Credits and license

A Mac port based on PDC Align by the PDC Align authors.

MIT License, see [LICENSE](LICENSE). Ableton and Live are trademarks of Ableton AG. They are used here only to say what this tool works with.
