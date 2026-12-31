# How it works

The app starts Live with `DYLD_INSERT_LIBRARIES`, so macOS loads `Live-12.4.15.dylib` into the Live process. Nothing in the Live app bundle is modified.

## Startup checks

- The library compares the Mach-O UUID of the running program with the one build it knows. On a mismatch it does nothing.
- Every pointer it is about to replace must hold the expected value. If one does not, that part is not installed and the reason is logged.
- No executable instructions are rewritten. Only virtual table and callback entries are replaced, in the memory of this one process.
- Once loaded, the library removes itself from `DYLD_INSERT_LIBRARIES`, so programs started by Live or by plugins do not inherit it.

## Plugins

For each plugin the library reads the latency in front of it from Live. It records the transport for every audio block, and hands the plugin the transport as it was that many samples earlier. Starts, stops, jumps, loops and tempo changes inside a block keep their sample position. After each block Live's original values are restored.

## Built-in devices

For eight synced devices, the start, stop, jump and tempo callbacks are delayed by the same latency, and the device sees the matching clock while it handles them.

Not covered: LFO drift correction, wake and sleep, Auto Pan preroll, waveform settling, and devices with their own delayed clock such as Beat Repeat.

## Threads

Linking and latency updates run on the main thread, checked every 30 ms. Units with nothing to correct are checked less often. The audio thread does not allocate memory or take locks.

## Files

`~/Library/Application Support/PDC Align/`

| File | Purpose |
|---|---|
| `Live-12.4.15.dylib` | the installed library |
| `status.txt` | what is linked and corrected now |
| `macOS.log` | startup checks and errors |
| `settings.ini` | `vst3`, `vst2`, `devices`: `true` or `false` |

## Suggested test

1. Put a click on a track, then a device with a known latency, then the device under test with an obvious synced effect.
2. Render with and without the patch.
3. Compare the phase. Repeat for start, stop, loop, jump and tempo change.
