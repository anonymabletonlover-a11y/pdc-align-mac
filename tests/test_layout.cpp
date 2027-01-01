// Runs the finder inside a real copy of Live and prints what it found:
//   DYLD_INSERT_LIBRARIES=build/test_layout.dylib ".../Contents/MacOS/Live"
// Live's own code does not start; the process ends with 0 if everything was found.
#include "../src/live_layout.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <unistd.h>

static void print(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    std::vprintf(format, arguments);
    va_end(arguments);
    std::puts("");
}

__attribute__((constructor)) static void run() {
    LiveLayout l;
    if (!identifyLive(l, print)) { std::fflush(stdout); _exit(2); }
    const auto begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    findLiveLayout(l, print);
    print("%s: %.0f ms", l.name, static_cast<double>(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - begin) / 1e6);
    print("units=%d vst3=%d vst2=%d clock=%d kit=%d oldLfo=%d import=%d",
          l.units, l.vst3, l.vst2, l.clock, l.kit, l.oldLfo, l.import);
#define SHOW(field) print(#field " 0x%lx", static_cast<unsigned long>(l.field))
    SHOW(textStart); SHOW(textSize);
    SHOW(unitVtable); SHOW(unitConnect); SHOW(unitDisconnect); SHOW(unitLatency);
    SHOW(vst3InfoVtable); SHOW(vst2InfoVtable); SHOW(unitToDevice); SHOW(deviceToModel); SHOW(blockLength);
    SHOW(vst3Vtable); SHOW(vst3Process); SHOW(vst3Provider); SHOW(vst3AraPosition);
    SHOW(vst2Vtable); SHOW(vst2Process); SHOW(vst2Provider); SHOW(providerCurrent);
    SHOW(clockRead); SHOW(schedulerTime); SHOW(schedulerValid); SHOW(schedulerParent);
    SHOW(schedulerDomain); SHOW(domainState);
    SHOW(clockBeatsPerSample); SHOW(clockPlaying); SHOW(clockPosition); SHOW(clockPositionCopy);
    SHOW(clockPositionSamples); SHOW(clockFreePosition); SHOW(clockTime); SHOW(clockAnchorTime);
    SHOW(clockAnchorPosition); SHOW(clockSize);
    SHOW(holderVtable); SHOW(moduleList);
    for (const auto& k : l.kitClass) print("kitClass 0x%lx 0x%lx 0x%lx", k.vtable, k.connect, k.disconnect);
    SHOW(lfoUnit[0]); SHOW(lfoUnit[1]); SHOW(lfoVtable); SHOW(lfoScheduler);
    SHOW(lfoRestart); SHOW(lfoHold); SHOW(lfoTick);
    SHOW(beatVtable); SHOW(beatFire); SHOW(tickVtable); SHOW(tickFire);
    bool all = l.units && l.vst3 && l.vst2 && l.clock && l.kit && l.oldLfo && l.import;
    for (const auto& k : l.kitClass) all &= k.vtable != 0;
    for (int i = 0; i < kDeviceKinds; ++i) {
        const auto& d = l.device[i];
        all &= d.found;
        print("%s: %d 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx 0x%lx", kDeviceLabels[i], d.found,
              d.vtable, d.process, d.processGot, d.init, d.initGot, d.jump, d.jumpGot,
              d.tempo, d.tempoGot, d.transport, d.transportGot,
              d.wake, d.wakeGot, d.rate, d.rateGot);
    }
    SHOW(giveTime); SHOW(giveTimeSlot); SHOW(audioWait); SHOW(engineGetter); SHOW(ownsAudio);
    SHOW(isContext); SHOW(tryDrain); SHOW(engineRunning); SHOW(engineLock); SHOW(enginePseudo);
    std::fflush(stdout);
    _exit(all ? 0 : 1);
}
