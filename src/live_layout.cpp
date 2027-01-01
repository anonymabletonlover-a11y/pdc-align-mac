#include "live_layout.h"

// Foundation must be linked too: dyld then initializes it before this library,
// and Core Foundation needs it to read the bundle this early.
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

const char* const kDeviceLabels[kDeviceKinds] = {
    "Auto Pan-Tremolo", "Auto Filter", "Phaser-Flanger", "Echo",
    "Delay", "Roar", "Shifter", "Auto Shift"};
const char* const kOldDeviceLabels[kKitClassCount] = {
    "", "Auto Pan (older)", "", "", "Phaser (older)",
    "Auto Filter (older)", "Flanger (older)", "Frequency Shifter (older)"};

namespace {

using u32 = uint32_t;
using u64 = uint64_t;

LiveLayout* L = nullptr;
LayoutLog say = nullptr;
const mach_header_64* s_header = nullptr;
const u32* s_text = nullptr;       // running code
uintptr_t s_textStart = 0;         // static address
size_t s_words = 0;
uintptr_t* s_starts = nullptr;     // function starts, static, ascending
size_t s_count = 0;

bool inText(uintptr_t address) {
    return !(address & 3) && address >= s_textStart && address < s_textStart + s_words * 4;
}

const segment_command_64* segment(const char* name) {
    const auto* command = reinterpret_cast<const load_command*>(s_header + 1);
    for (u32 i = 0; i < s_header->ncmds; ++i) {
        const auto* found = reinterpret_cast<const segment_command_64*>(command);
        if (command->cmd == LC_SEGMENT_64 && !strncmp(found->segname, name, 16)) return found;
        command = reinterpret_cast<const load_command*>(
            reinterpret_cast<const char*>(command) + command->cmdsize);
    }
    return nullptr;
}

bool readFunctionStarts() {
    const linkedit_data_command* starts = nullptr;
    const auto* command = reinterpret_cast<const load_command*>(s_header + 1);
    for (u32 i = 0; i < s_header->ncmds; ++i) {
        if (command->cmd == LC_FUNCTION_STARTS)
            starts = reinterpret_cast<const linkedit_data_command*>(command);
        command = reinterpret_cast<const load_command*>(
            reinterpret_cast<const char*>(command) + command->cmdsize);
    }
    const auto* linkedit = segment("__LINKEDIT");
    const auto* text = segment("__TEXT");
    if (!starts || !linkedit || !text || starts->dataoff < linkedit->fileoff ||
        starts->dataoff + static_cast<u64>(starts->datasize) > linkedit->fileoff + linkedit->filesize)
        return false;
    const auto* p = reinterpret_cast<const unsigned char*>(
        linkedit->vmaddr + L->slide + starts->dataoff - linkedit->fileoff);
    const unsigned char* end = p + starts->datasize;
    s_starts = static_cast<uintptr_t*>(std::malloc((starts->datasize + 1) * sizeof(uintptr_t)));
    if (!s_starts) return false;
    uintptr_t address = text->vmaddr;
    while (p < end) {
        u64 delta = 0;
        for (int shift = 0; p < end && shift < 64; shift += 7) {
            const unsigned char byte = *p++;
            delta |= static_cast<u64>(byte & 127) << shift;
            if (byte < 128) break;
        }
        if (!delta) break;
        address += delta;
        if (inText(address)) s_starts[s_count++] = address;
    }
    s_starts[s_count] = s_textStart + s_words * 4;
    return s_count > 0;
}

// One function: its code and length in words.
struct Code {
    uintptr_t address = 0;
    const u32* word = nullptr;
    int count = 0;
    u32 at(int i) const { return i >= 0 && i < count ? word[i] : 0; }
    explicit operator bool() const { return word; }
};

Code codeAt(size_t index) {
    const uintptr_t address = s_starts[index];
    return {address, s_text + (address - s_textStart) / 4,
            static_cast<int>((s_starts[index + 1] - address) / 4)};
}

// Only for an address where a function really begins.
Code function(uintptr_t address) {
    size_t low = 0, high = s_count;
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (s_starts[middle] < address) low = middle + 1; else high = middle;
    }
    return low < s_count && s_starts[low] == address ? codeAt(low) : Code{};
}

// ---- ARM64 instructions -------------------------------------------------

constexpr u32 rd(u32 w) { return w & 31; }
constexpr u32 rn(u32 w) { return w >> 5 & 31; }
constexpr u32 imm12(u32 w) { return w >> 10 & 0xfff; }
constexpr bool ldrX(u32 w) { return (w & 0xffc00000) == 0xf9400000; }
constexpr bool strX(u32 w) { return (w & 0xffc00000) == 0xf9000000; }
constexpr bool ldrW(u32 w) { return (w & 0xffc00000) == 0xb9400000; }
constexpr bool ldrSW(u32 w) { return (w & 0xffc00000) == 0xb9800000; }
constexpr bool ldrB(u32 w) { return (w & 0xffc00000) == 0x39400000; }
constexpr bool ldrD(u32 w) { return (w & 0xffc00000) == 0xfd400000; }
constexpr bool strD(u32 w) { return (w & 0xffc00000) == 0xfd000000; }
constexpr bool stpD(u32 w) { return (w & 0xffc00000) == 0x6d000000; }
constexpr bool addX(u32 w) { return (w & 0xffc00000) == 0x91000000; }
constexpr bool addX12(u32 w) { return (w & 0xffc00000) == 0x91400000; }
constexpr bool movW(u32 w) { return (w & 0xffe00000) == 0x52800000; }
constexpr bool isBl(u32 w) { return w >> 26 == 0x25; }
constexpr bool isB(u32 w) { return w >> 26 == 5; }
constexpr u32 kRet = 0xd65f03c0;
constexpr u32 offsetX(u32 w) { return imm12(w) * 8; }
constexpr u32 offsetW(u32 w) { return imm12(w) * 4; }
constexpr u32 moved(u32 w) { return w >> 5 & 0xffff; }

uintptr_t branchTarget(const Code& code, int i) {
    int64_t offset = code.at(i) & 0x3ffffff;
    if (offset & 0x2000000) offset -= 0x4000000;
    return code.address + static_cast<uintptr_t>(4 * i + offset * 4);
}
uintptr_t callAt(const Code& code, int i) {
    return isBl(code.at(i)) ? branchTarget(code, i) : 0;
}
// The page address of an ADRP.
uintptr_t pageAt(const Code& code, int i) {
    const u32 w = code.at(i);
    int64_t pages = (w >> 29 & 3) | (w >> 5 & 0x7ffff) << 2;
    if (pages & 0x100000) pages -= 0x200000;
    return ((code.address + 4 * i) & ~0xfffull) + pages * 4096;
}
constexpr bool isAdrp(u32 w) { return (w & 0x9f000000) == 0x90000000; }

// A hash of a function without anything that depends on where it was linked:
// call targets and page addresses. "Any fields" also ignores object offsets and
// small constants, which are then read from the instructions and checked.
u64 fingerprint(const Code& code, bool anyFields) {
    u64 hash = 0xcbf29ce484222325ull;
    u32 page = 0; // registers that hold a linked address
    for (int i = 0; i < code.count; ++i) {
        const u32 w = code.word[i];
        u32 kept = w;
        const bool load = (w & 0x3b000000) == 0x39000000;
        const bool add = (w & 0x7f800000) == 0x11000000;
        if ((w & 0x7c000000) == 0x14000000) {
            const uintptr_t target = branchTarget(code, i);
            const bool inside = target >= code.address &&
                                target < code.address + 4 * static_cast<uintptr_t>(code.count);
            if (w >> 31 || !inside) kept = w & 0xfc000000;
            if (w >> 31) page &= ~0x3ffffu;
        } else if ((w & 0x1f000000) == 0x10000000) {
            page |= 1u << rd(w);
            kept = w & 0x9f00001f;
        } else if ((load || add) && page >> rn(w) & 1) {
            kept = w & ~0x3ffc00u;
            if (!load || w & 0xc00000) page &= ~(1u << rd(w));
        } else if (load) {
            if (w & 0xc00000 && !(w & 0x04000000)) page &= ~(1u << rd(w));
        } else {
            const u32 kind = w & 0x1f000000;
            if (kind == 0x0a000000 || kind == 0x0b000000 || kind == 0x11000000 ||
                kind == 0x12000000 || kind == 0x13000000 || kind == 0x1a000000 || kind == 0x1b000000)
                page &= ~(1u << rd(w));
        }
        if (anyFields) {
            if (load || add) kept &= ~0x3ffc00u;
            else if ((w & 0x3a000000) == 0x28000000) kept &= ~0x3f8000u;
            else if ((w & 0x3b200000) == 0x38000000) kept &= ~0x1ff000u;
            else if ((w & 0x7f800000) == 0x52800000 || (w & 0x7f800000) == 0x72800000) kept &= ~0x1fffe0u;
        }
        hash = (hash ^ kept) * 0x100000001b3ull;
    }
    return hash;
}

struct Shape { int count; bool anyFields; u64 hash; };
constexpr Shape kUnitConnectShape    = {78, true, 0xb9d022180803757aull};
constexpr Shape kUnitDisconnectShape = {37, true, 0xc69c385f6c9ba1d9ull};
constexpr Shape kUnitLatencyShape    = {11, false, 0x9567bd2bdb4c15d6ull};
constexpr Shape kKitConnectShape     = {97, false, 0x55bf5063491cd634ull};
constexpr Shape kKitDisconnectShape  = {96, false, 0xe177c7f00af38624ull};
constexpr Shape kGiveTimeShape       = {8, false, 0xd8e338a9321b79ebull};
constexpr Shape kBeatFireShape       = {12, false, 0x3a3fed9d70095d0aull};
constexpr Shape kTickFireShape       = {12, false, 0x56b3228973ac6d0aull};
// Found by searching all of Live's functions; the rest is checked in place.
enum { kBlockLengthS, kModuleListS, kDispatcherS, kIsContextS, kTryDrainS, kAudioWaitS, kSearched };
constexpr Shape kSearch[kSearched] = {
    {10, false, 0xc996e600663ff79dull}, {50, false, 0xeb9f80a91a540d35ull},
    {126, true, 0xd14f097ce9124775ull}, {12, false, 0xf27387442bb447d0ull},
    {39, false, 0xfa9ac9265617a849ull}, {101, false, 0xaf161a2b63234ddeull}};

bool has(const Code& code, const Shape& shape) {
    return code && code.count == shape.count && fingerprint(code, shape.anyFields) == shape.hash;
}

// ---- Classes, by the name in their run-time type information --------------

struct Range { const char* begin; const char* end; };
Range sectionRange(const char* segmentName, const char* name) {
    unsigned long size = 0;
    const auto* data = reinterpret_cast<const char*>(getsectiondata(s_header, segmentName, name, &size));
    return {data, data ? data + size : nullptr};
}

constexpr int kMaxClasses = 48;
struct Class {
    char name[128];
    uintptr_t text[4], info, vtable; // running addresses
    int texts, infos, vtables;
};
Class s_class[kMaxClasses]{};
int s_classes = 0;

int wantClass(const char* format, const char* part = "") {
    Class& item = s_class[s_classes];
    std::snprintf(item.name, sizeof(item.name), format, part);
    return s_classes++;
}

void findClasses() {
    for (const char* name : {"__const", "__cstring"}) {
        const Range range = sectionRange("__TEXT", name);
        for (int i = 0; i < s_classes; ++i) {
            const size_t length = std::strlen(s_class[i].name) + 1;
            for (const char* p = range.begin; p && p < range.end;) {
                p = static_cast<const char*>(memmem(p, static_cast<size_t>(range.end - p),
                                                    s_class[i].name, length));
                if (!p) break;
                // May be the end of a longer name; type information decides.
                if (s_class[i].texts < 4) s_class[i].text[s_class[i].texts] = reinterpret_cast<uintptr_t>(p);
                ++s_class[i].texts;
                p += length;
            }
        }
    }
    const Range ranges[] = {sectionRange("__DATA_CONST", "__const"), sectionRange("__DATA", "__const")};
    uintptr_t low = ~0ull, high = 0;
    for (int i = 0; i < s_classes; ++i)
        for (const uintptr_t text : s_class[i].text)
            if (text) {
                if (text < low) low = text;
                if (text > high) high = text;
            }
    // Type information: {vtable, name, ...}. The top bit of the name is a flag.
    for (const Range& range : ranges)
        for (auto* p = reinterpret_cast<const uintptr_t*>(range.begin);
             p && p + 1 < reinterpret_cast<const uintptr_t*>(range.end); ++p) {
            const uintptr_t value = p[1] & ~(1ull << 63);
            if (value < low || value > high) continue;
            for (int i = 0; i < s_classes; ++i)
                for (const uintptr_t text : s_class[i].text)
                    if (value == text) {
                        s_class[i].info = reinterpret_cast<uintptr_t>(p);
                        ++s_class[i].infos;
                    }
        }
    // Primary vtable: {0, type information, functions...}.
    for (const Range& range : ranges)
        for (auto* p = reinterpret_cast<const uintptr_t*>(range.begin);
             p && p + 2 < reinterpret_cast<const uintptr_t*>(range.end); ++p) {
            if (p[0] || !p[1]) continue;
            for (int i = 0; i < s_classes; ++i)
                if (p[1] == s_class[i].info) {
                    s_class[i].vtable = reinterpret_cast<uintptr_t>(p + 2);
                    ++s_class[i].vtables;
                }
        }
}

uintptr_t vtable(int index) { // static address, or 0
    const Class& item = s_class[index];
    if (item.texts <= 4 && item.infos == 1 && item.vtables == 1)
        return item.vtable - static_cast<uintptr_t>(L->slide);
    say("class %s: %d names, %d types, %d tables", item.name, item.texts, item.infos, item.vtables);
    return 0;
}

uintptr_t entry(uintptr_t table, int slot) { // static address of the function
    if (!table) return 0;
    const uintptr_t value = *reinterpret_cast<const uintptr_t*>(table + L->slide + 8 * slot) -
                            static_cast<uintptr_t>(L->slide);
    return inText(value) ? value : 0;
}

bool missing(const char* what) {
    say("not recognized in this Live: %s", what);
    return false;
}

// ---- Plug-ins ---------------------------------------------------------------

bool findUnits(int unitClass, int vst3Info, int vst2Info) {
    L->unitVtable = vtable(unitClass);
    L->vst3InfoVtable = vtable(vst3Info);
    L->vst2InfoVtable = vtable(vst2Info);
    if (!L->unitVtable || !L->vst3InfoVtable || !L->vst2InfoVtable) return missing("plug-in classes");
    const Code connect = function(L->unitConnect = entry(L->unitVtable, kConnectSlot));
    const Code disconnect = function(L->unitDisconnect = entry(L->unitVtable, kDisconnectSlot));
    const Code latency = function(L->unitLatency = entry(L->unitVtable, kLatencySlot));
    if (!has(connect, kUnitConnectShape) || !has(disconnect, kUnitDisconnectShape) ||
        !has(latency, kUnitLatencyShape))
        return missing("plug-in unit functions");
    // str device,[unit,#D] ... ldr x8,[unit,#D]; ldr x8,[x8,#M]
    const u32 keep = connect.at(7), device = connect.at(10), model = connect.at(11);
    if (!strX(keep) || !ldrX(device) || !ldrX(model) || offsetX(keep) != offsetX(device) ||
        offsetX(connect.at(16)) != offsetX(device) || offsetX(connect.at(17)) != offsetX(model) ||
        offsetX(disconnect.at(13)) != offsetX(device) || offsetX(disconnect.at(14)) != offsetX(model))
        return missing("plug-in unit fields");
    L->unitToDevice = offsetX(device);
    L->deviceToModel = offsetX(model);
    return true;
}

constexpr u32 kVst3TimeSize = 0x70, kVst2TimeSize = 0x58, kVst2Slice = 0x68;
constexpr u32 kListLength = 128;

bool findVst3(int wrapper) {
    if (!(L->vst3Vtable = vtable(wrapper))) return missing("VST3 class");
    const Code code = function(L->vst3Process = entry(L->vst3Vtable, kProcessSlot));
    if (!code || !L->blockLength) return missing("VST3 process");
    // bl blockLength; ldrb w8,[plugin,#used]; cmp w8,#1
    int found = 0;
    u32 plugin = 0, used = 0;
    for (int i = 0; i + 2 < code.count; ++i) {
        const u32 w = code.at(i + 1);
        if (callAt(code, i) != L->blockLength || !ldrB(w) || (code.at(i + 2) & 0xfffffc1f) != 0x7100041f)
            continue;
        if (found++ && (rn(w) != plugin || imm12(w) != used)) return missing("VST3 list state");
        plugin = rn(w);
        used = imm12(w);
    }
    if (!found || used < 0x0a) return missing("VST3 list state");
    const u32 provider = used - 0x0a;
    if (provider & 7) return missing("VST3 list state");
    // The current record, and right behind it the list: 128 slices of 0x80 bytes.
    u32 current = 0, list = 0;
    int pairs = 0;
    bool index = false, count = false;
    for (int i = 0; i < code.count; ++i) {
        const u32 a = code.at(i);
        if (ldrX(a) && rn(a) == plugin && offsetX(a) == provider + 0x10) index = true;
        if (!addX(a) || rn(a) != plugin || imm12(a) <= provider) continue;
        for (int j = 0; j < code.count; ++j) {
            const u32 b = code.at(j);
            if (!addX(b) || rn(b) != plugin || imm12(b) != imm12(a) + kVst3TimeSize) continue;
            current = imm12(a);
            list = imm12(b);
            ++pairs;
        }
    }
    for (int i = 0; i < code.count; ++i) { // count: right behind the list
        const u32 a = code.at(i);
        if (!addX12(a) || rn(a) != plugin || imm12(a) != 4) continue;
        for (int j = i + 1; j < code.count; ++j)
            count |= ldrSW(code.at(j)) && rn(code.at(j)) == rd(a) && offsetW(code.at(j)) == list;
    }
    if (pairs != 1 || !index || !count) return missing("VST3 time list");
    // Live 13: ldr x8,[plugin,#A]; cbz; ldr d8,[x8]; mov x8,#0x7fefffffffffffff
    int limits = 0, positions = 0;
    for (int i = 0; i < code.count; ++i) {
        if ((code.at(i) & 0xffffffe0) != 0x92f00200) continue;
        ++limits;
        const u32 load = code.at(i - 3);
        if (i >= 3 && ldrX(load) && rn(load) == plugin && ldrD(code.at(i - 1)) &&
            rn(code.at(i - 1)) == rd(load) && !imm12(code.at(i - 1))) {
            L->vst3AraPosition = offsetX(load);
            ++positions;
        }
    }
    if (positions > 1 || (limits && !positions)) return missing("VST3 ARA position");
    L->vst3Provider = provider;
    L->providerCurrent = current - provider;
    return true;
}

bool findVst2(int wrapper) {
    if (!(L->vst2Vtable = vtable(wrapper))) return missing("VST2 class");
    const Code code = function(L->vst2Process = entry(L->vst2Vtable, kProcessSlot));
    if (!code || !L->blockLength) return missing("VST2 process");
    // provider = plugin->getProvider(): ldr x8,[x8,#slot]; mov x0,plugin; blr x8;
    // mov P,x0; mov x0,plugin; bl blockLength; ldrb w8,[P,#0xa]
    int found = 0;
    uintptr_t getter = 0;
    u32 provider = 0;
    for (int i = 0; i + 6 < code.count; ++i) {
        const u32 load = code.at(i), keep = code.at(i + 3), flag = code.at(i + 6);
        if (!ldrX(load) || code.at(i + 2) != (0xd63f0000u | rd(load) << 5) ||
            (keep & 0xffffffe0) != 0xaa0003e0 || callAt(code, i + 5) != L->blockLength ||
            !ldrB(flag) || rn(flag) != rd(keep) || imm12(flag) != 0x0a)
            continue;
        getter = entry(L->vst2Vtable, static_cast<int>(imm12(load)));
        provider = rd(keep);
        ++found;
    }
    const Code get = function(getter);
    if (found != 1 || get.count < 3 || !movW(get.at(0)) ||
        get.at(1) != (0x8b000000u | rd(get.at(0)) << 16) || get.at(2) != kRet)
        return missing("VST2 list");
    // Slices of 0x68 bytes, and their count right behind them.
    u32 count = 0, list = 0, stride = 0;
    bool index = false, same = true;
    for (int i = 0; i < code.count; ++i) {
        const u32 w = code.at(i);
        if (ldrX(w) && rn(w) == provider && offsetX(w) == 0x10) index = true;
        if (ldrSW(w) && rn(w) == provider) {
            same &= !count || count == offsetW(w);
            count = offsetW(w);
        }
        if (addX(w) && rn(w) == provider) {
            same &= !list || list == imm12(w);
            list = imm12(w);
        }
        if (movW(w) && moved(w) == kVst2Slice) ++stride;
    }
    if (!index || !same || !stride || !list || count != list + kListLength * kVst2Slice ||
        list != L->providerCurrent + kVst2TimeSize)
        return missing("VST2 time list");
    L->vst2Provider = moved(get.at(0));
    return true;
}

// ---- Clock --------------------------------------------------------------------

// Live's "current time information" accessor. It brings the clock that is
// embedded in the scheduler up to date, which names every field.
bool readClock(const Code& code) {
    constexpr struct { u32 value, mask; } kHead[] = {
        {0xf9400008, 0xffc003ff}, {0xb9400108, ~0u}, {0x34000068, ~0u}, // valid flag
        {0xf9400000, 0xffc003ff}, {kRet, ~0u},                          // time
        {0xaa0003ea, ~0u}, {0xaa0a03e9, ~0u}, {0xf9400148, 0xffc003ff},
        {0xb940010a, ~0u}, {0x7100055f, ~0u}, {0x54ffff20, ~0u},
        {0xf940012a, 0xffc003ff}, {0xb5ffff4a, ~0u}};                   // parent
    constexpr int head = sizeof(kHead) / sizeof(kHead[0]);
    if (code.count < 60 || code.count > 120) return false;
    for (int i = 0; i < head; ++i)
        if ((code.at(i) & kHead[i].mask) != kHead[i].value) return false;
    if (offsetX(code.at(0)) != offsetX(code.at(7))) return false;

    // From here x9 is the scheduler, until its clock pointer is loaded into x9.
    u32 sample = 0, time = 0, anchorTime = 0, anchorPosition = 0, beats = 0, free = 0;
    u32 playing = 0, position = 0, copy = 0, samples = 0, clockSample = 0;
    for (int i = head; i < code.count; ++i) {
        const u32 w = code.at(i);
        if (ldrX(w) && rd(w) == 9 && rn(w) == 9) {
            if (offsetX(w) == offsetX(code.at(3)) && ldrW(code.at(i + 1)) && rn(code.at(i + 1)) == 9)
                clockSample = offsetW(code.at(i + 1));
            break;
        }
        if (rn(w) != 9) continue;
        if (ldrW(w) && !sample && offsetW(w) > 0x20) sample = offsetW(w);
        else if (sample && !anchorTime && ldrX(w)) (time ? anchorTime : time) = offsetX(w);
        else if (ldrD(w) && !anchorPosition) anchorPosition = offsetX(w);
        else if (ldrD(w) && !beats) beats = offsetX(w);
        else if (ldrD(w) && !samples) samples = offsetX(w);
        else if (strD(w) && !free) free = offsetX(w);
        else if (ldrB(w) && !playing) playing = imm12(w);
        else if (strD(w) && !position) position = offsetX(w);
        else if (strD(w) && !copy) copy = offsetX(w);
        else if (stpD(w) && !copy) {
            copy = (w >> 15 & 0x7f) * 8;
            if (samples != copy + 8) return false;
        }
    }
    if (!clockSample || sample <= clockSample) return false;
    const u32 base = sample - clockSample; // the embedded clock
    for (u32 field : {time, anchorTime, anchorPosition, beats, free, playing, position, copy})
        if (field <= base || field - base > 0xf0) return false;
    if (samples && copy + 8 != samples) return false;
    // Order and spacing of the fields; both known layouts agree on these.
    if (position != playing + 8 || copy != position + 0x10 || time != free + 0x10 ||
        anchorTime != time + 0x10 || anchorPosition != anchorTime + 8 || playing != beats + 0x38)
        return false;
    L->schedulerValid = offsetX(code.at(0));
    L->schedulerTime = offsetX(code.at(3));
    L->schedulerParent = offsetX(code.at(11));
    L->clockBeatsPerSample = beats - base;
    L->clockPlaying = playing - base;
    L->clockPosition = position - base;
    L->clockPositionCopy = copy - base;
    L->clockPositionSamples = samples ? samples - base : 0;
    L->clockFreePosition = free - base;
    L->clockTime = time - base;
    L->clockAnchorTime = anchorTime - base;
    L->clockAnchorPosition = anchorPosition - base;
    L->clockSize = L->clockAnchorPosition + 8;
    return L->schedulerTime < 0x400 && L->schedulerValid < 0x400;
}

// scheduler -> engine domain -> state. Four accessors share one form:
// ldr x8,[x0,#parent]; cmp; csel root; ldr x0,[x8,#domain]; b getter
bool readDomain() {
    int found = 0, states = 0;
    uintptr_t low = ~0ull, high = 0;
    for (size_t i = 0; i < s_count; ++i) {
        const Code code = codeAt(i);
        if (code.count != 5 || code.at(1) != 0xf100011f || code.at(2) != 0x9a880008 ||
            (code.at(0) & 0xffc003ff) != 0xf9400008 || offsetX(code.at(0)) != L->schedulerParent ||
            (code.at(3) & 0xffc003ff) != 0xf9400100 || !isB(code.at(4)))
            continue;
        if (found++ && offsetX(code.at(3)) != L->schedulerDomain) return false;
        L->schedulerDomain = offsetX(code.at(3));
        const uintptr_t target = branchTarget(code, 4);
        if (target < low) low = target;
        if (target > high) high = target;
        // ldr w8,[x0,#state]; cbz w8
        const Code get = function(target);
        if (get && (get.at(0) & 0xffc003ff) == 0xb9400008 && (get.at(1) & 0xff00001f) == 0x34000008) {
            if (states++ && offsetW(get.at(0)) != L->domainState) return false;
            L->domainState = offsetW(get.at(0));
        }
    }
    if (found < 2 || states < 2 || high - low > 0x400) return false;
    // "state == 3" is the per-sample callback; its test is among the getters.
    int tests = 0;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_starts[i] < low || s_starts[i] > high) continue;
        const Code get = codeAt(i);
        tests += get.count == 4 && get.at(0) == (0xb9400008 | static_cast<u32>(L->domainState / 4) << 10) &&
                 get.at(1) == 0x71000d1f && get.at(2) == 0x1a9f17e0 && get.at(3) == kRet;
    }
    return tests == 1;
}

bool findClock() {
    int found = 0;
    LiveLayout chosen = *L;
    for (size_t i = 0; i < s_count; ++i) {
        const Code code = codeAt(i);
        if (code.count < 60 || code.count > 120 || code.at(1) != 0xb9400108 || code.at(2) != 0x34000068)
            continue;
        if (readClock(code)) {
            L->clockRead = code.address;
            chosen = *L;
            ++found;
        }
    }
    *L = chosen;
    if (found != 1) return missing("transport clock");
    return readDomain() || missing("engine domain");
}

// ---- Built-in devices -----------------------------------------------------------

// Two spellings where Live 12 and 13 name the class differently.
constexpr const char* kDeviceNames[kDeviceKinds][2] = {
    {"9auto_pan214AutoPan2Device", nullptr}, {"12auto_filter217AutoFilter2Device", nullptr},
    {"6phaser12PhaserDevice", nullptr}, {"4echo4Echo", "4echo10EchoDevice"},
    {"5delay11DelayDevice", nullptr}, {"4roar10RoarDevice", nullptr},
    {"7shifter13ShifterDevice", nullptr}, {"10auto_shift15AutoShiftDevice", nullptr}};

// Live never creates the processor template itself, only this class derived from
// it. An object's vtable is the one of the derived class.
constexpr const char* kProcessorNames[kDeviceKinds] = {
    "18OAutoPan2Processor", "21OAutoFilter2Processor", "19OPhaserNewProcessor", "14OEchoProcessor",
    "15ODelayProcessor", "14ORoarProcessor", "17OShifterProcessor", "19OAutoShiftProcessor"};

// Single inheritance type information: {vtable, name, base type}.
bool derives(int derived, int base) {
    const uintptr_t info = s_class[derived].info;
    return info && s_class[base].info && reinterpret_cast<const uintptr_t*>(info)[2] == s_class[base].info;
}

struct Binding { uintptr_t* function; uintptr_t* got; int found; };
constexpr int kDeviceFunctions = 7;

bool symbol(uintptr_t& place, const char* format, const char* part) {
    char name[320];
    std::snprintf(name, sizeof(name), format, part);
    const auto value = reinterpret_cast<uintptr_t>(dlsym(RTLD_MAIN_ONLY, name)) -
                       static_cast<uintptr_t>(L->slide);
    if (!inText(value)) return false;
    place = value;
    return true;
}

void findDevices(const int (&classes)[kDeviceKinds][2], const int (&processors)[kDeviceKinds]) {
    Binding wanted[kDeviceKinds * kDeviceFunctions]{};
    for (int kind = 0; kind < kDeviceKinds; ++kind) {
        LiveLayout::Device& device = L->device[kind];
        for (int spelling = 0; spelling < 2; ++spelling) {
            const char* part = kDeviceNames[kind][spelling];
            if (!part || device.found || !s_class[classes[kind][spelling]].texts) continue;
#define PDC_KIT "29ODeviceKitSampleRateProcessorI"
#define PDC_CALLBACK "_ZN7ableton7utility6detail13CallbackTypesI" PDC_KIT "NS_7devices%sEEvJEE14CallMemberFuncIXadL_ZNS7_"
            if (!symbol(device.process, "_ZN" PDC_KIT "N7ableton7devices%sEE8CalcMainEv", part) ||
                !symbol(device.init, "_ZN" PDC_KIT "N7ableton7devices%sEE4InitEP10OScheduler", part) ||
                !symbol(device.wake, "_ZN" PDC_KIT "N7ableton7devices%sEE10UpdateOutXEv", part) ||
                !symbol(device.rate, "_ZN" PDC_KIT "N7ableton7devices%sEE19OnSampleRateChangedEv", part) ||
                !symbol(device.jump, PDC_CALLBACK "14OnBeatTimeJumpEvEEEEvPv", part) ||
                !symbol(device.tempo, PDC_CALLBACK "14OnTempoChangedEvEEEEvPv", part) ||
                !symbol(device.transport, PDC_CALLBACK "30OnTransportPlayingStateChangedEvEEEEvPv", part))
                continue;
            // mov x19,x0; ldr x0,[x0,#0x30]; bl clockRead
            const Code jump = function(device.jump);
            bool reads = false;
            for (int i = 0; i < 8 && i + 1 < jump.count; ++i)
                reads |= jump.at(i) == 0xf9401800 && callAt(jump, i + 1) == L->clockRead;
            device.vtable = vtable(processors[kind]);
            device.found = reads && device.vtable && derives(processors[kind], classes[kind][spelling]);
        }
        Binding* own = wanted + kind * kDeviceFunctions;
        own[0] = {&device.process, &device.processGot, 0};
        own[1] = {&device.init, &device.initGot, 0};
        own[2] = {&device.jump, &device.jumpGot, 0};
        own[3] = {&device.tempo, &device.tempoGot, 0};
        own[4] = {&device.transport, &device.transportGot, 0};
        own[5] = {&device.wake, &device.wakeGot, 0};
        own[6] = {&device.rate, &device.rateGot, 0};
    }
    const Range got = sectionRange("__DATA_CONST", "__got");
    for (auto* p = reinterpret_cast<const uintptr_t*>(got.begin);
         p && p < reinterpret_cast<const uintptr_t*>(got.end); ++p) {
        const uintptr_t value = *p - static_cast<uintptr_t>(L->slide);
        if (!inText(value)) continue;
        for (Binding& item : wanted)
            if (*item.function == value) {
                *item.got = reinterpret_cast<uintptr_t>(p) - static_cast<uintptr_t>(L->slide);
                ++item.found;
            }
    }
    for (int kind = 0; kind < kDeviceKinds; ++kind) {
        for (int i = 0; i < kDeviceFunctions; ++i)
            L->device[kind].found &= wanted[kind * kDeviceFunctions + i].found == 1;
        if (!L->device[kind].found) missing(kDeviceLabels[kind]);
    }
}

bool findKit(const int (&classes)[kKitClassCount], int holder, uintptr_t moduleList) {
    L->holderVtable = vtable(holder);
    L->moduleList = moduleList;
    for (int i = 0; i < kKitClassCount; ++i) {
        auto& item = L->kitClass[i];
        item.vtable = vtable(classes[i]);
        item.connect = entry(item.vtable, kConnectSlot);
        item.disconnect = entry(item.vtable, kDisconnectSlot);
        if (!item.connect || !item.disconnect || entry(item.vtable, kLatencySlot) != L->unitLatency) {
            if (i < kNewKitClasses) return missing("built-in device units");
            missing(kOldDeviceLabels[i]);
            item = {};
        }
    }
    return (L->holderVtable && moduleList &&
            has(function(L->kitClass[0].connect), kKitConnectShape) &&
            has(function(L->kitClass[0].disconnect), kKitDisconnectShape)) ||
           missing("built-in device modules");
}

// ---- Older built-in devices -------------------------------------------------------

bool findOldLfo(const int (&units)[2], int lfo, int beat, int tick) {
    for (int i = 0; i < 2; ++i) L->lfoUnit[i] = vtable(units[i]);
    L->lfoVtable = vtable(lfo);
    L->beatVtable = vtable(beat);
    L->tickVtable = vtable(tick);
    if (!L->lfoUnit[0] || !L->lfoUnit[1] || !L->lfoVtable || !L->beatVtable || !L->tickVtable)
        return missing("LFO of older devices");
    // ldp x8,x0,[x0,#0x10]; blr x8: {function, LFO}. Then the time until the next one.
    L->beatFire = entry(L->beatVtable, kFireSlot);
    L->tickFire = entry(L->tickVtable, kFireSlot);
    if (!has(function(L->beatFire), kBeatFireShape) || !has(function(L->tickFire), kTickFireShape))
        return missing("events of older devices");
    uintptr_t enable = 0;
#define PDC_LFO "_ZZN6detail16TMemberFuncTypesIM15OStereoEventLfoFvfEE14SProcessorFuncIXadL_ZNS1_%sEfEEEEPFvPvfEvENUlS6_fE_8__invokeES6_f"
    if (!symbol(L->lfoRestart, PDC_LFO, "16OnEventRetrigger") || !symbol(L->lfoHold, PDC_LFO, "15OnEventQuantize") ||
        !symbol(L->lfoTick, PDC_LFO, "10OnEventLfo") || !symbol(enable, PDC_LFO, "11OnRetrigger"))
        return missing("LFO functions of older devices");
    // ldr x0,[x19,#scheduler]; bl clockRead
    const Code code = function(enable);
    int found = 0;
    for (int i = 0; i + 1 < code.count; ++i)
        if (callAt(code, i + 1) == L->clockRead && ldrX(code.at(i)) && rd(code.at(i)) == 0 && rn(code.at(i)) == 19) {
            L->lfoScheduler = offsetX(code.at(i));
            ++found;
        }
    return found == 1 || missing("LFO clock of older devices");
}

// ---- Project loading ------------------------------------------------------------

bool findImport(const uintptr_t (&found)[kSearched]) {
    const Code dispatcher = function(found[kDispatcherS]), wait = function(found[kAudioWaitS]);
    const Code drain = function(found[kTryDrainS]), length = function(found[kBlockLengthS]);
    if (!dispatcher || !wait || !drain || !length || !found[kIsContextS] || !L->clock)
        return missing("audio queue");
    // ldrb w8,[engine,#running]; mov/movk w8,#pseudo; ldrb w22,[engine,x8]
    if (!ldrB(dispatcher.at(8)) || !movW(dispatcher.at(11)) ||
        (dispatcher.at(12) & 0xffe00000) != 0x72a00000 || callAt(dispatcher, 20) != wait.address ||
        !addX(dispatcher.at(33)) || drain.at(5) != (0x91000008 | imm12(dispatcher.at(33)) << 10))
        return missing("engine state");
    L->engineRunning = imm12(dispatcher.at(8));
    L->enginePseudo = moved(dispatcher.at(11)) | moved(dispatcher.at(12)) << 16;
    L->engineLock = imm12(dispatcher.at(33));
    if (L->enginePseudo >= 0x1000000) return missing("engine state");

    const Code owns = function(L->ownsAudio = callAt(dispatcher, 14));
    if (!owns || owns.count != 3 || !isAdrp(owns.at(0)) || !ldrB(owns.at(1)) || owns.at(2) != kRet)
        return missing("audio ownership");
    const Code getter = function(L->engineGetter = callAt(length, 2));
    if (!getter || getter.count != 3 || !isAdrp(getter.at(0)) || !ldrX(getter.at(1)) || getter.at(2) != kRet)
        return missing("engine");
    // The wait loop calls GiveTime, which calls the registered callback:
    // stp; mov x29; adrp x8; add x8; ldp x9,x0,[x8]; blr x9
    const Code give = function(L->giveTime = callAt(wait, 33));
    if (!has(give, kGiveTimeShape) || !isAdrp(give.at(2)) || !addX(give.at(3)) || give.at(4) != 0xa9400109)
        return missing("GiveTime");
    L->giveTimeSlot = pageAt(give, 2) + imm12(give.at(3));
    const auto* data = segment("__DATA");
    if (!data || L->giveTimeSlot & 7 || L->giveTimeSlot < data->vmaddr || L->giveTimeSlot + 16 > data->vmaddr + data->vmsize)
        return missing("GiveTime callback");
    L->audioWait = wait.address;
    L->isContext = found[kIsContextS];
    L->tryDrain = drain.address;
    return true;
}

} // namespace

bool identifyLive(LiveLayout& layout, LayoutLog log) {
    char path[4096];
    uint32_t size = sizeof(path);
    const char* name = _NSGetExecutablePath(path, &size) ? nullptr : std::strrchr(path, '/');
    if (!name || std::strcmp(name, "/Live")) return false;
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
        if (!header || header->magic != MH_MAGIC_64 || header->filetype != MH_EXECUTE) continue;
        if (header->cputype != CPU_TYPE_ARM64) break;
        s_header = header;
        layout.slide = _dyld_get_image_vmaddr_slide(i);
    }
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef id = bundle ? CFBundleGetIdentifier(bundle) : nullptr;
    char version[64]{};
    auto value = bundle ? static_cast<CFStringRef>(CFBundleGetValueForInfoDictionaryKey(
                              bundle, CFSTR("CFBundleShortVersionString"))) : nullptr;
    if (!s_header || !id || !CFEqual(id, CFSTR("com.ableton.live")) || !value ||
        CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString(value, version, sizeof(version), kCFStringEncodingUTF8)) {
        log("this is not an ARM64 Ableton Live; nothing was changed");
        return false;
    }
    version[std::strcspn(version, " ")] = 0; // "12.4.15 (date_commit)"
    layout.major = std::atoi(version);
    std::snprintf(layout.name, sizeof(layout.name), "Live %.40s", version);
    if (layout.major == 12 || layout.major == 13) return true;
    log("%s is not supported, only Live 12 and 13; nothing was changed", layout.name);
    return false;
}

void findLiveLayout(LiveLayout& layout, LayoutLog log) {
    L = &layout;
    say = log;
    const Range text = sectionRange("__TEXT", "__text");
    if (!text.begin) { missing("code"); return; }
    s_text = reinterpret_cast<const u32*>(text.begin);
    s_words = static_cast<size_t>(text.end - text.begin) / 4;
    s_textStart = layout.textStart = reinterpret_cast<uintptr_t>(text.begin) - layout.slide;
    layout.textSize = s_words * 4;
    if (!readFunctionStarts()) { missing("function list"); return; }

    uintptr_t found[kSearched]{};
    int times[kSearched]{};
    for (size_t i = 0; i < s_count; ++i) {
        const Code code = codeAt(i);
        for (int k = 0; k < kSearched; ++k)
            if (code.count == kSearch[k].count && has(code, kSearch[k])) {
                found[k] = code.address;
                ++times[k];
            }
    }
    for (int k = 0; k < kSearched; ++k)
        if (times[k] != 1) {
            log("search %d: %d matches", k, times[k]);
            found[k] = 0;
        }

    const int unit = wantClass("17APluginDeviceUnit"), vst3 = wantClass("11OVst3Plugin");
    const int vst2 = wantClass("13OVstMacPlugin"), vst3Info = wantClass("15AVst3PluginInfo");
    const int vst2Info = wantClass("14AVstPluginInfo"), holder = wantClass("16OProcessorHolder");
    const int kit[kKitClassCount] = {
        wantClass("24ADeviceKitSampleRateUnit"), wantClass("12AAutoPanUnit"),
        wantClass("16AAutoFilter2Unit"), wantClass("14AAutoShiftUnit"), wantClass("11APhaserUnit"),
        wantClass("15AAutoFilterUnit"), wantClass("12AFlangerUnit"), wantClass("21AFrequencyShifterUnit")};
    const int lfoUnits[2] = {wantClass("15AAutoPanLfoUnit"), wantClass("19AStereoEventLfoUnit")};
    const int lfo = wantClass("15OStereoEventLfo"), beat = wantClass("18OQuantizeProcessor");
    const int tick = wantClass("26OOnOffControlRateProcessor");
    int devices[kDeviceKinds][2]{};
    for (int kind = 0; kind < kDeviceKinds; ++kind)
        for (int spelling = 0; spelling < 2; ++spelling)
            if (kDeviceNames[kind][spelling])
                devices[kind][spelling] = wantClass(PDC_KIT "N7ableton7devices%sEE", kDeviceNames[kind][spelling]);
    int processors[kDeviceKinds]{};
    for (int kind = 0; kind < kDeviceKinds; ++kind) processors[kind] = wantClass(kProcessorNames[kind]);
    findClasses();

    layout.blockLength = found[kBlockLengthS];
    layout.units = findUnits(unit, vst3Info, vst2Info);
    layout.vst3 = layout.units && findVst3(vst3);
    layout.vst2 = layout.vst3 && findVst2(vst2);
    layout.clock = findClock();
    if (layout.clock && layout.units) {
        layout.kit = findKit(kit, holder, found[kModuleListS]);
        if (layout.kit) findDevices(devices, processors);
        layout.oldLfo = layout.kit && findOldLfo(lfoUnits, lfo, beat, tick);
    }
    layout.import = findImport(found);
    std::free(s_starts);
    s_starts = nullptr;
    s_count = 0;
}
