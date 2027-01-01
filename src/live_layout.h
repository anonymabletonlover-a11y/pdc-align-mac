// Finds the parts of Ableton Live that PDC Align needs, in any Live 12 or 13
// ARM64 build, by class names, code shape and the field offsets that Live's own
// instructions use. There is no table of builds or addresses. Every part that is
// not found exactly once is reported as missing and is left alone.
#pragma once
#include <cstdint>

constexpr int kDeviceKinds = 8;
constexpr int kKitClassCount = 8;
constexpr int kNewKitClasses = 5; // the rest only hold older devices

// Slots shared by all device units and modules (the same base classes).
constexpr int kProcessSlot = 21;
constexpr int kConnectSlot = 23;
constexpr int kDisconnectSlot = 24;
constexpr int kFireSlot = 3; // of a processor that runs at set times
constexpr int kLatencySlot = 56;
constexpr int kModuleListSlot = 67;

// Addresses are static: without the ASLR slide. Offsets are in bytes.
struct LiveLayout {
    int major = 0;
    char name[48]{};                 // "Live 12.4.15"
    intptr_t slide = 0;
    uintptr_t textStart = 0, textSize = 0;

    bool units = false;              // plug-in device units and their latency
    uintptr_t unitVtable = 0, unitConnect = 0, unitDisconnect = 0, unitLatency = 0;
    uintptr_t vst3InfoVtable = 0, vst2InfoVtable = 0;
    uintptr_t unitToDevice = 0, deviceToModel = 0;
    uintptr_t blockLength = 0;

    bool vst3 = false, vst2 = false; // transport lists of the plug-in wrappers
    uintptr_t vst3Vtable = 0, vst3Process = 0, vst3Provider = 0, vst3AraPosition = 0;
    uintptr_t vst2Vtable = 0, vst2Process = 0, vst2Provider = 0;
    uintptr_t providerCurrent = 0;

    bool clock = false;              // scheduler and its transport clock
    uintptr_t clockRead = 0;
    uintptr_t schedulerTime = 0, schedulerValid = 0, schedulerParent = 0;
    uintptr_t schedulerDomain = 0, domainState = 0;
    uintptr_t clockBeatsPerSample = 0, clockPlaying = 0, clockPosition = 0;
    uintptr_t clockPositionCopy = 0, clockPositionSamples = 0, clockFreePosition = 0;
    uintptr_t clockTime = 0, clockAnchorTime = 0, clockAnchorPosition = 0, clockSize = 0;

    bool kit = false;                // units of the built-in devices
    uintptr_t holderVtable = 0, moduleList = 0;
    struct KitClass { uintptr_t vtable, connect, disconnect; } kitClass[kKitClassCount]{};

    // The LFO of the older Auto Pan, Auto Filter, Phaser, Flanger and Frequency
    // Shifter. Separate processors send it events: one on the beat grid, one
    // every few samples.
    bool oldLfo = false;
    uintptr_t lfoUnit[2]{}, lfoVtable = 0, lfoScheduler = 0;
    uintptr_t lfoRestart = 0, lfoHold = 0, lfoTick = 0;       // what the LFO receives
    uintptr_t beatVtable = 0, beatFire = 0, tickVtable = 0, tickFire = 0; // who sends it

    struct Device {                  // built-in processors; functions + __got entries
        bool found;
        uintptr_t vtable;
        uintptr_t process, processGot, init, initGot;
        uintptr_t jump, jumpGot, tempo, tempoGot, transport, transportGot;
        uintptr_t wake, wakeGot, rate, rateGot; // these set the position again
    } device[kDeviceKinds]{};

    bool import = false;             // waits of the main thread for the audio queue
    uintptr_t giveTime = 0, giveTimeSlot = 0, audioWait = 0;
    uintptr_t engineGetter = 0, ownsAudio = 0, isContext = 0, tryDrain = 0;
    uintptr_t engineRunning = 0, engineLock = 0, enginePseudo = 0;
};

using LayoutLog = void (*)(const char* format, ...);

// The main program, if it is an ARM64 Live 12 or 13. Otherwise false.
bool identifyLive(LiveLayout& layout, LayoutLog log);
// Fills the rest. Reads Live's code and constants; changes nothing.
void findLiveLayout(LiveLayout& layout, LayoutLog log);

extern const char* const kDeviceLabels[kDeviceKinds];
extern const char* const kOldDeviceLabels[kKitClassCount]; // by unit class
