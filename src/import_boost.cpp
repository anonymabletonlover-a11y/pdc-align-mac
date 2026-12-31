// Fast project loading for Ableton Live 12 and 13 ARM64.
//
// While loading, Live's main thread sends hundreds of requests to the audio
// thread and idles until the next hardware buffer picks each one up. If that
// takes three seconds, Live falls back to processing the queue on the main
// thread under the engine lock. This module calls the same Live routine early.
// The audio callback takes the same lock, so both never process the queue
// together; a callback that finds it taken skips one buffer. That is why the
// queue is never touched while the transport runs.
//
// The way in: while a hardware audio device runs, Live's registered GiveTime
// callback is an empty function that every cooperative wait loop calls on each
// spin. Only that empty callback is replaced. No instruction, wait condition,
// message or buffer size changes. A callback that Live registers for its own
// use is left alone.

#include "import_boost.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace {

using Callback = void (*)(void*);

enum class Boost {
    drained,        // Live's routine ran and the queue was processed
    busy,           // the audio thread is processing right now
    playing,        // transport runs: left to the audio thread
    unavailable     // engine stopped, offline, other thread context, no song
};

const LiveLayout* s_live = nullptr;

constexpr uintptr_t kEngineGraph = 0x30;
constexpr uintptr_t kGraphRoot = 0x18;
constexpr uintptr_t kRootScheduler = 0x10;
constexpr uint32_t kMainContext = 0x100500;

template <typename T> T function(uintptr_t address) {
    return reinterpret_cast<T>(address + s_live->slide);
}
template <typename T> T field(const unsigned char* object, uintptr_t offset) {
    return *reinterpret_cast<const T*>(object + offset);
}
template <typename T> bool safeRead(const void* address, T& out) {
    vm_size_t copied = 0;
    return address && vm_read_overwrite(mach_task_self(), reinterpret_cast<vm_address_t>(address), sizeof(T),
                                        reinterpret_cast<vm_address_t>(&out), &copied) == KERN_SUCCESS &&
           copied == sizeof(T);
}

// Reads the last block's play state. The graph may only be followed while the
// engine lock is held; nothing here calls into Live or writes to its objects.
// These three links are not named by any code the finder reads, so every step
// is a checked read and the clock at the end must look like a clock.
Boost transportState(const unsigned char* engine) {
    const unsigned char *graph = nullptr, *root = nullptr, *scheduler = nullptr, *clock = nullptr;
    unsigned char playing = 0xff;
    double beatsPerSample = -1;
    if (!safeRead(engine + kEngineGraph, graph) || !graph || !safeRead(graph + kGraphRoot, root) || !root ||
        !safeRead(root + kRootScheduler, scheduler) || !scheduler ||
        !safeRead(scheduler + s_live->schedulerTime, clock) || !clock ||
        !safeRead(clock + s_live->clockPlaying, playing) || playing > 1 ||
        !safeRead(clock + s_live->clockBeatsPerSample, beatsPerSample) ||
        !(beatsPerSample >= 0 && beatsPerSample < 0.1))
        return Boost::unavailable;
    return playing ? Boost::playing : Boost::drained;
}

// Main thread only, from inside Live's wait for the audio queue.
Boost tryImportBoost() {
    auto* engine = function<unsigned char* (*)()>(s_live->engineGetter)();
    if (!engine || field<unsigned char>(engine, s_live->engineRunning) != 1 ||
        field<unsigned char>(engine, s_live->enginePseudo) != 0 ||
        !(function<uint32_t (*)()>(s_live->ownsAudio)() & 1) ||
        !(function<uint32_t (*)(uint32_t)>(s_live->isContext)(kMainContext) & 1))
        return Boost::unavailable;

    unsigned char* lock = engine + s_live->engineLock;
    if (__atomic_exchange_n(lock, 1, __ATOMIC_ACQ_REL)) return Boost::busy;
    const Boost state = transportState(engine);
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
    if (state != Boost::drained) return state;

    return function<uint32_t (*)(void*, uint32_t)>(s_live->tryDrain)(engine, kMainContext) & 1
        ? Boost::drained : Boost::busy;
}

constexpr uint64_t kMs = 1000000ULL;
constexpr uint64_t kGapNs = kMs / 2;           // splits waits without a token
constexpr uint64_t kTickNs = 50 * kMs;
constexpr uint64_t kStallNs = 100 * kMs;       // a visible GUI stall
constexpr uint64_t kQuietNs = 2000 * kMs;      // ends one measured load
constexpr uint64_t kBoostAfterNs = kMs;        // small buffers answer sooner
constexpr uint64_t kBoostRetryNs = 100 * kMs;  // after playing / unavailable
constexpr int kSites = 32;
constexpr int kBuckets = 5;                    // <1, 1-5, 5-20, 20-50, >50 ms

struct Site {
    uintptr_t address;   // return address without slide; written once
    uint64_t spins, waits, waitNs;
};

struct Totals {
    Site sites[kSites];
    uint64_t buckets[kBuckets];
    uint64_t otherThreadSpins;
    uint64_t stallNs;
    uint64_t boosts, boostNs, leftPlaying;
};

char s_reportPath[1200]{};
void* s_null = nullptr;          // the empty callback, once seen
mach_timebase_info_data_t s_timebase{1, 1};

// Written by the main thread only (except otherThreadSpins and stallNs),
// read by the reporting queue through relaxed atomics.
Totals s_totals{};
uint64_t s_maxAudioNs = 0;
uint64_t s_maxStallNs = 0;

// Main thread only: the wait that is currently in progress.
Site* s_current = nullptr;
uint64_t s_token = 0, s_begin = 0, s_last = 0;
bool s_boost = false, s_boosting = false;
uint64_t s_boostNext = 0;
int s_boostsInWait = 0;
uint64_t s_maxBoostNs = 0;

uint64_t s_pingSent = 0;      // nonzero while a heartbeat is queued on main
bool s_measure = false;
dispatch_queue_t s_queue = nullptr;
dispatch_source_t s_timer = nullptr;
uint64_t s_installs = 0;

template <typename T> T load(const T& v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
void add(uint64_t& v, uint64_t d) { __atomic_store_n(&v, load(v) + d, __ATOMIC_RELAXED); }
void raise(uint64_t& v, uint64_t d) { if (d > load(v)) __atomic_store_n(&v, d, __ATOMIC_RELAXED); }

uint64_t now() {
    return mach_absolute_time() * s_timebase.numer / s_timebase.denom;
}
uintptr_t audioSite() { return s_live->audioWait + 0x88; }

Site* findSite(uintptr_t address) {
    for (int i = 0; i < kSites - 1; ++i) {
        Site& site = s_totals.sites[i];
        const uintptr_t known = load(site.address);
        if (known == address) return &site;
        if (!known) {
            __atomic_store_n(&site.address, address, __ATOMIC_RELEASE);
            return &site;
        }
    }
    s_totals.sites[kSites - 1].address = 1;    // overflow row
    return &s_totals.sites[kSites - 1];
}

void finishWait() {
    if (!s_current) return;
    if (s_current->address == audioSite()) {
        const uint64_t length = s_last - s_begin;
        const int bucket = length < kMs ? 0 : length < 5 * kMs ? 1
                         : length < 20 * kMs ? 2 : length < 50 * kMs ? 3 : 4;
        add(s_totals.buckets[bucket], 1);
        raise(s_maxAudioNs, length);
    }
    s_current = nullptr;
}

void recordSpin(uintptr_t address, uint64_t token, uint64_t time) {
    const bool same = s_current && s_current->address == address &&
        (token ? token == s_token : time - s_last < kGapNs);
    if (same) {
        add(s_current->waitNs, time - s_last);
    } else {
        finishWait();
        s_current = findSite(address);
        s_token = token;
        s_begin = time;
        s_boostsInWait = 0;
        add(s_current->waits, 1);
    }
    add(s_current->spins, 1);
    s_last = time;
}

void boost(uint64_t time) {
    if (!s_boost || time - s_begin < kBoostAfterNs || time < s_boostNext) return;
    s_boosting = true;   // stays set, disabling the boost, if Live ever throws
    const Boost result = tryImportBoost();
    s_boosting = false;
    if (result == Boost::busy) return;
    if (result != Boost::drained) {
        if (result == Boost::playing) add(s_totals.leftPlaying, 1);
        s_boostNext = time + kBoostRetryNs;
        return;
    }
    const uint64_t end = now();
    add(s_totals.boosts, 1);
    add(s_totals.boostNs, end - time);
    raise(s_maxBoostNs, end - time);
    s_last = end;        // real work is not waiting
    if (++s_boostsInWait >= 3) s_boostNext = end + kMs;
}

// Frame chain: probe -> GiveTime thunk -> the wait loop. The thunk's prologue
// and the wait loop's frame size are verified before installation.
__attribute__((noinline)) void probe(void*) {
    if (!pthread_main_np()) {
        __atomic_fetch_add(&s_totals.otherThreadSpins, 1, __ATOMIC_RELAXED);
        return;
    }
    if (s_boosting) return;
    void** thunkFrame = *static_cast<void***>(__builtin_frame_address(0));
    const uintptr_t address = reinterpret_cast<uintptr_t>(thunkFrame[1]) - static_cast<uintptr_t>(s_live->slide);
    uint64_t token = 0;
    if (address == audioSite()) {
        // The loop keeps its own start time at fp-0x40; it identifies one wait.
        const auto* frame = static_cast<const unsigned char*>(thunkFrame[0]);
        token = *reinterpret_cast<const uint64_t*>(frame - 0x40);
    }
    const uint64_t time = now();
    recordSpin(address, token, time);
    if (address == audioSite()) boost(time);
}

// The finder has verified the thunk and the whole wait loop. Only an empty
// function of Live itself with an empty context is ever replaced.
bool installProbe() {
    void** slot = reinterpret_cast<void**>(s_live->giveTimeSlot + s_live->slide);
    void* current = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!current || __atomic_load_n(slot + 1, __ATOMIC_ACQUIRE)) return false;
    if (current != s_null) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(current) - static_cast<uintptr_t>(s_live->slide);
        uint32_t first = 0;
        if (address < s_live->textStart || address >= s_live->textStart + s_live->textSize ||
            !safeRead(current, first) || first != 0xd65f03c0) // ret
            return false;
        s_null = current;
    }
    return __atomic_compare_exchange_n(slot, &current, reinterpret_cast<void*>(&probe),
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

void report(const char* format, ...) __attribute__((format(printf, 1, 2)));
void report(const char* format, ...) {
    FILE* file = fopen(s_reportPath, "a");
    if (!file) return;
    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);
    fclose(file);
}
void stamp(char (&text)[32]) {
    const time_t t = time(nullptr);
    struct tm local;
    localtime_r(&t, &local);
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
}
double seconds(uint64_t ns) { return static_cast<double>(ns) / 1e9; }

struct Load {
    bool active;
    uint64_t begin, lastActive;
    char started[32];
    Totals before;
};
Load s_load{};
Totals s_previous{};

void snapshot(Totals& out) {
    for (int i = 0; i < kSites; ++i) {
        out.sites[i].address = __atomic_load_n(&s_totals.sites[i].address, __ATOMIC_ACQUIRE);
        out.sites[i].spins = load(s_totals.sites[i].spins);
        out.sites[i].waits = load(s_totals.sites[i].waits);
        out.sites[i].waitNs = load(s_totals.sites[i].waitNs);
    }
    for (int i = 0; i < kBuckets; ++i) out.buckets[i] = load(s_totals.buckets[i]);
    out.otherThreadSpins = load(s_totals.otherThreadSpins);
    out.stallNs = load(s_totals.stallNs);
    out.boosts = load(s_totals.boosts);
    out.boostNs = load(s_totals.boostNs);
    out.leftPlaying = load(s_totals.leftPlaying);
}
uint64_t spins(const Totals& t) {
    uint64_t sum = 0;
    for (const Site& site : t.sites) sum += site.spins;
    return sum;
}

void writeLoad(const Totals& after) {
    const Totals& before = s_load.before;
    const uint64_t length = s_load.lastActive - s_load.begin;
    Site audio{}, other{};
    for (int i = 0; i < kSites; ++i) {
        Site& sum = after.sites[i].address == audioSite() ? audio : other;
        sum.spins += after.sites[i].spins - before.sites[i].spins;
        sum.waits += after.sites[i].waits - before.sites[i].waits;
        sum.waitNs += after.sites[i].waitNs - before.sites[i].waitNs;
    }
    const uint64_t stall = after.stallNs - before.stallNs;
    const uint64_t longest = __atomic_exchange_n(&s_maxAudioNs, 0, __ATOMIC_RELAXED);
    const uint64_t longestBoost = __atomic_exchange_n(&s_maxBoostNs, 0, __ATOMIC_RELAXED);
    const uint64_t longestStall = __atomic_exchange_n(&s_maxStallNs, 0, __ATOMIC_RELAXED);
    if (audio.waitNs + other.waitNs < 5 * kMs && stall < 200 * kMs) return;
    uint64_t b[kBuckets];
    for (int i = 0; i < kBuckets; ++i) b[i] = after.buckets[i] - before.buckets[i];
    report("[%s] Loading: %.2f s\n"
           "  Interface blocked: %.2f s (longest %.2f s)\n"
           "  Waiting for the audio thread: %.2f s, %llu times, average %.1f ms, longest %.1f ms\n"
           "    <1 ms: %llu | 1-5: %llu | 5-20: %llu | 20-50: %llu | >50: %llu\n"
           "  Other waits: %.2f s, %llu times\n",
           s_load.started, seconds(length), seconds(stall), seconds(longestStall),
           seconds(audio.waitNs), audio.waits,
           audio.waits ? static_cast<double>(audio.waitNs) / 1e6 / static_cast<double>(audio.waits) : 0.0,
           static_cast<double>(longest) / 1e6, b[0], b[1], b[2], b[3], b[4],
           seconds(other.waitNs), other.waits);
    for (int i = 0; i < kSites; ++i) {
        const uint64_t waits = after.sites[i].waits - before.sites[i].waits;
        if (!waits || after.sites[i].address == audioSite()) continue;
        const double length = seconds(after.sites[i].waitNs - before.sites[i].waitNs);
        if (i == kSites - 1) report("    elsewhere: %.3f s, %llu times\n", length, waits);
        else report("    0x%lx: %.3f s, %llu times\n", after.sites[i].address, length, waits);
    }
    const uint64_t boosts = after.boosts - before.boosts;
    if (!s_boost) report("  Fast loading: off\n");
    else report("  Fast loading: %llu times, %.2f s of work, longest %.1f ms%s\n",
                boosts, seconds(after.boostNs - before.boostNs),
                static_cast<double>(longestBoost) / 1e6,
                after.leftPlaying != before.leftPlaying ? " (paused during playback)" : "");
    const uint64_t threads = after.otherThreadSpins - before.otherThreadSpins;
    if (threads) report("  Wait spins on other threads: %llu\n", threads);
    report("\n");
}

void heartbeat(void*) {
    finishWait();
    const uint64_t delay = now() - __atomic_load_n(&s_pingSent, __ATOMIC_ACQUIRE);
    if (delay >= kStallNs) {
        add(s_totals.stallNs, delay);
        raise(s_maxStallNs, delay);
    }
    __atomic_store_n(&s_pingSent, 0, __ATOMIC_RELEASE);
}

void tick(void*) {
    if (installProbe() && ++s_installs == 1 && s_measure) {
        char text[32];
        stamp(text);
        report("[%s] Measuring\n\n", text);
    }
    if (!s_measure) return;
    const uint64_t time = now();
    const uint64_t sent = __atomic_load_n(&s_pingSent, __ATOMIC_ACQUIRE);
    const bool stalled = sent && time - sent >= kStallNs;

    static Totals current;
    snapshot(current);
    const bool active = stalled || spins(current) != spins(s_previous) ||
                        current.stallNs != s_previous.stallNs;
    if (active) {
        if (!s_load.active) {
            s_load.active = true;
            s_load.begin = stalled ? sent : time - kTickNs;
            s_load.before = s_previous;
            stamp(s_load.started);
        }
        s_load.lastActive = time;
    } else if (s_load.active && time - s_load.lastActive >= kQuietNs) {
        writeLoad(current);
        s_load.active = false;
    }
    s_previous = current;
    if (!sent) {
        __atomic_store_n(&s_pingSent, time, __ATOMIC_RELEASE);
        dispatch_async_f(dispatch_get_main_queue(), nullptr, heartbeat);
    }
}

// Quitting Live within the quiet period must not lose the last load.
void saveActiveLoad(void*) {
    if (!s_load.active) return;
    static Totals last;
    snapshot(last);
    writeLoad(last);
    s_load.active = false;
    s_previous = last;
}
void applicationWillTerminate(CFNotificationCenterRef, void*, CFStringRef, const void*, CFDictionaryRef) {
    finishWait();
    dispatch_sync_f(s_queue, nullptr, saveActiveLoad);
}
__attribute__((destructor)) void processExit() {
    if (s_queue && s_measure && pthread_main_np()) dispatch_sync_f(s_queue, nullptr, saveActiveLoad);
}

} // namespace

bool startImportBoost(const LiveLayout& live, const char* directory, bool boost, bool measure) {
    if (!live.import || !directory || !*directory) return false;
    s_live = &live;
    mach_timebase_info(&s_timebase);
    snprintf(s_reportPath, sizeof(s_reportPath), "%s/loading_diagnostics.txt", directory);
    s_measure = measure;
    s_boost = boost;
    s_queue = dispatch_queue_create("pdc.align.loading", nullptr);
    s_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, s_queue);
    if (!s_timer) return false;
    if (measure) {
        char text[32];
        stamp(text);
        report("==== %s: %s, fast loading %s ====\n", text, live.name, boost ? "on" : "off");
        CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), &s_queue,
            applicationWillTerminate, CFSTR("NSApplicationWillTerminateNotification"),
            nullptr, CFNotificationSuspensionBehaviorDeliverImmediately);
    }
    // Live registers its callbacks again when the audio device changes.
    dispatch_source_set_timer(s_timer, dispatch_time(DISPATCH_TIME_NOW, 500 * kMs), kTickNs, 10 * kMs);
    dispatch_source_set_event_handler_f(s_timer, tick);
    dispatch_resume(s_timer);
    return true;
}
