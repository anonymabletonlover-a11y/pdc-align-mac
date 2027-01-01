# What PDC Align does to Live

This page describes every change PDC Align makes, so you do not have to read the code first. File names in brackets show where to look if you want to check something.

- [The short version](#the-short-version)
- [Getting into the process](#getting-into-the-process)
- [Everything that is replaced](#everything-that-is-replaced)
- [Plugins: how the timing is corrected](#plugins-how-the-timing-is-corrected)
- [Built-in devices](#built-in-devices)
- [Faster loading](#faster-loading)
- [Finding the right places in any Live 12 or 13](#finding-the-right-places-in-any-live-12-or-13)
- [When something does not match](#when-something-does-not-match)
- [Threads and timing](#threads-and-timing)
- [Known limits](#known-limits)
- [Files](#files)
- [Checking it yourself](#checking-it-yourself)

## The short version

- **On disk, nothing in Live changes.** The app bundle, its signature, your Live preferences and your projects are not modified by the patch.
- **In memory, up to 79 function pointers are replaced** while Live runs. They then point to PDC Align's functions, which still use Live's original functions for the actual work. None of Live's machine code is rewritten.
- **Plugins get an older song position.** Before a plugin processes a block, PDC Align puts the song position from *N* samples ago into the data that Live is about to pass on. *N* is the latency in front of that plugin, as reported by Live. Afterwards the original data is put back.
- **Eight built-in devices get their start, stop, jump and tempo events later**, by the same *N* samples.
- **The LFO of five older devices is restarted later**, also by *N* samples.
- **During loading, the main thread waits less.** While the song is stopped, it processes Live's audio queue itself instead of waiting for the next audio buffer.
- **It all ends when Live quits.** Start Live from its own icon and it runs without the patch.

The timing correction never moves, delays or changes audio. It only changes what a device is told about the song position, and when. Synced effects therefore sound different with and without the patch, and the same should apply to exports.

## Getting into the process

1. The app copies `libPDCAlign.dylib` to its support folder and asks macOS to start Live with the environment variable `DYLD_INSERT_LIBRARIES` pointing to it. This is a standard macOS feature: the system loader loads the library together with Live. (`app/Core.swift`)
2. The library runs before Live's own code. It checks that the process is Ableton Live 12 or 13 for Apple Silicon, by bundle identifier and version. In anything else it does nothing.
3. It removes itself from `DYLD_INSERT_LIBRARIES`, so programs that Live or a plugin starts do not load it too.
4. It searches Live's code for the places it needs, checks them and replaces the pointers. Then Live starts normally. (`src/pdc_align_mac.cpp`, `initialize`)

macOS ignores inserted libraries in apps with a hardened runtime that does not allow them. The app detects that and tells you. It does not try to get around it.

## Everything that is replaced

C++ programs call many functions through tables of pointers. Replacing one pointer redirects the call without touching the function itself.

| Where in Live | Pointers | Why |
|---|---:|---|
| `OVst3Plugin`: process one block | 1 | shift the song position for VST3 |
| `OVstMacPlugin`: process one block | 1 | shift the song position for VST2 |
| `APluginDeviceUnit`: connect, disconnect | 2 | know which plugins exist |
| Eight classes for built-in devices: connect, disconnect | 16 | know which built-in devices exist |
| Eight built-in devices: process, init, jump, tempo, start/stop, wake, sample rate | 56 | deliver their events later |
| `OQuantizeProcessor`, `OOnOffControlRateProcessor`: send the next event | 2 | restart the LFO of older devices later |
| The callback that Live runs while it waits ("give time") | 1 | faster loading |

Before a pointer is replaced, it must hold exactly the function that the search found. If not, it is left alone. If one pointer of a group cannot be replaced, the ones already changed in that group are put back.

Most of these tables are read-only. Their memory page is made writable for the change, as a private copy that belongs to this one process, and read-only again right after. (`swapPointer`)

While a plugin or device runs, a few of Live's data fields are changed too. They are described below and are restored after each call.

## Plugins: how the timing is corrected

### The problem in numbers

Say Live runs at 48 kHz and 120 BPM, and the devices in front of a synced tremolo add 4800 samples of latency. That is 100 ms, or 0.2 beats.

When the song is at beat 16.32, the audio that reaches the tremolo was played at beat 16.12. Live tells the tremolo "16.32", so its LFO runs 0.2 beats ahead of the audio. PDC Align makes it "16.12".

### Knowing the latency

When Live connects a plugin, PDC Align notes it and follows Live's own objects from the device to the plugin wrapper, which is the object that calls the plugin. The end of that path must be a known wrapper class, or the plugin is not touched.

It then asks Live's own function for the latency in front of that device, about every 30 ms. If you add, remove or bypass something that changes the latency, the new value is used from the next check on. (`refresh`, `findWrapper`)

### For every audio block

Live describes a block to a plugin as a list of up to 128 time records. Each has a sample time and the transport from there on: playing or stopped, position in beats and samples, bar, tempo, time signature and loop. A second record is needed only if something changes inside the block, such as a loop jump.

PDC Align does this around each block (`processBlock`, `src/transport.h`):

1. **Remember.** Live's records are added to a history for this plugin. A record that simply continues the previous one is not stored, so the history holds only changes: start, stop, jump, tempo, time signature and loop. It keeps the last 1024.
2. **Look back.** It takes the transport that was valid *N* samples before the block starts and calculates the exact position from there.
3. **Add what happens inside the block.** Every remembered change that arrives during this block is placed at its exact sample.
4. **Swap, call, restore.** The new list replaces Live's list. Live's original function runs and calls the plugin. Then Live's list, its length and its current record are put back.

With the numbers above, blocks of 512 samples, and a loop jump back to beat 8 at sample 100 of block 20:

| Block | Live says | The plugin gets |
|---|---|---|
| 15 | beat 16.32 | beat 16.12 |
| 28 | beat 8.17, already in the new loop pass | beat 16.40, still before the jump |
| 29 | beat 8.19 | beat 16.42, and at sample 292 the jump to beat 8.00 |
| 30 | beat 8.21 | beat 8.01 |

The jump reaches the plugin exactly 4800 samples after Live made it, together with the audio that belongs to it.

### When it stays out of the way

The block is passed on unchanged if the latency is 0, if the plugin is not linked yet, if the list is not in the expected state, or if an ARA plugin in Live 13 has its own position.

If the history does not go back far enough, the position is calculated backwards from the oldest known record. If that would be before the start of the song, the plugin sees a stopped transport at position 0.

## Built-in devices

Supported: Auto Pan-Tremolo, Auto Filter, Phaser-Flanger, Echo, Delay, Roar, Shifter and Auto Shift.

Built-in devices do not get a list. Live calls one of three functions when something happens: the position jumped, the tempo changed, or playback started or stopped. The device then reads Live's clock and adjusts itself.

PDC Align changes when that happens (`deviceMoment`, `serviceDevice`):

1. When Live calls one of these functions, PDC Align stores the event with a copy of the clock and does not call the device yet. Up to 512 events can wait. If more arrive, the oldest is delivered early and none are dropped.
2. Each time the device processes audio, PDC Align delivers the events that are now at least *N* samples old.
3. For that one call, the device's pointer to Live's scheduler is replaced by a small stand-in that holds the stored clock. The device sees the time that matches its audio. Then the real pointer is put back.
4. If the latency changes, the device gets one jump event with the corrected position, so that it realigns.

5. When the device wakes up after silence, is switched on, or gets a new sample rate, its own code sets the LFO to Live's current position. PDC Align lets it do that and then sends the same corrective jump before the next audio is processed.

If the latency is 0, events go straight to the device.

**The fix in 1.1.2.** Live has a general class for these devices and a more specific one for each of them, such as `OAutoFilter2Processor`. It only creates the specific ones. Up to 1.1.1, PDC Align looked for the general class, so it never recognized a device and corrected none of them. It now looks for the specific classes and checks that each one is derived from the expected general class.

**Measured.** In Live 12.4.15 and 13.0b29, with 5264 samples of latency in front, the LFO clocks of Auto Pan-Tremolo, Auto Filter, Phaser-Flanger and Delay were read while playing. They were exactly 5264 samples behind Live's clock, also after stop, start and waking from silence, and 0 samples behind with the correction switched off. Echo, Roar, Shifter and Auto Shift get the same events, but had no synced LFO running in that test.

**Reverb** is not in the list because there is nothing to correct. Its functions for jump, tempo and start/stop are empty in both versions. Live already delays its audio correctly.

The device's own code does all of the actual work. Between events it sees Live's normal clock, which is why the following is **not covered**: LFO drift correction, Auto Pan preroll, waveform settling, and devices with their own delayed clock such as Beat Repeat.

### Older devices

Projects from earlier Live versions can contain the previous Auto Pan, Auto Filter, Phaser, Flanger and Frequency Shifter. Live still runs them with their old code, and they work differently. All five share one LFO class, `OStereoEventLfo`, which never looks at the song position. It runs freely, and two other objects send it events:

- `OOnOffControlRateProcessor` sends a tick every few samples, 16 to 100 depending on the device. Each tick moves the LFO on.
- `OQuantizeProcessor` sends an event on the beat grid while the song plays. It puts the LFO back to the start of its cycle. A second one times the steps if the LFO's **Quantize** switch is on.

Only the events from the beat grid depend on the song position, so only they are delayed (`beatFire`, `tickFire`). PDC Align stores such an event with its time and delivers it with the first tick that is at least *N* samples later. Up to 256 can wait. If more arrive, the oldest is delivered early. Live's own LFO code does everything else.

Both classes are used in other places too. PDC Align acts only if the object belongs to the LFO of a device that it has linked, and passes everything else straight on. An LFO is linked only if its ticks were found as well, so that no event can be stuck.

**Measured.** In Live 12.4.15 and 13.0b29, one copy of each device was placed before and one after 5120 samples of latency, and the two LFOs were compared at every tick while a loop played. After the start, and after stopping and starting again, the later copy did exactly what the earlier one had done 5120 samples before. Auto Filter's ticks are 100 samples apart, so it matched to within one tick. With the correction switched off, both copies ran at the same time.

**Not covered:** a tempo change alters the speed of this LFO at once, *N* samples early. The next event from the beat grid puts that right. After a latency change, too, the LFO is realigned at its next restart, which can take one LFO cycle.

## Faster loading

This part is independent of the timing correction. (`src/import_boost.cpp`)

**Why loading is slow.** While Live loads a project or imports audio, its main thread sends hundreds of requests to the audio thread, one after the other. The audio thread picks up a request only when the next hardware buffer is due. At 2048 samples and 48 kHz a buffer lasts 43 ms, so 500 requests that each wait for a full buffer would add 21 seconds of doing nothing.

**What Live already does.** If a request is not picked up for three seconds, Live processes the queue on the main thread. A lock makes sure that the audio thread is not processing at the same moment.

**What PDC Align changes.** It calls that same Live function after 1 ms instead of 3 seconds. While Live waits, it keeps calling a "give time" callback, which is an empty function while an audio device runs. PDC Align replaces that empty function and acts only if all of this is true:

- the call comes from the main thread, inside the wait for the audio queue
- that wait has lasted at least 1 ms
- the audio engine is running on a real audio device
- the song is stopped, checked under Live's own lock right before

During playback nothing is processed early and loading is as fast as without the patch.

**The cost.** If the audio thread is due while the main thread is processing, it skips that one buffer, just as with Live's own three-second fallback. The song is stopped then, but something that is still sounding, such as a reverb tail or a monitored input, can have a short gap. If you notice that, turn off **Settings → Faster project loading**.

Buffer sizes, file reading, the messages themselves and the conditions that Live waits for are not changed.

## Finding the right places in any Live 12 or 13

There is no table of builds or addresses. `src/live_layout.cpp` searches the loaded program at every start. In tests this took between 0.15 and 0.6 seconds.

- **Classes** are found by name. C++ programs contain type information with class names, and it leads to the class's table of functions.
- **Built-in device and LFO functions** are found by their exported symbol names.
- **Fourteen other functions** are recognized by a fingerprint. This is a hash of the function's instructions, without the parts that depend on where the code was linked. For three of them, object offsets and small constants are left out as well and checked separately. All fourteen fingerprints are the same in both tested versions.
- **Field offsets** tell where a value is inside an object. Some differ between versions, so they are read from Live's own instructions that use them:

| Field | Live 12.4.15 | Live 13.0b29 |
|---|---|---|
| device → model | `0x1d8` | `0x1b8` |
| scheduler → parent scheduler | `0x220` | `0x230` |
| clock → current time | `0x98` | `0xa0` |

Where possible, several instructions must agree on an offset. Everything must be found exactly once. A few offsets that are the same in both versions are constants in the source, because the code that was checked does not show them.

## When something does not match

| Not recognized | What stays off |
|---|---|
| Plugin units | All timing correction |
| VST3 | VST3 and VST2, because VST2 is checked against VST3 |
| VST2 | VST2 |
| Live's clock | Built-in devices and faster loading |
| The classes for built-in devices | All built-in devices |
| One built-in device | That device |
| The LFO of the older devices | All older devices |
| The audio queue | Faster loading |

The log then says `not recognized in this Live`, `status.txt` shows `FAILED` for that part, and the app says that the patch is only partly working. Live itself runs normally without that part.

Other safeguards:

- When PDC Align follows Live's objects to link a device or to check that the song is stopped, it reads them through a system call that returns an error for a bad address instead of crashing.
- The class of every known device is checked again before its latency is read. If the object is gone, it is forgotten.
- Memory that the audio thread may still be using is never freed, and is reused only after three seconds.

What these checks cannot catch is a future build that keeps the same code but gives a field a new meaning. That is why builds other than the tested ones are called untested.

## Threads and timing

- **Main thread:** a timer runs every 30 ms. It reads latencies and links new devices. Links are confirmed about every 0.12 seconds, and on every run in a device's first two seconds.
- **Audio thread:** PDC Align's own code there does not allocate memory, take locks or write files. It finds a plugin's record in a lock-free table.
- **Faster loading:** every 50 ms a background timer checks that the "give time" callback is still in place, because Live sets it again when the audio device changes.

## Known limits

- It has not been confirmed with a null test yet.
- Audio Units and built-in devices not listed above are not touched.
- A latency change is noticed at the next 30 ms check, so it is not sample-accurate.
- Built-in devices are only partly covered, see [above](#built-in-devices).
- Faster loading has been tested with audio imports in Live 13, not yet in Live 12.

## Files

PDC Align writes to `~/Library/Application Support/PDC Align/`. The app also has its own preferences.

| File | Purpose |
|---|---|
| `libPDCAlign.dylib` | the installed library |
| `status.txt` | what is linked and corrected now |
| `macOS.log` | startup checks, linked devices and errors |
| `settings.ini` | `vst3`, `vst2`, `devices`, `import_boost`, `loading_diagnostics`: `true` or `false` |
| `loading_diagnostics.txt` | only with `loading_diagnostics = true`: how long each load waited, and for what |

There is no network access.

## Checking it yourself

**See what is found in your copy of Live.** Run `bash build.sh`, then the command below. It prints the result and exits before Live starts.

```bash
DYLD_INSERT_LIBRARIES=build/test_layout.dylib "/Applications/Ableton Live 12 Suite.app/Contents/MacOS/Live"
```

**Test the timing.**

1. Put a click on a track, then a device with a known latency, then the device under test with an obvious synced effect.
2. Render with and without the patch.
3. Compare the phase. Repeat for start, stop, loop, jump and tempo change.

**Read the code.** `src/transport.h` holds the timing logic, `src/pdc_align_mac.cpp` everything that is replaced for it, `src/import_boost.cpp` the faster loading and `src/live_layout.cpp` the search.
