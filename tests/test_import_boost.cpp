// Tests the wait accounting, the timing policy and the locking of fast project
// loading against a small stand-in for Live's engine.
#include "../src/import_boost.cpp"

#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); _exit(1); } } while (0)

static LiveLayout f_live;

static void testWaits() {
    f_live.audioWait = 0x100002000;
    const uintptr_t a = audioSite(), other = 0x1026a170c;
    recordSpin(a, 1, 0);
    recordSpin(a, 1, 40 * kMs);                   // same token: one 40 ms wait
    recordSpin(a, 2, 40 * kMs + 1000);            // new token: a second wait
    recordSpin(a, 2, 43 * kMs + 1000);
    recordSpin(other, 0, 50 * kMs);
    recordSpin(other, 0, 50 * kMs + 1000);
    recordSpin(other, 0, 60 * kMs);               // gap: a new wait, gap not counted
    finishWait();
    CHECK(s_totals.sites[0].waits == 2 && s_totals.sites[0].waitNs == 43 * kMs);
    CHECK(s_totals.sites[1].waits == 2 && s_totals.sites[1].waitNs == 1000);
    CHECK(s_totals.buckets[3] == 1 && s_totals.buckets[1] == 1);
    CHECK(s_maxAudioNs == 40 * kMs);
    for (uintptr_t i = 0; i < 100; ++i) recordSpin(0x200000000 + i * 4, 0, 100 * kMs * (i + 2));
    finishWait();
    CHECK(s_totals.sites[kSites - 1].waits > 60);  // overflow stays in bounds
}
static void testReport() {
    snprintf(s_reportPath, sizeof(s_reportPath), "/tmp/pdc_loading_test_%d.txt", getpid());
    const uint64_t end = now() + 6000 * kMs;
    s_measure = true;
    static Totals zero;
    s_load = Load{true, 0, 3420 * kMs, "2026-12-31 12:00:00", zero};
    snapshot(s_previous);
    writeLoad(s_previous);
    s_load.active = false;
    dispatch_queue_t queue = dispatch_queue_create("test", nullptr);
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, kTickNs, 0);
    // installProbe() needs Live; give it a private slot holding a foreign value.
    static void* slot[2] = {&slot, nullptr};
    f_live.giveTimeSlot = reinterpret_cast<uintptr_t>(slot);
    dispatch_source_set_event_handler_f(timer, tick);
    dispatch_resume(timer);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.3, false);
    for (const uint64_t busy = now() + 700 * kMs; now() < busy;) {}   // blocked GUI
    while (now() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    dispatch_source_cancel(timer);
    dispatch_sync_f(queue, nullptr, [](void*) {});
    FILE* file = fopen(s_reportPath, "r");
    CHECK(file);
    char text[8192]{};
    fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    unlink(s_reportPath);
    fputs(text, stdout);
    CHECK(strstr(text, "2 times, average 21.5 ms, longest 40.0 ms"));
    const char* second = strstr(text + 10, "Loading: 0.");
    CHECK(second && strstr(second, "blocked: 0.") );
}
// A stand-in for Live: same object offsets, same lock protocol.
constexpr uintptr_t kEngineRunning = 0x0c, kEngineLock = 0x0e, kClockPlaying = 0x68;
alignas(8) static unsigned char f_engine[0x200], f_graph[0x20], f_root[0x18],
    f_scheduler[0x200], f_clock[0x80];
static bool f_noEngine = false;
static uint32_t f_owns = 1, f_context = kMainContext;
static int f_drains = 0, f_unlockedDrains = 0;
static uint64_t f_drainNs = 0;
static unsigned char* fakeEngine() { return f_noEngine ? nullptr : f_engine; }
static uint32_t fakeOwns() { return f_owns; }
static uint32_t fakeIsContext(uint32_t context) { return context == f_context; }
static uint32_t fakeDrain(void* engine, uint32_t context) {
    if (engine != f_engine || context != kMainContext) ++f_unlockedDrains;
    if (__atomic_exchange_n(f_engine + kEngineLock, 1, __ATOMIC_ACQ_REL)) return 0;
    ++f_drains;
    for (const uint64_t end = now() + f_drainNs; now() < end;) {}
    __atomic_store_n(f_engine + kEngineLock, 0, __ATOMIC_RELEASE);
    return 1;
}
static void link(unsigned char* object, uintptr_t offset, void* target) {
    memcpy(object + offset, &target, sizeof(target));
}
static void testBoost() {
    f_live.engineGetter = reinterpret_cast<uintptr_t>(&fakeEngine);
    f_live.ownsAudio = reinterpret_cast<uintptr_t>(&fakeOwns);
    f_live.isContext = reinterpret_cast<uintptr_t>(&fakeIsContext);
    f_live.tryDrain = reinterpret_cast<uintptr_t>(&fakeDrain);
    f_live.engineRunning = kEngineRunning;
    f_live.engineLock = kEngineLock;
    f_live.enginePseudo = 0x1f0;
    f_live.schedulerTime = 0x1b0;
    f_live.clockPlaying = kClockPlaying;
    f_live.clockBeatsPerSample = 0x30;
    link(f_engine, kEngineGraph, f_graph);
    link(f_graph, kGraphRoot, f_root);
    link(f_root, kRootScheduler, f_scheduler);
    link(f_scheduler, 0x1b0, f_clock);
    f_engine[kEngineRunning] = 1;
    unsigned char& lock = f_engine[kEngineLock];

    CHECK(tryImportBoost() == Boost::drained && f_drains == 1 && !lock);
    f_clock[kClockPlaying] = 1;                   // never while the transport runs
    CHECK(tryImportBoost() == Boost::playing && f_drains == 1 && !lock);
    f_clock[kClockPlaying] = 0;
    lock = 1;                                     // the audio thread is processing
    CHECK(tryImportBoost() == Boost::busy && f_drains == 1 && lock == 1);
    lock = 0;
    f_engine[kEngineRunning] = 0; CHECK(tryImportBoost() == Boost::unavailable);
    f_engine[kEngineRunning] = 1;
    f_engine[0x1f0] = 1; CHECK(tryImportBoost() == Boost::unavailable);
    f_engine[0x1f0] = 0;
    f_owns = 0; CHECK(tryImportBoost() == Boost::unavailable); f_owns = 1;
    f_context = 0x10100; CHECK(tryImportBoost() == Boost::unavailable); f_context = kMainContext;
    f_noEngine = true; CHECK(tryImportBoost() == Boost::unavailable); f_noEngine = false;
    const struct { unsigned char* object; uintptr_t offset; void* target; } links[] = {
        {f_engine, kEngineGraph, f_graph}, {f_graph, kGraphRoot, f_root},
        {f_root, kRootScheduler, f_scheduler}, {f_scheduler, 0x1b0, f_clock}};
    for (const auto& l : links) {                 // unknown play state: do nothing
        link(l.object, l.offset, nullptr);
        CHECK(tryImportBoost() == Boost::unavailable && !lock);
        link(l.object, l.offset, l.target);
    }
    f_clock[kClockPlaying] = 7;                   // does not look like a clock
    CHECK(tryImportBoost() == Boost::unavailable && !lock);
    f_clock[kClockPlaying] = 0;
    link(f_root, kRootScheduler, reinterpret_cast<void*>(0x18)); // not readable
    CHECK(tryImportBoost() == Boost::unavailable && !lock);
    link(f_root, kRootScheduler, f_scheduler);
    CHECK(f_drains == 1 && !f_unlockedDrains);

    // Timing policy around it, with the wait accounting.
    const uint64_t t = now();
    recordSpin(audioSite(), 77, t);
    boost(t + kBoostAfterNs);                     // switched off
    CHECK(f_drains == 1);
    s_boost = true;
    boost(t + kBoostAfterNs / 2);                 // too early
    CHECK(f_drains == 1);
    f_drainNs = 5 * kMs;
    boost(t + kBoostAfterNs);
    CHECK(f_drains == 2 && s_totals.boosts == 1 && s_last >= t + 5 * kMs && !s_boosting);
    f_drainNs = 0;
    f_clock[kClockPlaying] = 1;
    boost(t + 10 * kMs);
    CHECK(s_totals.leftPlaying == 1 && s_boostNext == t + 10 * kMs + kBoostRetryNs);
    f_clock[kClockPlaying] = 0;
    boost(t + 11 * kMs);                          // backs off after playback
    CHECK(f_drains == 2);
    boost(t + 10 * kMs + kBoostRetryNs);
    CHECK(f_drains == 3);
    finishWait();
    s_boost = false;
    s_boostNext = 0;
}
// The audio callback and the boost compete for one lock from two threads.
static void testBoostRace() {
    static bool stop = false;
    static uint64_t callbacks = 0;
    static int owner = 0, overlaps = 0;
    pthread_t thread;
    CHECK(!pthread_create(&thread, nullptr, [](void*) -> void* {
        while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
            if (__atomic_exchange_n(f_engine + kEngineLock, 1, __ATOMIC_ACQ_REL)) continue;
            if (__atomic_add_fetch(&owner, 1, __ATOMIC_ACQ_REL) != 1) ++overlaps;
            __atomic_sub_fetch(&owner, 1, __ATOMIC_ACQ_REL);
            ++callbacks;
            __atomic_store_n(f_engine + kEngineLock, 0, __ATOMIC_RELEASE);
        }
        return nullptr;
    }, nullptr));
    const int before = f_drains;
    int drained = 0;
    for (const uint64_t end = now() + 300 * kMs; now() < end;) drained += tryImportBoost() == Boost::drained;
    __atomic_store_n(&stop, true, __ATOMIC_RELEASE);
    pthread_join(thread, nullptr);
    CHECK(drained > 0 && callbacks > 0 && !overlaps && f_drains - before == drained);
    CHECK(!f_engine[kEngineLock]);
}
static void testQuit() {                          // quitting right after a load
    snprintf(s_reportPath, sizeof(s_reportPath), "/tmp/pdc_loading_quit_%d.txt", getpid());
    s_queue = dispatch_queue_create("quit", nullptr);
    CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), &s_queue,
        applicationWillTerminate, CFSTR("NSApplicationWillTerminateNotification"),
        nullptr, CFNotificationSuspensionBehaviorDeliverImmediately);
    s_load.active = true;
    snapshot(s_load.before);
    s_load.begin = now(); s_load.lastActive = s_load.begin + 900 * kMs;
    const uint64_t t = now();
    recordSpin(audioSite(), 99, t); recordSpin(audioSite(), 99, t + 30 * kMs);
    for (int i = 0; i < 2; ++i)                   // the second one adds nothing
        CFNotificationCenterPostNotification(CFNotificationCenterGetLocalCenter(),
            CFSTR("NSApplicationWillTerminateNotification"), nullptr, nullptr, true);
    FILE* file = fopen(s_reportPath, "r");
    CHECK(file);
    char text[4096]{};
    fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    unlink(s_reportPath);
    const char* first = strstr(text, "Loading: 0.90 s");
    CHECK(first && !strstr(first + 1, "Loading:"));
}
// Only an empty function of Live with an empty context is replaced.
static void testProbe() {
    static const uint32_t code[] = {0xd65f03c0, 0xd503201f}; // ret; nop
    static void* slot[2]{};
    f_live.giveTimeSlot = reinterpret_cast<uintptr_t>(slot);
    f_live.textStart = reinterpret_cast<uintptr_t>(code);
    f_live.textSize = sizeof(code);
    CHECK(!installProbe());                       // nothing registered yet
    slot[0] = const_cast<uint32_t*>(code + 1);
    CHECK(!installProbe());                       // Live's own, not empty
    slot[0] = reinterpret_cast<void*>(&testProbe);
    CHECK(!installProbe());                       // not in Live
    slot[0] = const_cast<uint32_t*>(code); slot[1] = slot;
    CHECK(!installProbe());                       // has a context
    slot[1] = nullptr;
    CHECK(installProbe() && slot[0] == reinterpret_cast<void*>(&probe));
    CHECK(!installProbe());                       // already there
    LiveLayout missing;
    CHECK(!startImportBoost(missing, "/tmp", true, false));
}
int main() {
    s_live = &f_live;
    mach_timebase_info(&s_timebase);
    testWaits();
    testReport();
    testBoost();
    testBoostRace();
    testQuit();
    testProbe();
    puts("fast project loading: PASS");
}
