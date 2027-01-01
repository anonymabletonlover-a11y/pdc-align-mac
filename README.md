# PDC Align for Mac

Makes tempo-synced plugins in Ableton Live 12 and 13 follow the song position correctly when devices before them add latency. It also makes importing audio faster when the audio buffer is large.

> **Unofficial and experimental.** Not affiliated with, endorsed by or supported by Ableton. It changes how Live behaves in memory while it runs. Use it at your own risk, save your work first, and do not report problems to Ableton that you only see with this patch.

## The problem

Live delays audio to compensate for plugin latency, but a synced plugin placed *after* a device with latency still gets the current song position. The audio it receives is late, so LFOs, gates, sequencers and other synced effects run ahead of it. PDC Align gives each plugin the position that matches the audio it is processing.

## Faster loading

While it imports audio, Live asks its audio engine for something hundreds of times and each time waits for the next audio buffer. With a large buffer that adds up: at 2048 samples most of the import can be waiting. PDC Align answers those requests right away while the song is stopped, with Live's own code. In a real session at 2048 samples, importing stems took 11 to 13 seconds; a similar import without it took 47. With a small buffer there is little to gain.

You can turn it off in **Settings → Faster project loading**.

## What it does to Live

Nothing on disk. While Live runs, PDC Align redirects up to 79 function pointers in memory to its own code, which corrects the song position and speeds up loading. Live's own code is not rewritten. [docs/TECHNICAL.md](docs/TECHNICAL.md) explains every change step by step, with an example in numbers.

## What works

| | Status |
|---|---|
| VST3 plugins | Loads and applies corrections in real sessions |
| VST2 plugins | Applies corrections; little tested |
| Auto Pan-Tremolo, Auto Filter, Phaser-Flanger, Delay | Synced LFO measured in Live 12 and 13: it runs exactly as late as the audio, also after stop, start and silence |
| Echo, Roar, Shifter, Auto Shift | Recognized and corrected in the same way; the synced LFO itself is not measured yet |
| Faster loading | Tested with audio imports in Live 13; needs testing in Live 12 |
| Reverb | Nothing to correct: Live's Reverb does not use the song position or tempo |
| Older Auto Pan, Auto Filter, Phaser, Flanger and Frequency Shifter (in projects from earlier Live versions) | New in 1.1.3. Synced LFO measured in Live 12 and 13: it runs as late as the audio, also after stop, start and loop jumps |
| Audio Units, other built-in devices | Not supported |

"Applies corrections" means that the code runs and shifts the timing. It has not been confirmed with a null test yet.

**Before 1.1.2, built-in devices were not corrected at all**, although the app listed them as supported. See [the technical page](docs/TECHNICAL.md#built-in-devices).

## Requirements

- A Mac with Apple Silicon and macOS 14 or later
- **Ableton Live 12 or 13**

PDC Align is not tied to one build. It looks for the right places inside Live each time Live starts, so it can keep working after an update. It was tested with **12.4.15** and **13.0b29**; other builds are untested. If a build differs too much, the parts that are not recognized stay off and Live runs normally without them. The window then says that the patch is only partly working. Please report the build if you see that.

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

## Credits and license

A Mac port based on PDC Align by the PDC Align authors.

MIT License, see [LICENSE](LICENSE). Ableton and Live are trademarks of Ableton AG. They are used here only to say what this tool works with.
