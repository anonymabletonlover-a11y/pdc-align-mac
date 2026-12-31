#include "../src/transport.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

static int failures = 0;

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        ++failures; \
    } \
} while (0)

static bool near(double a, double b, double epsilon = 1e-9) {
    return std::abs(a - b) <= epsilon;
}

template<class T>
T playing(double ppq, i64 samples, double tempo = 120.0) {
    T value{};
    value.state = T::kPlaying;
    value.rate = 48000.0;
    value.samples = static_cast<decltype(value.samples)>(samples);
    value.ppq = ppq;
    value.bar = 0.0;
    value.loopStart = 4.0;
    value.loopEnd = 8.0;
    value.tempo = tempo;
    value.num = 4;
    value.den = 4;
    return value;
}

template<class T>
MacSlice<T> slice(const T& info, i64 time, i64 leading = 0) {
    MacSlice<T> value{};
    value.leading = leading;
    value.info = info;
    value.time = time;
    return value;
}

template<class T>
void steadyPosition() {
    DelayLine<T> line;
    MacSlice<T> input[2]{};
    for (int block = 0; block < 8; ++block) {
        const i64 start = block * 256;
        input[0] = slice(playing<T>(start / 24000.0, start), start, 0x1234 + block);
        line.record(input, 1);
        if (block >= 2) {
            MacSlice<T> output[128]{};
            const int count = line.read(output, start, 256, 512);
            CHECK(count == 1);
            CHECK(output[0].time == start);
            CHECK(near(output[0].info.ppq, (start - 512) / 24000.0));
            CHECK(output[0].info.samples == static_cast<decltype(output[0].info.samples)>(start - 512));
            CHECK(output[0].info.playing());
        }
    }
}

void delayedStartVst3() {
    DelayLine<Vst3Time> line;
    MacSlice<Vst3Time> output[128]{};
    Vst3Time stopped{};
    stopped.rate = 48000;
    stopped.tempo = 120;
    stopped.num = stopped.den = 4;

    MacSlice<Vst3Time> initial = slice(stopped, 0);
    line.record(&initial, 1);
    for (int block = 0; block < 4; ++block) {
        MacSlice<Vst3Time> current = slice(stopped, block * 256);
        line.record(&current, 1);
    }
    MacSlice<Vst3Time> started = slice(playing<Vst3Time>(8.0, 1024), 1024);
    line.record(&started, 1);

    // A 384-sample upstream delay must also delay the start event.
    int count = line.read(output, 1024, 256, 384);
    CHECK(count == 1);
    CHECK(!output[0].info.playing());

    count = line.read(output, 1280, 256, 384);
    CHECK(count == 2);
    CHECK(output[0].time == 1280);
    CHECK(output[1].time == 1408);
    CHECK(output[1].info.playing());
    CHECK(near(output[1].info.ppq, 8.0));

    // At an exact block boundary the event is the block's initial transport.
    count = line.read(output, 1024, 256, 512);
    CHECK(count == 1);
    CHECK(!output[0].info.playing());
    count = line.read(output, 1536, 256, 512);
    CHECK(count == 1);
    CHECK(output[0].time == 1536);
    CHECK(output[0].info.playing());
}

void delayedLoopAndTempoVst2() {
    DelayLine<Vst2Time> line;
    MacSlice<Vst2Time> output[128]{};
    Vst2Time base = playing<Vst2Time>(4.0, 2048);
    MacSlice<Vst2Time> current = slice(base, 2048);
    line.record(&current, 1);

    Vst2Time jumped = base;
    jumped.ppq = 0.0;
    jumped.samples = 2304;
    jumped.state |= Vst2Time::kIgnore;
    MacSlice<Vst2Time> loop = slice(jumped, 2304);
    line.record(&loop, 1);

    int count = line.read(output, 2304, 256, 192);
    CHECK(count == 2);
    CHECK(output[0].time == 2304);
    CHECK(output[1].time == 2496);
    CHECK(near(output[1].info.ppq, 0.0));
    CHECK(output[1].info.state & Vst2Time::kIgnore);

    Vst2Time faster = jumped;
    faster.tempo = 180.0;
    faster.ppq = 256.0 / 16000.0;
    faster.samples = 2560;
    faster.state = Vst2Time::kPlaying;
    MacSlice<Vst2Time> tempo = slice(faster, 2560);
    line.record(&tempo, 1);
    count = line.read(output, 2560, 256, 192);
    CHECK(count == 2);
    CHECK(output[1].time == 2752);
    CHECK(near(output[1].info.tempo, 180.0));
}

void engineRestartClearsHistory() {
    DelayLine<Vst3Time> line;
    MacSlice<Vst3Time> value = slice(playing<Vst3Time>(10.0, 5000), 5000);
    line.record(&value, 1);
    value = slice(playing<Vst3Time>(0.0, 0), 0);
    line.record(&value, 1);
    CHECK(line.stored() == 1);
    MacSlice<Vst3Time> output[128]{};
    CHECK(line.read(output, 0, 256, 128) == 1);
    CHECK(near(output[0].info.ppq, 0.0));
}

void negativePrerollIsStopped() {
    DelayLine<Vst3Time> line;
    MacSlice<Vst3Time> value = slice(playing<Vst3Time>(0.0, 0), 0);
    line.record(&value, 1);
    MacSlice<Vst3Time> output[128]{};
    CHECK(line.read(output, 0, 256, 512) == 1);
    CHECK(!output[0].info.playing());
    CHECK(output[0].info.samples == 0);
    CHECK(near(output[0].info.ppq, 0.0));
}

int main() {
    steadyPosition<Vst3Time>();
    steadyPosition<Vst2Time>();
    delayedStartVst3();
    delayedLoopAndTempoVst2();
    engineRestartClearsHistory();
    negativePrerollIsStopped();
    if (failures) {
        std::fprintf(stderr, "%d transport checks failed\n", failures);
        return EXIT_FAILURE;
    }
    std::puts("All transport checks passed (VST3 + VST2).");
    return EXIT_SUCCESS;
}
