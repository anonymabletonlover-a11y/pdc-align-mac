# How it works

The app starts Live with `DYLD_INSERT_LIBRARIES`, so macOS loads `libPDCAlign.dylib` into the Live process. Nothing in the Live app bundle is modified.

## Finding its way in any Live 12 or 13

There is no table of builds or addresses. `src/live_layout.cpp` searches the running program once, before Live's own code starts. This takes about 0.15 seconds.

- **Classes** are found by the name in their C++ type information, and their virtual tables through it.
- **Built-in devices** are found by exported symbol names.
- **Other functions** are found by a fingerprint of their code, without the parts that depend on where the code was linked. Functions that Live 12 and 13 share have the same fingerprint in both.
- **Field offsets** differ between versions, so they are read from the instructions of Live that use them, for example the function that updates the transport clock. Several instructions must agree.

Every part must be found exactly once and pass all checks. Otherwise that part is not installed and the log says `not recognized in this Live`. Parts that do not need it still work.

Two things cannot be checked this way: a Live build that keeps the same code but gives a field a new meaning, and parts whose offsets are the same in both tested versions and are not visible in the code that was checked. The second kind is listed as constants in the source.

To see what is found in your copy, run `build/test_layout.dylib` inside it. Live itself does not start:

```bash
DYLD_INSERT_LIBRARIES=build/test_layout.dylib "/Applications/Ableton Live 12 Suite.app/Contents/MacOS/Live"
```

## Other safeguards

- Only Live 12 and 13 for Apple Silicon are touched, by bundle identifier and version.
- Every pointer that is replaced must hold the expected value at that moment.
- No executable instructions are rewritten. Only virtual table and callback entries are replaced, in the memory of this one process.
- Once loaded, the library removes itself from `DYLD_INSERT_LIBRARIES`, so programs started by Live or by plugins do not inherit it.

## Plugins

For each plugin the library reads the latency in front of it from Live. It records the transport for every audio block, and hands the plugin the transport as it was that many samples earlier. Starts, stops, jumps, loops and tempo changes inside a block keep their sample position. After each block Live's original values are restored.

## Built-in devices

For eight synced devices, the start, stop, jump and tempo callbacks are delayed by the same latency, and the device sees the matching clock while it handles them.

Not covered: LFO drift correction, wake and sleep, Auto Pan preroll, waveform settling, and devices with their own delayed clock such as Beat Repeat.

## Fast loading

Live's main thread sends requests to the audio thread and waits until the next hardware buffer picks them up. If nothing happens for three seconds, Live processes the queue on the main thread, under the lock that the audio callback also takes. The library calls that same Live routine after one millisecond instead.

- The way in is Live's "give time" callback, which is an empty function while an audio device runs. Only that empty function is replaced.
- It is used only on the main thread, while the engine runs and the transport is stopped. During playback the audio thread is never made to skip a buffer.
- Wait conditions, messages, buffer sizes and file reading are not changed.

`loading_diagnostics = true` in `settings.ini` writes a report about the waits of each load to `loading_diagnostics.txt`.

## Threads

Linking and latency updates run on the main thread, checked every 30 ms. Units with nothing to correct are checked less often. The audio thread does not allocate memory or take locks.

## Files

`~/Library/Application Support/PDC Align/`

| File | Purpose |
|---|---|
| `libPDCAlign.dylib` | the installed library |
| `status.txt` | what is linked and corrected now |
| `macOS.log` | startup checks and errors |
| `settings.ini` | `vst3`, `vst2`, `devices`, `import_boost`, `loading_diagnostics`: `true` or `false` |

## Suggested test

1. Put a click on a track, then a device with a known latency, then the device under test with an obvious synced effect.
2. Render with and without the patch.
3. Compare the phase. Repeat for start, stop, loop, jump and tempo change.
