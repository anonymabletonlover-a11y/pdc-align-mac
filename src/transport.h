// Sample-accurate delayed transport for the macOS Live transport lists.
// This file is portable and is exercised by tests/test_transport.cpp.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <algorithm>

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

struct Vst3Time {
    u32 state, pad0;
    double rate;
    i64 samples, system, continuous;
    double ppq, bar, loopStart, loopEnd, tempo;
    i32 num, den;
    u8 rest[0x18];

    enum { kPlaying = 1 << 1, kIgnore = 0 };
    u32 flags() const { return state; }
    bool playing() const { return state & kPlaying; }
    void stop() { state &= ~(u32)kPlaying; }
    void addSamples(i64 count) { samples += count; }
    bool sameSamples(const Vst3Time& other) const {
        const i64 difference = samples - other.samples;
        return difference >= -1 && difference <= 1;
    }
};

struct Vst2Time {
    double samples, rate, nanos, ppq, tempo, bar, loopStart, loopEnd;
    i32 num, den, smpteOffset, smpteRate, nextClock;
    u32 state;

    enum { kPlaying = 1 << 1, kIgnore = 1 };
    u32 flags() const { return state; }
    bool playing() const { return state & kPlaying; }
    void stop() { state &= ~(u32)kPlaying; }
    void addSamples(i64 count) { samples += static_cast<double>(count); }
    bool sameSamples(const Vst2Time& other) const {
        return std::abs(samples - other.samples) <= 1.0;
    }
};

static_assert(sizeof(Vst3Time) == 0x70, "VST3 transport layout");
static_assert(sizeof(Vst2Time) == 0x58, "VST2 transport layout");

// This ARM64 Live build has an additional leading word before each transport
// record. The block-processing routines only consume info and time. The hook
// preserves the leading word already present in Live's destination array.
template<class T>
struct MacSlice {
    i64 leading;
    T info;
    i64 time;
};

static_assert(sizeof(MacSlice<Vst3Time>) == 0x80, "VST3 slice layout");
static_assert(sizeof(MacSlice<Vst2Time>) == 0x68, "VST2 slice layout");
static_assert(offsetof(MacSlice<Vst3Time>, info) == 0x08, "VST3 info offset");
static_assert(offsetof(MacSlice<Vst3Time>, time) == 0x78, "VST3 time offset");
static_assert(offsetof(MacSlice<Vst2Time>, info) == 0x08, "VST2 info offset");
static_assert(offsetof(MacSlice<Vst2Time>, time) == 0x60, "VST2 time offset");

template<class T>
static inline void advanceTransport(T& record, i64 samples) {
    if (!samples || !record.playing() || !(record.rate > 0))
        return;
    record.ppq = std::fma(static_cast<double>(samples),
                          record.tempo / (60.0 * record.rate), record.ppq);
    record.addSamples(samples);
    if (record.num > 0 && record.den > 0) {
        const double barLength = 4.0 * record.num / record.den;
        const double bars = std::floor((record.ppq - record.bar) / barLength + 1e-9);
        record.bar += bars * barLength;
        if (record.ppq < record.bar)
            record.ppq = record.bar;
    }
}

template<class T>
struct DelayLine {
    enum { kKeep = 1024, kMax = 128 };

    MacSlice<T> changes[kKeep]{};
    u32 count = 0;
    i64 lastTime = 0;
    bool started = false;

    void clear() {
        count = 0;
        started = false;
        lastTime = 0;
    }

    const MacSlice<T>& back(u32 age) const {
        return changes[(count - 1 - age) & (kKeep - 1)];
    }

    u32 stored() const { return count < kKeep ? count : static_cast<u32>(kKeep); }

    static bool follows(const MacSlice<T>& earlier, const MacSlice<T>& later) {
        const u32 mask = ~(u32)T::kIgnore;
        const T& before = earlier.info;
        const T& after = later.info;
        if ((before.flags() & mask) != (after.flags() & mask) || (after.flags() & T::kIgnore))
            return false;
        if (before.tempo != after.tempo || before.rate != after.rate ||
            before.num != after.num || before.den != after.den ||
            before.loopStart != after.loopStart || before.loopEnd != after.loopEnd)
            return false;
        T moved = before;
        advanceTransport(moved, later.time - earlier.time);
        return std::abs(moved.ppq - after.ppq) < 1e-9 &&
               std::abs(moved.bar - after.bar) < 1e-9 && moved.sameSamples(after);
    }

    void record(const MacSlice<T>* slices, int number) {
        for (int i = 0; i < number; ++i) {
            if (started && slices[i].time < lastTime)
                clear();
            if (!started || !follows(back(0), slices[i]))
                changes[count++ & (kKeep - 1)] = slices[i];
            started = true;
            lastTime = slices[i].time;
        }
    }

    int read(MacSlice<T>* out, i64 start, i32 length, i32 latency) const {
        const u32 have = stored();
        if (!have || length <= 0 || latency < 0)
            return 0;

        const i64 from = start - static_cast<i64>(latency);
        u32 age = 0;
        while (age < have && back(age).time > from)
            ++age;

        int number = 0;
        if (age < have) {
            out[0] = back(age);
            advanceTransport(out[0].info, from - back(age).time);
        } else {
            out[0] = back(have - 1);
            advanceTransport(out[0].info, from - back(have - 1).time);
            if (out[0].info.ppq < 0) {
                out[0].info.ppq = out[0].info.bar = 0;
                out[0].info.samples = 0;
                out[0].info.stop();
            }
        }

        if (T::kIgnore && back(std::min(age, have - 1)).time != from)
            out[0].info.state &= ~(u32)T::kIgnore;
        out[number++].time = start;

        // When "from" predates the oldest remembered change, that oldest entry
        // is the extrapolated baseline, not an event to replay a second time.
        if (age == have)
            --age;
        while (age-- > 0) {
            const MacSlice<T>& change = back(age);
            const i64 arrives = change.time + latency;
            if (arrives >= start + length)
                break;
            if (arrives <= out[number - 1].time) {
                const i64 keep = out[number - 1].time;
                out[number - 1] = change;
                out[number - 1].time = keep;
                continue;
            }
            if (number == kMax) {
                out[number - 1] = change;
                out[number - 1].time = arrives;
                continue;
            }
            out[number] = change;
            out[number++].time = arrives;
        }
        return number;
    }
};
