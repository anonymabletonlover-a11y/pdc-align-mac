// PDC Align 1.3.2-macOS — VST2/VST3 and synchronized stock-device transport.
// The original algorithm is MIT licensed; see LICENSE.txt.
//
// This target deliberately changes no executable instructions. It replaces only
// verified virtual-function and resolved callback entries. Live's transport
// arrays and scheduler pointers are restored after every original call.
// A UUID mismatch leaves the process untouched.

#include "transport.h"

#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr const char* kVersion = "1.3.2-macOS";

// Static virtual addresses in the ARM64 slice, not file offsets. Each build is
// bound to one exact Mach-O UUID; no address is shared across profiles unless
// the corresponding instruction and object layout have been verified.
constexpr const char* kTarget = "Live 12.4.15 ARM64";
constexpr uintptr_t kVst3Vtable       = 0x106b0c680;
constexpr uintptr_t kVst2Vtable       = 0x106b0b388;
constexpr uintptr_t kUnitVtable       = 0x106b27b68;
constexpr uintptr_t kVst3InfoVtable   = 0x106b32618;
constexpr uintptr_t kVst2InfoVtable   = 0x106b343c0;
constexpr uintptr_t kVst3Process      = 0x10307f1fc;
constexpr uintptr_t kVst2Process      = 0x10308bfdc;
constexpr uintptr_t kUnitConnect      = 0x103213a10;
constexpr uintptr_t kUnitDisconnect   = 0x103213d5c;
constexpr uintptr_t kUnitLatency      = 0x10255d8c8;
constexpr uintptr_t kBlockLength      = 0x10306c358;

constexpr uintptr_t kKitUnitVtable       = 0x106aa97a8;
constexpr uintptr_t kAutoPanUnitVtable   = 0x106a98230;
constexpr uintptr_t kAutoFilterUnitVtable= 0x106a96508;
constexpr uintptr_t kAutoShiftUnitVtable = 0x106a9ae20;
constexpr uintptr_t kPhaserUnitVtable    = 0x106ae7cc0;
constexpr uintptr_t kHolderVtable        = 0x1069a8d88;
constexpr uintptr_t kModuleListFunction  = 0x1023e077c;
constexpr uintptr_t kClockRead           = 0x101b677a0;
constexpr uintptr_t kTextStart           = 0x100001d00;
constexpr uintptr_t kTextSize            = 0x05626628;

constexpr int kProcessSlot = 21;
constexpr int kConnectSlot = 23;
constexpr int kDisconnectSlot = 24;
constexpr int kLatencySlot = 56;

constexpr uintptr_t kUnitToDevice = 0x190;
constexpr uintptr_t kDeviceToModel = 0x1d8;
constexpr uintptr_t kModelToSlot = 0x18;
constexpr uintptr_t kVst3Provider = 0x0c80;
constexpr uintptr_t kVst2Provider = 0x2070;
constexpr uintptr_t kProviderCurrent = 0x28;
constexpr uintptr_t kVst3AraPosition = 0;

constexpr uintptr_t kUnitToModule1 = 0x188;
constexpr uintptr_t kUnitToModule2 = 0x190;
constexpr uintptr_t kModuleToList = 0x0c8;
constexpr uintptr_t kHolderToProcessor = 0x18;
constexpr int kModuleListSlot = 67;

constexpr uintptr_t kProcessorScheduler = 0x30;
constexpr uintptr_t kSchedulerTime = 0x1a0;
constexpr uintptr_t kSchedulerValid = 0x1b0;
constexpr uintptr_t kSchedulerParent = 0x220;
constexpr uintptr_t kSchedulerDomain = 0x430;
constexpr uintptr_t kClockBeatsPerSample = 0x30;
constexpr uintptr_t kClockPlaying = 0x68;
constexpr uintptr_t kClockPosition = 0x70;
constexpr uintptr_t kClockPositionCopy = 0x80;
// Live 12 has no separate positionSamples field. Its free-running position,
// sample time and anchors follow the position copy directly.
constexpr uintptr_t kClockPositionSamples = 0;
constexpr uintptr_t kClockFreePosition = 0x88;
constexpr uintptr_t kClockTime = 0x98;
constexpr uintptr_t kClockAnchorTime = 0xa8;
constexpr uintptr_t kClockAnchorPosition = 0xb0;
constexpr uintptr_t kClockSize = 0xb8;

const unsigned char kExpectedUuid[16] = {
    0xfd, 0xab, 0x9d, 0xdf, 0x95, 0x88, 0x3f, 0x24,
    0xa6, 0xc3, 0x72, 0x97, 0x63, 0x71, 0x25, 0xa2
};

intptr_t g_slide = 0;
char g_dataDir[1024]{};
bool g_vst3Installed = false;
bool g_vst2Installed = false;
bool g_unitInstalled = false;
bool g_kitInstalled = false;
bool g_devicesInstalled = false;
bool g_enabledVst3 = true;
bool g_enabledVst2 = true;
bool g_enabledDevices = true;

inline void* at(uintptr_t staticAddress) {
    return reinterpret_cast<void*>(staticAddress + g_slide);
}

inline u64 monotonicMilliseconds() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
}

void makeDirectories() {
    const char* home = getenv("HOME");
    if (!home || !*home)
        return;
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/Library", home);
    mkdir(path, 0755);
    std::snprintf(path, sizeof(path), "%s/Library/Application Support", home);
    mkdir(path, 0755);
    std::snprintf(g_dataDir, sizeof(g_dataDir), "%s/Library/Application Support/PDC Align", home);
    mkdir(g_dataDir, 0755);
}

void logLine(const char* format, ...) {
    char message[2048];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    std::fprintf(stderr, "[PDC Align] %s\n", message);
    if (!g_dataDir[0])
        return;
    char path[1200];
    std::snprintf(path, sizeof(path), "%s/macOS.log", g_dataDir);
    if (FILE* file = std::fopen(path, "a")) {
        const std::time_t now = std::time(nullptr);
        struct tm local{};
        localtime_r(&now, &local);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
        std::fprintf(file, "%s  %s\n", stamp, message);
        std::fclose(file);
    }
}

void loadSettings() {
    if (!g_dataDir[0])
        return;
    char path[1200];
    std::snprintf(path, sizeof(path), "%s/settings.ini", g_dataDir);
    FILE* file = std::fopen(path, "r");
    if (!file) {
        file = std::fopen(path, "w");
        if (file) {
            std::fputs("; Restart Live after changing this file.\n"
                       "vst3 = true\n"
                       "vst2 = true\n"
                       "devices = true\n", file);
            std::fclose(file);
        }
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        char* equals = std::strchr(line, '=');
        if (!equals)
            continue;
        *equals++ = 0;
        auto value = [&]() -> bool {
            while (*equals == ' ' || *equals == '\t')
                ++equals;
            return !(*equals == '0' || *equals == 'f' || *equals == 'F' ||
                     *equals == 'n' || *equals == 'N');
        };
        if (!std::strcmp(line, "vst3") || !std::strcmp(line, "vst3 "))
            g_enabledVst3 = value();
        else if (!std::strcmp(line, "vst2") || !std::strcmp(line, "vst2 "))
            g_enabledVst2 = value();
        else if (!std::strcmp(line, "devices") || !std::strcmp(line, "devices "))
            g_enabledDevices = value();
    }
    std::fclose(file);
}

bool safeRead(const void* from, void* to, mach_vm_size_t size) {
    if (!from || !to || !size)
        return false;
    mach_vm_size_t copied = 0;
    const kern_return_t result = mach_vm_read_overwrite(
        mach_task_self(), reinterpret_cast<mach_vm_address_t>(from), size,
        reinterpret_cast<mach_vm_address_t>(to), &copied);
    return result == KERN_SUCCESS && copied == size;
}

template<class T>
bool readAt(const void* object, uintptr_t offset, T& value) {
    return safeRead(static_cast<const u8*>(object) + offset, &value, sizeof(value));
}

template<class T>
T& valueAt(void* object, uintptr_t offset = 0) {
    return *reinterpret_cast<T*>(static_cast<u8*>(object) + offset);
}

template<class T>
T loadShared(const T* place) {
    return __atomic_load_n(place, __ATOMIC_ACQUIRE);
}

template<class T>
void storeShared(T* place, T value) {
    __atomic_store_n(place, value, __ATOMIC_RELEASE);
}

uintptr_t classOf(const void* object) {
    void* table = nullptr;
    if (!safeRead(object, &table, sizeof(table)))
        return 0;
    const uintptr_t value = reinterpret_cast<uintptr_t>(table);
    return value >= static_cast<uintptr_t>(g_slide) ?
               static_cast<uintptr_t>(value - g_slide) : 0;
}

bool isLiveText(const void* function) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(function);
    const uintptr_t begin = reinterpret_cast<uintptr_t>(at(kTextStart));
    return value >= begin && value < begin + kTextSize;
}

void formatUuid(const u8* bytes, char out[37]) {
    static const char digits[] = "0123456789ABCDEF";
    int source = 0, destination = 0;
    for (int group = 0; group < 5; ++group) {
        const int lengths[5] = {4, 2, 2, 2, 6};
        for (int i = 0; i < lengths[group]; ++i) {
            const u8 value = bytes[source++];
            out[destination++] = digits[value >> 4];
            out[destination++] = digits[value & 15];
        }
        if (group != 4)
            out[destination++] = '-';
    }
    out[destination] = 0;
}

const u8* imageUuid(uint32_t image) {
    const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(image));
    if (!header || header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64)
        return nullptr;
    const auto* command = reinterpret_cast<const load_command*>(header + 1);
    for (uint32_t i = 0; i < header->ncmds && command->cmdsize; ++i) {
        if (command->cmd == LC_UUID && command->cmdsize >= sizeof(uuid_command))
            return reinterpret_cast<const uuid_command*>(command)->uuid;
        command = reinterpret_cast<const load_command*>(
            reinterpret_cast<const u8*>(command) + command->cmdsize);
    }
    return nullptr;
}

// A launcher or a child process can make image zero different from Live.
// Select the actual image by UUID instead of assuming image zero is Live.
uint32_t findTargetImage() {
    const uint32_t images = _dyld_image_count();
    for (uint32_t image = 0; image < images; ++image) {
        const u8* uuid = imageUuid(image);
        if (uuid && !std::memcmp(uuid, kExpectedUuid, sizeof(kExpectedUuid)))
            return image;
    }
    return std::numeric_limits<uint32_t>::max();
}

// Live's helper processes inherit DYLD_INSERT_LIBRARIES. They are not a failed
// launch, so they should not touch the log. A process named Live still reports.
bool isHelperProcess() {
    const char* name = getprogname();
    return name && std::strcmp(name, "Live") &&
           findTargetImage() == std::numeric_limits<uint32_t>::max();
}

// This library is already loaded into Live. Programs that Live or a plugin
// starts must not inherit it: macOS ends its own arm64e tools (which, java_home)
// at launch when an arm64 library is inserted. Other entries are left alone.
void keepFromChildren() {
    const char* list = getenv("DYLD_INSERT_LIBRARIES");
    Dl_info self{};
    if (!list || !dladdr(reinterpret_cast<const void*>(&kExpectedUuid), &self) || !self.dli_fname)
        return;
    std::string rest;
    for (const char* entry = list; ; ) {
        const char* end = std::strchr(entry, ':');
        const std::string item = end ? std::string(entry, end) : std::string(entry);
        if (!item.empty() && item != self.dli_fname) {
            if (!rest.empty())
                rest += ':';
            rest += item;
        }
        if (!end)
            break;
        entry = end + 1;
    }
    if (rest.empty())
        unsetenv("DYLD_INSERT_LIBRARIES");
    else
        setenv("DYLD_INSERT_LIBRARIES", rest.c_str(), 1);
}

bool validateImage() {
    const uint32_t targetImage = findTargetImage();
    const uint32_t images = _dyld_image_count();
    char mainUuid[37] = "none";
    if (const u8* uuid = imageUuid(0))
        formatUuid(uuid, mainUuid);

    if (targetImage == std::numeric_limits<uint32_t>::max()) {
        const char* mainName = _dyld_get_image_name(0);
        logLine("Live target UUID is absent from %u images; main image '%s' has UUID %s; nothing was changed",
                images, mainName ? mainName : "(unknown)", mainUuid);
        return false;
    }

    g_slide = _dyld_get_image_vmaddr_slide(targetImage);
    const char* targetName = _dyld_get_image_name(targetImage);
    logLine("matched Live image %u: %s", targetImage, targetName ? targetName : "(unknown)");

    struct Expected { uintptr_t table, function; int slot; const char* name; };
    const Expected expected[] = {
        {kVst3Vtable, kVst3Process, kProcessSlot, "VST3 process"},
        {kVst2Vtable, kVst2Process, kProcessSlot, "VST2 process"},
        {kUnitVtable, kUnitConnect, kConnectSlot, "unit connect"},
        {kUnitVtable, kUnitDisconnect, kDisconnectSlot, "unit disconnect"},
        {kUnitVtable, kUnitLatency, kLatencySlot, "unit latency"},
    };
    for (const auto& item : expected) {
        void* actual = nullptr;
        if (!safeRead(at(item.table + 8 * item.slot), &actual, sizeof(actual)) ||
            actual != at(item.function)) {
            logLine("validation failed for %s; nothing was changed", item.name);
            return false;
        }
    }
    return true;
}

bool swapPointer(void* where, void* expected, void* replacement, const char* name) {
    void* actual = nullptr;
    if (!safeRead(where, &actual, sizeof(actual)) || actual != expected) {
        logLine("unexpected original entry for %s", name);
        return false;
    }
    const long pageSize = sysconf(_SC_PAGESIZE);
    const uintptr_t address = reinterpret_cast<uintptr_t>(where);
    const uintptr_t page = address & ~static_cast<uintptr_t>(pageSize - 1);
    const mach_vm_size_t length = (address + sizeof(void*) - page + pageSize - 1) &
                                  ~static_cast<mach_vm_size_t>(pageSize - 1);

    // VM_PROT_COPY gives __DATA_CONST a private writable copy when required.
    kern_return_t result = mach_vm_protect(
        mach_task_self(), page, length, false,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (result != KERN_SUCCESS)
        result = mach_vm_protect(mach_task_self(), page, length, false,
                                 VM_PROT_READ | VM_PROT_WRITE);
    if (result != KERN_SUCCESS) {
        logLine("cannot unlock vtable page for %s (Mach error %d)", name, result);
        return false;
    }

    void* wanted = expected;
    const bool changed = __atomic_compare_exchange_n(
        static_cast<void**>(where), &wanted, replacement, false,
        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    const kern_return_t restore = mach_vm_protect(
        mach_task_self(), page, length, false, VM_PROT_READ);
    if (!changed)
        logLine("vtable entry for %s changed concurrently", name);
    if (restore != KERN_SUCCESS)
        logLine("warning: cannot re-protect vtable page for %s (Mach error %d)", name, restore);
    return changed;
}

// Lock-free object-to-record table. The main thread writes; audio threads read.
struct Table {
    enum { N = 8192 };
    struct Entry { void* object; void* record; } entries[N]{};
    int used = 0;

    static u32 start(void* object) {
        return static_cast<u32>(((reinterpret_cast<u64>(object) >> 4) *
                                 0x9E3779B97F4A7C15ull) >> 51);
    }

    void* get(void* object) const {
        const u32 first = start(object);
        u32 place = first;
        do {
            void* found = loadShared(&entries[place].object);
            if (found == object) {
                void* record = loadShared(&entries[place].record);
                return loadShared(&entries[place].object) == object ? record : nullptr;
            }
            if (!found)
                return nullptr;
            place = (place + 1) & (N - 1);
        } while (place != first);
        return nullptr;
    }

    bool put(void* object, void* record) {
        u32 place = start(object), free = N;
        for (u32 i = 0; i < N; ++i, place = (place + 1) & (N - 1)) {
            if (entries[place].object == object) {
                storeShared(&entries[place].record, record);
                return true;
            }
            if (free == N && (!entries[place].object || entries[place].object == reinterpret_cast<void*>(1)))
                free = place;
            if (!entries[place].object)
                break;
        }
        if (free == N)
            return false;
        used += !entries[free].object;
        storeShared(&entries[free].record, record);
        storeShared(&entries[free].object, object);
        return true;
    }

    void drop(void* object, void* record) {
        for (u32 place = start(object), i = 0;
             i < N && entries[place].object;
             ++i, place = (place + 1) & (N - 1)) {
            if (entries[place].object != object)
                continue;
            if (entries[place].record != record)
                return;
            storeShared(&entries[place].object, reinterpret_cast<void*>(1));
            if (!entries[(place + 1) & (N - 1)].object) {
                for (; entries[place].object == reinterpret_cast<void*>(1);
                     place = (place - 1) & (N - 1)) {
                    storeShared(&entries[place].object, static_cast<void*>(nullptr));
                    --used;
                }
            }
            return;
        }
    }
};

Table s_tables[2];
Table* g_table = s_tables;
u64 s_lastCompaction = 0;

bool tableConnect(void* object, void* record) {
    const u64 now = monotonicMilliseconds();
    if (g_table->used > Table::N / 2 && now - s_lastCompaction > 3000) {
        Table* other = g_table == s_tables ? s_tables + 1 : s_tables;
        std::memset(other, 0, sizeof(*other));
        for (const auto& entry : g_table->entries)
            if (entry.object > reinterpret_cast<void*>(1))
                other->put(entry.object, entry.record);
        storeShared(&g_table, other);
        s_lastCompaction = now;
    }
    return g_table->put(object, record);
}

void* lookup(void* object) {
    return loadShared(&g_table)->get(object);
}

struct Shared {
    i32 latency = 0;
    u32 generation = 1;
    u32 type = 0;
    u32 runs = 0;
};

enum PluginType : u32 { kVst3 = 1, kVst2 = 2, kLiveDevice = 16 };
constexpr int kDeviceKinds = 8;

using FnObj = void (*)(void*);
using FnInit = void (*)(void*, void*);

struct DeviceKind {
    const char* label;
    uintptr_t vtable;
    uintptr_t process, processGot;
    uintptr_t init, initGot;
    uintptr_t jump, jumpGot;
    uintptr_t tempo, tempoGot;
    uintptr_t transport, transportGot;
    FnObj originalProcess = nullptr;
    FnInit originalInit = nullptr;
    FnObj originalJump = nullptr;
    FnObj originalTempo = nullptr;
    FnObj originalTransport = nullptr;
    bool installed = false;
};

// Itanium vtable address points and resolved __DATA_CONST callback entries.
// Every pair is checked again in the running process before it is replaced.
DeviceKind g_deviceKind[kDeviceKinds] = {
    {"Auto Pan-Tremolo", 0x1069b28c0, 0x101d7024c, 0x106711f90, 0x101d6f7d0, 0x106711f78,
     0x101d7a174, 0x10673c248, 0x101d7a118, 0x10673c250, 0x101d7a144, 0x10673c268},
    {"Auto Filter", 0x1069b2848, 0x101d6e8b4, 0x106711c58, 0x101d6de8c, 0x106711c40,
     0x101d78204, 0x10673c068, 0x101d781a0, 0x10673c070, 0x101d781d0, 0x10673c088},
    {"Phaser-Flanger", 0x1069c1020, 0x10203f60c, 0x106711df8, 0x10203ebe4, 0x106711de0,
     0x10204342c, 0x10673c158, 0x1020433c8, 0x10673c160, 0x1020433f8, 0x10673c178},
    {"Echo", 0x1069b84f8, 0x101ea4118, 0x106711c98, 0x101ea3718, 0x106711c80,
     0x101eb3910, 0x10673c090, 0x101eb38b4, 0x10673c098, 0x101eb38e0, 0x10673c0b0},
    {"Delay", 0x1069b51b8, 0x101dfa958, 0x106711d68, 0x101df9f2c, 0x106711d50,
     0x101dfc8c8, 0x10673c108, 0x101dfc864, 0x10673c110, 0x101dfc894, 0x10673c128},
    {"Roar", 0x1069c1350, 0x102063b0c, 0x106711d20, 0x102063028, 0x106711d08,
     0x102070ea8, 0x10673c0e0, 0x102070e44, 0x10673c0e8, 0x102070e74, 0x10673c100},
    {"Shifter", 0x1069c14a0, 0x10206850c, 0x106711f08, 0x102067ae8, 0x106711ef0,
     0x102076d24, 0x10673c1f8, 0x102076cc0, 0x10673c200, 0x102076cf0, 0x10673c218},
    {"Auto Shift", 0x1069b2910, 0x101d71b64, 0x106711bc8, 0x101d70fc8, 0x106711bb0,
     0x101d7ad98, 0x10673c018, 0x101d7ad34, 0x10673c020, 0x101d7ad64, 0x10673c038},
};

struct ClockCopy { u8 bytes[0x100]; };
struct Moment {
    i64 time;
    u32 action; // 0 = jump, 1 = tempo, 2 = playing state
    u32 pad;
    ClockCopy clock;
};

struct DeviceRecord : Shared {
    u32 seen = 0;
    i32 late = 0;
    i64 last = 0;
    bool have = false;
    bool first = true;
    u32 firstMoment = 0, nextFree = 0;
    ClockCopy known{};
    Moment moments[512]{};
};

template<class T>
struct PluginRecord : Shared {
    u32 seen = 0;
    DelayLine<T> line;
    MacSlice<T> out[128], saved[128];
};

size_t recordSize(u32 type) {
    if (type >= kLiveDevice && type < kLiveDevice + kDeviceKinds)
        return sizeof(DeviceRecord);
    return type == kVst3 ? sizeof(PluginRecord<Vst3Time>) : sizeof(PluginRecord<Vst2Time>);
}

struct Rested { Shared* record; u64 when; };
Rested* s_rested = nullptr;
int s_restedCount = 0, s_restedCapacity = 0;

template<class T>
bool makeRoom(T*& list, int used, int& capacity) {
    if (used < capacity)
        return true;
    const int bigger = capacity ? capacity * 2 : 64;
    void* memory = std::realloc(list, static_cast<size_t>(bigger) * sizeof(T));
    if (!memory)
        return false;
    list = static_cast<T*>(memory);
    capacity = bigger;
    return true;
}

Shared* newRecord(u32 type) {
    const u64 now = monotonicMilliseconds();
    const size_t size = recordSize(type);
    Shared* record = nullptr;
    for (int i = 0; i < s_restedCount && !record; ++i) {
        if (recordSize(s_rested[i].record->type) == size &&
            now - s_rested[i].when > 3000) {
            record = s_rested[i].record;
            s_rested[i] = s_rested[--s_restedCount];
        }
    }
    if (!record)
        record = static_cast<Shared*>(std::calloc(1, size));
    if (record) {
        std::memset(record, 0, size);
        record->type = type;
        record->generation = 1;
    }
    return record;
}

void restRecord(Shared* record) {
    // If the bookkeeping allocation fails, retaining the record is safer than
    // allowing an audio thread to observe freed memory.
    if (makeRoom(s_rested, s_restedCount, s_restedCapacity))
        s_rested[s_restedCount++] = {record, monotonicMilliseconds()};
}

// Resolve unit -> device -> model -> slot -> info -> handle -> wrapper.
void* virtualFunction(void* object, int slot) {
    void** table = nullptr;
    void* function = nullptr;
    if (!safeRead(object, &table, sizeof(table)) || !table ||
        !safeRead(table + slot, &function, sizeof(function)) || !isLiveText(function))
        return nullptr;
    return function;
}

using FnGet1 = void* (*)(void*);
using FnGet2 = void* (*)(void*, void*);
using FnGet3 = void* (*)(void*, void*, void*);

void* infoFromSlot(void* slot) {
    u32 valid = 0;
    if (!slot || !readAt(slot, 0x58, valid) || !valid)
        return nullptr;

    auto routeAddress = reinterpret_cast<FnGet1>(virtualFunction(slot, 12));
    if (!routeAddress)
        return nullptr;
    void* routes = routeAddress(slot);
    auto firstAddress = reinterpret_cast<FnGet2>(virtualFunction(routes, 0));
    if (!routes || !firstAddress)
        return nullptr;
    void* first = firstAddress(routes, slot);
    void* node = nullptr;
    if (!first || !readAt(first, 0x18, node) || !node || node == first)
        return nullptr;

    routes = routeAddress(slot);
    auto itemAddress = reinterpret_cast<FnGet3>(virtualFunction(routes, 4));
    if (!routes || !itemAddress)
        return nullptr;
    void* holder = itemAddress(routes, slot, node);
    void* info = nullptr;
    return holder && readAt(holder, 0x08, info) ? info : nullptr;
}

bool isInfo(const void* info) {
    const uintptr_t type = classOf(info);
    return type == kVst3InfoVtable || type == kVst2InfoVtable;
}

// Values that cannot be a readable, aligned object never reach the kernel.
bool plausibleObject(const void* object) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(object);
    return !(value & 7) && value >= 0x100000000ull && value < 0x800000000000ull;
}

// A conservative fallback for builds with equivalent routing but a different
// inline helper. Every accepted endpoint still has an exact known info vtable.
// Each object is read with one system call, and each candidate is classified
// once. The search order and limits are those of the word-by-word version.
void* findInfoByPointers(void* model) {
    constexpr uintptr_t kWords = 0x300 / 8 + 1;
    constexpr u32 kSeen = 4096; // more than 97 + 23 * 49 candidates
    static void* seen[kSeen];   // main thread only, under s_lock
    std::memset(seen, 0, sizeof(seen));
    auto firstVisit = [&](void* candidate) {
        u32 place = static_cast<u32>((reinterpret_cast<u64>(candidate) >> 3) *
                                     0x9E3779B97F4A7C15ull >> 52);
        for (; seen[place]; place = (place + 1) & (kSeen - 1))
            if (seen[place] == candidate)
                return false;
        seen[place] = candidate;
        return true;
    };

    void* queue[24]{};
    int depth[24]{};
    int count = 0;
    queue[count] = model;
    depth[count++] = 0;
    firstVisit(model);
    for (int index = 0; index < count; ++index) {
        void* object = queue[index];
        const uintptr_t words = index == 0 ? kWords : 0x180 / 8 + 1;
        void* fields[kWords]{};
        if (!safeRead(object, fields, words * 8)) {
            // The block may cross into an unmapped page; keep what is readable.
            for (uintptr_t i = 0; i < words; ++i)
                if (!readAt(object, i * 8, fields[i]))
                    fields[i] = nullptr;
        }
        for (uintptr_t i = 0; i < words; ++i) {
            void* candidate = fields[i];
            if (!plausibleObject(candidate) || !firstVisit(candidate))
                continue;
            if (isInfo(candidate))
                return candidate;
            if (depth[index] >= 2 || count == 24)
                continue;
            queue[count] = candidate;
            depth[count++] = depth[index] + 1;
        }
    }
    return nullptr;
}

void* wrapperFromInfo(void* info, u32& type) {
    if (!isInfo(info))
        return nullptr;
    // 0x38 is the original cross-platform field; the bounded scan also covers
    // an ARM64-specific field move without trusting an unverified class.
    for (int pass = 0; pass < 2; ++pass) {
        for (uintptr_t offset = pass == 0 ? 0x38 : 0;
             offset <= (pass == 0 ? 0x38 : 0x100); offset += 8) {
            void* handle = nullptr;
            if (!readAt(info, offset, handle) || !handle)
                continue;
            const uintptr_t directType = classOf(handle);
            if (directType == kVst3Vtable || directType == kVst2Vtable) {
                type = directType == kVst3Vtable ? kVst3 : kVst2;
                return handle;
            }
            void* wrapper = nullptr;
            if (!safeRead(handle, &wrapper, sizeof(wrapper)) || !wrapper)
                continue;
            const uintptr_t wrapperType = classOf(wrapper);
            if (wrapperType == kVst3Vtable || wrapperType == kVst2Vtable) {
                type = wrapperType == kVst3Vtable ? kVst3 : kVst2;
                return wrapper;
            }
        }
    }
    return nullptr;
}

void* findWrapper(void* unit, u32& type, bool deep) {
    void *device = nullptr, *model = nullptr, *slot = nullptr, *info = nullptr;
    if (!readAt(unit, kUnitToDevice, device) || !device ||
        !readAt(device, kDeviceToModel, model) || !model)
        return nullptr;
    if (readAt(model, kModelToSlot, slot) && slot)
        info = infoFromSlot(slot);
    if (deep && !isInfo(info))
        info = findInfoByPointers(model);
    return wrapperFromInfo(info, type);
}

struct Unit {
    void* object = nullptr;
    void* wrapper = nullptr;
    Shared* record = nullptr;
    i32 latency = 0;
    int born = 0;
    bool ran = false;
};

Unit* s_units = nullptr;
int s_unitCount = 0, s_unitCapacity = 0;
pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
dispatch_source_t s_timer = nullptr;
int s_ticks = 0;

struct Lock {
    Lock() { pthread_mutex_lock(&s_lock); }
    ~Lock() { pthread_mutex_unlock(&s_lock); }
};

Unit* findUnit(void* object) {
    for (int i = 0; i < s_unitCount; ++i)
        if (s_units[i].object == object)
            return &s_units[i];
    return nullptr;
}

void unlinkUnit(Unit& unit) {
    if (unit.wrapper && unit.record)
        g_table->drop(unit.wrapper, unit.record);
    if (unit.record) {
        storeShared(&unit.record->latency, 0);
        restRecord(unit.record);
    }
    unit.wrapper = nullptr;
    unit.record = nullptr;
    unit.ran = false;
}

void forgetUnit(Unit& unit) {
    unlinkUnit(unit);
    unit = s_units[--s_unitCount];
}

// How often checkAll() repeats work, in 30 ms ticks. New units are looked up at
// every tick, and linked latencies are always read at every tick.
constexpr int kSettleTicks = 67; // about 2 s after a device appears
constexpr int kLinkTicks = 4;    // about 0.12 s
constexpr int kIdleTicks = 33;   // about 1 s, for units with nothing to link

// The caller has just verified the class of unit.object.
void refresh(Unit& unit, bool resolveLink, bool deep) {
    if (!resolveLink && !unit.record)
        return;
    using FnLatency = i32 (*)(void*);
    i32 late = reinterpret_cast<FnLatency>(at(kUnitLatency))(unit.object);
    if (late == std::numeric_limits<i32>::min())
        late = unit.latency;
    late = std::max(0, std::min(late, 1 << 22));

    if (resolveLink) {
        u32 type = 0;
        void* wrapper = findWrapper(unit.object, type, deep);
        const bool enabled = type == kVst3 ?
            (g_enabledVst3 && g_vst3Installed) : (g_enabledVst2 && g_vst2Installed);
        if (wrapper && !enabled)
            wrapper = nullptr;

        if (wrapper != unit.wrapper || (wrapper && !unit.record) ||
            (unit.record && unit.record->type != type)) {
            unlinkUnit(unit);
            if (wrapper) {
                Shared* record = newRecord(type);
                if (record && tableConnect(wrapper, record)) {
                    unit.wrapper = wrapper;
                    unit.record = record;
                    storeShared(&record->latency, late);
                    logLine("linked %s wrapper %p", type == kVst3 ? "VST3" : "VST2", wrapper);
                } else if (record) {
                    restRecord(record);
                }
            }
        }
    }

    if (late != unit.latency) {
        unit.latency = late;
        }
    if (unit.record) {
        if (loadShared(&unit.record->latency) != late) {
            storeShared(&unit.record->latency, late);
                }
        if (!unit.ran && loadShared(&unit.record->runs)) {
            unit.ran = true;
                    logLine("correcting %s wrapper %p at %d samples",
                    unit.record->type == kVst3 ? "VST3" : "VST2",
                    unit.wrapper, late);
        }
    }
}

struct KitLink {
    void* processor = nullptr;
    DeviceRecord* record = nullptr;
    bool announced = false;
};

struct KitUnit {
    void* object = nullptr;
    uintptr_t type = 0;
    KitLink links[8]{};
    int count = 0;
    i32 latency = 0;
    int born = 0;
    bool foreign = false; // has processors, but none of the supported kinds
};

KitUnit* s_kitUnits = nullptr;
int s_kitUnitCount = 0, s_kitUnitCapacity = 0;

KitUnit* findKitUnit(void* object) {
    for (int i = 0; i < s_kitUnitCount; ++i)
        if (s_kitUnits[i].object == object)
            return &s_kitUnits[i];
    return nullptr;
}

void unlinkKit(KitUnit& unit) {
    for (int i = 0; i < unit.count; ++i) {
        KitLink& link = unit.links[i];
        if (link.processor && link.record)
            g_table->drop(link.processor, link.record);
        if (link.record) {
            storeShared(&link.record->latency, 0);
            restRecord(link.record);
        }
    }
    unit.count = 0;
}

void forgetKitUnit(KitUnit& unit) {
    unlinkKit(unit);
    unit = s_kitUnits[--s_kitUnitCount];
}

bool isProcessorModule(void* module) {
    return module && virtualFunction(module, kModuleListSlot) == at(kModuleListFunction);
}

int findKitProcessors(void* unit, void** processors, int* kinds, bool& foreign) {
    int found = 0;
    foreign = false;
    void* modules[2]{};
    static_assert(kUnitToModule2 == kUnitToModule1 + 8, "adjacent module fields");
    if (!readAt(unit, kUnitToModule1, modules))
        return 0;
    for (void* module : modules) {
        if (!isProcessorModule(module))
            continue;
        void** list = nullptr;
        void* ends[2]{};
        if (!readAt(module, kModuleToList, list) || !list ||
            !safeRead(list, ends, sizeof(ends)) || !ends[0] || ends[0] > ends[1])
            continue;
        for (void** entry = static_cast<void**>(ends[0]);
             entry < static_cast<void**>(ends[1]) && entry < static_cast<void**>(ends[0]) + 64 && found < 8;
             ++entry) {
            void *slot = nullptr, *holder = nullptr;
            void* head[kHolderToProcessor / 8 + 1]{}; // vtable ... processor
            if (!safeRead(entry, &slot, sizeof(slot)) || !slot ||
                !safeRead(slot, &holder, sizeof(holder)) || !holder ||
                !safeRead(holder, head, sizeof(head)) || head[0] != at(kHolderVtable))
                continue;
            void* processor = head[kHolderToProcessor / 8];
            const uintptr_t type = processor ? classOf(processor) : 0;
            if (!type)
                continue;
            bool supported = false;
            for (int kind = 0; kind < kDeviceKinds; ++kind) {
                if (g_deviceKind[kind].installed && type == g_deviceKind[kind].vtable) {
                    processors[found] = processor;
                    kinds[found] = kind;
                    ++found;
                    supported = true;
                    break;
                }
            }
            foreign |= !supported;
        }
    }
    foreign &= !found;
    return found;
}

void refreshKit(KitUnit& unit, bool resolveLinks) {
    // The caller has just verified the class of unit.object.
    if (!resolveLinks && !unit.count)
        return;
    using FnLatency = i32 (*)(void*);
    i32 late = reinterpret_cast<FnLatency>(at(kUnitLatency))(unit.object);
    if (late == std::numeric_limits<i32>::min())
        late = unit.latency;
    late = std::max(0, std::min(late, 1 << 22));

    if (resolveLinks) {
        void* processors[8]{};
        int kinds[8]{};
        const int found = findKitProcessors(unit.object, processors, kinds, unit.foreign);
        for (int i = 0; i < unit.count;) {
            bool still = false;
            for (int j = 0; j < found; ++j)
                still |= unit.links[i].processor == processors[j] &&
                         unit.links[i].record->type == static_cast<u32>(kLiveDevice + kinds[j]);
            if (still) {
                ++i;
                continue;
            }
            KitLink old = unit.links[i];
            g_table->drop(old.processor, old.record);
            storeShared(&old.record->latency, 0);
            restRecord(old.record);
            unit.links[i] = unit.links[--unit.count];
        }
        for (int j = 0; j < found && unit.count < 8; ++j) {
            bool known = false;
            for (int i = 0; i < unit.count; ++i)
                known |= unit.links[i].processor == processors[j];
            if (known)
                continue;
            auto* record = static_cast<DeviceRecord*>(newRecord(kLiveDevice + kinds[j]));
            if (!record)
                continue;
            storeShared(&record->latency, late);
            if (!tableConnect(processors[j], record)) {
                restRecord(record);
                continue;
            }
            unit.links[unit.count++] = {processors[j], record, false};
            logLine("linked built-in %s processor %p", g_deviceKind[kinds[j]].label, processors[j]);
        }
    }

    unit.latency = late;
    for (int i = 0; i < unit.count; ++i) {
        DeviceRecord* record = unit.links[i].record;
        if (loadShared(&record->latency) != late)
            storeShared(&record->latency, late);
        if (!unit.links[i].announced && loadShared(&record->runs)) {
            unit.links[i].announced = true;
            logLine("correcting built-in %s processor %p at %d samples",
                    g_deviceKind[record->type - kLiveDevice].label, unit.links[i].processor, late);
        }
    }
}

void writeStatus() {
    if (!g_dataDir[0])
        return;
    char path[1200], temporary[1200];
    std::snprintf(path, sizeof(path), "%s/status.txt", g_dataDir);
    std::snprintf(temporary, sizeof(temporary), "%s/status.tmp", g_dataDir);
    static char* s_written = nullptr;
    char* text = nullptr;
    size_t length = 0;
    FILE* file = open_memstream(&text, &length);
    if (!file)
        return;
    std::fprintf(file,
                 "PDC Align %s\nTarget: %s\n\n"
                 "VST3 hook: %s\nVST2 hook: %s\nUnit hook: %s\nBuilt-in devices: %s\n\n"
                 "Latency before   Device\n(samples)\n",
                 kVersion, kTarget,
                 g_vst3Installed ? "installed" : (g_enabledVst3 ? "FAILED" : "disabled"),
                 g_vst2Installed ? "installed" : (g_enabledVst2 ? "FAILED" : "disabled"),
                 g_unitInstalled ? "installed" : "FAILED",
                 !g_enabledDevices ? "disabled" :
                 (g_kitInstalled && g_devicesInstalled ? "transport installed" : "FAILED / partial, see log"));
    int pending = 0;
    for (int i = 0; i < s_unitCount; ++i) {
        const Unit& unit = s_units[i];
        if (!unit.record) {
            ++pending;
            continue;
        }
        std::fprintf(file, "%9d        %s wrapper %p   %s\n",
                     unit.latency, unit.record->type == kVst3 ? "VST3" : "VST2",
                     unit.wrapper,
                     !unit.latency ? "nothing to correct" :
                     unit.ran ? "corrected" : "ready, waiting for sound");
    }
    for (int i = 0; i < s_kitUnitCount; ++i) {
        const KitUnit& unit = s_kitUnits[i];
        for (int j = 0; j < unit.count; ++j) {
            const DeviceRecord* record = unit.links[j].record;
            std::fprintf(file, "%9d        %s (built-in)   %s\n", unit.latency,
                         g_deviceKind[record->type - kLiveDevice].label,
                         !unit.latency ? "nothing to correct" :
                         loadShared(&record->runs) ? "transport corrected" : "ready, waiting for sound");
        }
    }
    std::fprintf(file, "\nPlugin units not yet linked: %d\n", pending);
    if (std::fclose(file) || !text) {
        std::free(text);
        return;
    }
    // Most calls find nothing new; leave the disk alone then.
    if (s_written && !std::strcmp(s_written, text)) {
        std::free(text);
        return;
    }
    bool saved = false;
    if ((file = std::fopen(temporary, "w"))) {
        const bool complete = std::fwrite(text, 1, length, file) == length;
        saved = !std::fclose(file) && complete && !std::rename(temporary, path);
    }
    std::free(s_written);
    s_written = saved ? text : nullptr;
    if (!saved)
        std::free(text);
}

void checkAll() {
    for (int i = 0; i < s_unitCount; ++i) {
        Unit& unit = s_units[i];
        if (classOf(unit.object) != kUnitVtable) {
            forgetUnit(unit);
            --i;
            continue;
        }
        const bool settling = s_ticks - unit.born <= kSettleTicks;
        const bool turn = (s_ticks + i) % kLinkTicks == 0;
        // Only the exhaustive pointer scan is rationed for a unit that has no
        // link; a linked unit must always be allowed to confirm its link.
        const bool scan = settling ? turn : (s_ticks + i) % kIdleTicks == 0;
        refresh(unit, settling || turn || (!unit.record && scan), unit.record || scan);
    }
    for (int i = 0; i < s_kitUnitCount; ++i) {
        KitUnit& unit = s_kitUnits[i];
        if (classOf(unit.object) != unit.type) {
            forgetKitUnit(unit);
            --i;
            continue;
        }
        const int every = s_ticks - unit.born <= kSettleTicks ? 1 :
                          unit.foreign ? kIdleTicks : kLinkTicks;
        refreshKit(unit, (s_ticks + i) % every == 0);
    }
}

void timerTick() {
    Lock lock;
    ++s_ticks;
    checkAll();
    if (s_ticks == 1)
        logLine("main-queue timer runs");
    if (s_ticks % 33 == 0) {
        // Periodic output also reflects the transition from ready to corrected.
        writeStatus();
    }
}

void startTimer() {
    if (s_timer || !pthread_main_np())
        return;
    s_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                     dispatch_get_main_queue());
    if (!s_timer)
        return;
    dispatch_source_set_timer(s_timer, dispatch_time(DISPATCH_TIME_NOW, 0),
                              30ull * NSEC_PER_MSEC, 5ull * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(s_timer, ^{ timerTick(); });
    dispatch_resume(s_timer);
}

using FnUnit = u64 (*)(void*, void*, void*, void*, void*, void*, void*, void*);
FnUnit s_originalConnect = nullptr;
FnUnit s_originalDisconnect = nullptr;

void added(void* object) {
    Lock lock;
    startTimer();
    if (Unit* known = findUnit(object))
        forgetUnit(*known);
    if (!makeRoom(s_units, s_unitCount, s_unitCapacity))
        return;
    Unit& unit = s_units[s_unitCount++];
    unit = Unit{};
    unit.object = object;
    unit.born = s_ticks;
    if (classOf(object) == kUnitVtable)
        refresh(unit, true, true);
}

void removed(void* object) {
    Lock lock;
    if (Unit* unit = findUnit(object))
        forgetUnit(*unit);
}

u64 attach(void* object, void* a1, void* a2, void* a3,
           void* a4, void* a5, void* a6, void* a7) {
    const u64 result = s_originalConnect(object, a1, a2, a3, a4, a5, a6, a7);
    added(object);
    return result;
}

u64 detach(void* object, void* a1, void* a2, void* a3,
           void* a4, void* a5, void* a6, void* a7) {
    removed(object);
    return s_originalDisconnect(object, a1, a2, a3, a4, a5, a6, a7);
}

struct KitUnitClass {
    uintptr_t vtable, connect, disconnect;
    FnUnit originalConnect = nullptr, originalDisconnect = nullptr;
};

KitUnitClass g_kitClasses[] = {
    {kKitUnitVtable, 0x102b8ca90, 0x102b8cc14},
    {kAutoPanUnitVtable, 0x102b05ab4, 0x102b05ae8},
    {kAutoFilterUnitVtable, 0x102b00a20, 0x102b00a68},
    {kAutoShiftUnitVtable, 0x102b3d95c, 0x102b3d9c4},
    {kPhaserUnitVtable, 0x102e6ff24, 0x102e6ffb0},
};
constexpr int kKitClassCount = sizeof(g_kitClasses) / sizeof(g_kitClasses[0]);

void addedKit(void* object) {
    Lock lock;
    startTimer();
    if (KitUnit* known = findKitUnit(object))
        forgetKitUnit(*known);
    if (!makeRoom(s_kitUnits, s_kitUnitCount, s_kitUnitCapacity))
        return;
    KitUnit& unit = s_kitUnits[s_kitUnitCount++];
    unit = KitUnit{};
    unit.object = object;
    unit.type = classOf(object);
    unit.born = s_ticks;
    refreshKit(unit, true);
}

void removedKit(void* object) {
    Lock lock;
    if (KitUnit* unit = findKitUnit(object))
        forgetKitUnit(*unit);
}

template<int Unit>
u64 attachKit(void* object, void* a1, void* a2, void* a3,
              void* a4, void* a5, void* a6, void* a7) {
    const u64 result = g_kitClasses[Unit].originalConnect(object, a1, a2, a3, a4, a5, a6, a7);
    addedKit(object);
    return result;
}

template<int Unit>
u64 detachKit(void* object, void* a1, void* a2, void* a3,
              void* a4, void* a5, void* a6, void* a7) {
    removedKit(object);
    return g_kitClasses[Unit].originalDisconnect(object, a1, a2, a3, a4, a5, a6, a7);
}

// A separate trampoline per vtable preserves the correct original even if a
// derived unit object has a different runtime vtable.
FnUnit s_kitConnectHooks[kKitClassCount] = {
    attachKit<0>, attachKit<1>, attachKit<2>, attachKit<3>, attachKit<4>
};
FnUnit s_kitDisconnectHooks[kKitClassCount] = {
    detachKit<0>, detachKit<1>, detachKit<2>, detachKit<3>, detachKit<4>
};

// Audio-side block hooks.
using FnBlock = void (*)(void*, void*, void*, void*);
FnBlock s_vst3Block = nullptr;
FnBlock s_vst2Block = nullptr;
using FnBlockLength = i32 (*)();

template<class T>
struct FormatOf;

template<>
struct FormatOf<Vst3Time> {
    static constexpr u32 type = kVst3;
    static constexpr uintptr_t provider = kVst3Provider;
    static constexpr uintptr_t araPosition = kVst3AraPosition;
};

template<>
struct FormatOf<Vst2Time> {
    static constexpr u32 type = kVst2;
    static constexpr uintptr_t provider = kVst2Provider;
    static constexpr uintptr_t araPosition = 0;
};

template<class T>
inline void processBlock(void* plugin, void* second, void* third, void* fourth,
                         FnBlock live) {
    using Entry = MacSlice<T>;
    auto* record = static_cast<PluginRecord<T>*>(lookup(plugin));
    if (!record || record->type != FormatOf<T>::type)
        return live(plugin, second, third, fourth);

    u8* provider = static_cast<u8*>(plugin) + FormatOf<T>::provider;
    T& current = valueAt<T>(provider, kProviderCurrent);
    Entry* list = reinterpret_cast<Entry*>(provider + kProviderCurrent + sizeof(T));
    i32& count = valueAt<i32>(provider,
        kProviderCurrent + sizeof(T) + 128 * sizeof(Entry));
    i64& index = valueAt<i64>(provider, 0x10);
    u8& used = valueAt<u8>(provider, 0x0a);

    const u32 generation = loadShared(&record->generation);
    if (generation != record->seen) {
        record->seen = generation;
        record->line.clear();
    }
    const int number = count;
    if (!valueAt<u8>(provider, 8) || used || index != 0 ||
        number < 1 || number > 128)
        return live(plugin, second, third, fourth);

    record->line.record(list, number);
    const i32 late = loadShared(&record->latency);
    if (late <= 0)
        return live(plugin, second, third, fourth);

    if constexpr (FormatOf<T>::araPosition != 0) {
        if (double* ownPosition = valueAt<double*>(plugin, FormatOf<T>::araPosition)) {
            if (*ownPosition < 1.7e308)
                return live(plugin, second, third, fourth);
        }
    }

    const i32 blockLength = reinterpret_cast<FnBlockLength>(at(kBlockLength))();
    if (blockLength <= 0)
        return live(plugin, second, third, fourth);

    const int delayedCount = record->line.read(record->out, list[0].time,
                                                blockLength, late);
    if (delayedCount < 1 || delayedCount > 128)
        return live(plugin, second, third, fourth);
    const int most = std::max(number, delayedCount);
    for (int i = 0; i < most; ++i)
        record->saved[i] = list[i];

    for (int i = 0; i < delayedCount; ++i) {
        const i64 leading = list[i].leading;
        list[i] = record->out[i];
        list[i].leading = leading;
    }
    count = delayedCount;
    current = list[0].info;
    __atomic_fetch_add(&record->runs, 1u, __ATOMIC_RELEASE);

    live(plugin, second, third, fourth);

    for (int i = 0; i < most; ++i)
        list[i] = record->saved[i];
    count = number;
    index = used ? number - 1 : 0;
    current = list[index].info;
}

void blockVst3(void* plugin, void* second, void* third, void* fourth) {
    processBlock<Vst3Time>(plugin, second, third, fourth, s_vst3Block);
}

void blockVst2(void* plugin, void* second, void* third, void* fourth) {
    processBlock<Vst2Time>(plugin, second, third, fourth, s_vst2Block);
}

// Synchronized stock devices. Live's own callbacks still do all DSP state
// changes; only the moment and the scheduler time record shown to them change.
using FnClockRead = u8* (*)(void*);

u8* deviceClock(void* device) {
    void* scheduler = valueAt<void*>(device, kProcessorScheduler);
    return scheduler ? reinterpret_cast<FnClockRead>(at(kClockRead))(scheduler) : nullptr;
}

i64 deviceLead(void* device) {
    u8* scheduler = valueAt<u8*>(device, kProcessorScheduler);
    if (!scheduler)
        return 0;
    if (u8* parent = valueAt<u8*>(scheduler, kSchedulerParent))
        scheduler = parent;
    u8* domain = valueAt<u8*>(scheduler, kSchedulerDomain);
    // OEngineDomain sets state 3 only around Live's per-sample callback.
    return domain && valueAt<i32>(domain, 0x38) == 3;
}

void keepClock(ClockCopy& copy, const u8* clock) {
    for (uintptr_t i = 0; i < kClockSize; i += 8)
        valueAt<u64>(copy.bytes, i) = valueAt<u64>(const_cast<u8*>(clock), i);
}

void setDeviceClock(ClockCopy& clock, i64 songTime) {
    u8* bytes = clock.bytes;
    [[maybe_unused]] const i64 step = songTime - valueAt<i64>(bytes, kClockTime);
    constexpr double wholeCycles = 40320;
    double position = valueAt<double>(bytes, kClockBeatsPerSample) *
                          static_cast<double>(songTime - valueAt<i64>(bytes, kClockAnchorTime)) +
                      valueAt<double>(bytes, kClockAnchorPosition);
    if (position < 0)
        position -= std::floor(position / wholeCycles) * wholeCycles;
    valueAt<i64>(bytes, kClockTime) = songTime;
    valueAt<double>(bytes, kClockFreePosition) = position;
    if (valueAt<u8>(bytes, kClockPlaying)) {
        valueAt<double>(bytes, kClockPosition) = position;
        valueAt<double>(bytes, kClockPositionCopy) = position;
        if constexpr (kClockPositionSamples != 0) {
            valueAt<double>(bytes, kClockPositionSamples) += static_cast<double>(step);
        }
    }
}

void withDeviceClock(void* device, FnObj live, ClockCopy& clock) {
    i32 valid = 1;
    u8* real = valueAt<u8*>(device, kProcessorScheduler);
    alignas(16) u8 show[0x480]{};
    valueAt<u8*>(show, kSchedulerTime) = clock.bytes;
    valueAt<u8*>(show, kSchedulerTime + 8) = clock.bytes;
    valueAt<i32*>(show, kSchedulerValid) = &valid;
    valueAt<u8*>(device, kProcessorScheduler) = show;
    live(device);
    valueAt<u8*>(device, kProcessorScheduler) = real;
}

template<int Kind>
DeviceRecord* deviceRecord(void* device) {
    auto* record = static_cast<DeviceRecord*>(lookup(device));
    return record && record->type == static_cast<u32>(kLiveDevice + Kind) ? record : nullptr;
}

template<int Kind>
bool beginDevice(DeviceRecord* record, const u8* clock, i64 now) {
    const u32 generation = loadShared(&record->generation);
    if (record->have && generation == record->seen && now >= record->last &&
        valueAt<u32>(const_cast<u8*>(clock), 0) == valueAt<u32>(record->known.bytes, 0))
        return false;
    record->seen = generation;
    record->have = true;
    record->first = true;
    record->late = 0;
    record->last = now;
    record->firstMoment = record->nextFree;
    keepClock(record->known, clock);
    return true;
}

template<int Kind>
void replayDeviceMoments(DeviceRecord* record, void* device, i64 now) {
    DeviceKind& kind = g_deviceKind[Kind];
    while (record->firstMoment != record->nextFree &&
           record->moments[record->firstMoment & 511].time + record->late <= now) {
        Moment& moment = record->moments[record->firstMoment & 511];
        ClockCopy clock = moment.clock;
        const u32 action = moment.action;
        record->known = moment.clock;
        ++record->firstMoment;
        FnObj live = action == 0 ? kind.originalJump :
                     action == 1 ? kind.originalTempo : kind.originalTransport;
        withDeviceClock(device, live, clock);
    }
}

template<int Kind>
void serviceDevice(DeviceRecord* record, void* device) {
    DeviceKind& kind = g_deviceKind[Kind];
    const u8* clock = deviceClock(device);
    if (!clock)
        return;
    const i64 now = valueAt<i64>(const_cast<u8*>(clock), kClockTime) - deviceLead(device);
    const bool fresh = beginDevice<Kind>(record, clock, now);
    const i32 late = std::max(0, loadShared(&record->latency));
    const bool changed = late != record->late;
    record->last = now;
    record->late = late;
    replayDeviceMoments<Kind>(record, device, now);

    if (fresh || record->first || changed) {
        ClockCopy delayed = record->known;
        setDeviceClock(delayed, now - late);
        if (fresh) {
            // ProvideInitialTimeInfo uses this same tempo -> playing -> jump order.
            withDeviceClock(device, kind.originalTempo, delayed);
            withDeviceClock(device, kind.originalTransport, delayed);
        }
        withDeviceClock(device, kind.originalJump, delayed);
        record->first = false;
        if (late > 0)
            __atomic_fetch_add(&record->runs, 1u, __ATOMIC_RELEASE);
    }
}

template<int Kind, int Action>
void deviceMoment(void* device) {
    DeviceKind& kind = g_deviceKind[Kind];
    FnObj live = Action == 0 ? kind.originalJump :
                 Action == 1 ? kind.originalTempo : kind.originalTransport;
    DeviceRecord* record = deviceRecord<Kind>(device);
    if (!record)
        return live(device);
    const u8* clock = deviceClock(device);
    if (!clock)
        return live(device);
    const i64 now = valueAt<i64>(const_cast<u8*>(clock), kClockTime);
    if (beginDevice<Kind>(record, clock, now))
        return live(device);
    if (record->late <= 0 && loadShared(&record->latency) <= 0) {
        keepClock(record->known, clock);
        return live(device);
    }
    if (record->nextFree - record->firstMoment == 512) {
        // Never overwrite an undelivered event. This is only a queue-overflow
        // fallback for a tempo ramp longer than 512 events behind the audio.
        Moment& oldest = record->moments[record->firstMoment & 511];
        ClockCopy copy = oldest.clock;
        FnObj oldestLive = oldest.action == 0 ? kind.originalJump :
                           oldest.action == 1 ? kind.originalTempo : kind.originalTransport;
        record->known = oldest.clock;
        ++record->firstMoment;
        withDeviceClock(device, oldestLive, copy);
    }
    Moment& moment = record->moments[record->nextFree & 511];
    moment.time = now;
    moment.action = Action;
    keepClock(moment.clock, clock);
    ++record->nextFree;
}

template<int Kind>
void deviceSample(void* device) {
    DeviceRecord* record = deviceRecord<Kind>(device);
    if (record) {
        const i32 late = loadShared(&record->latency);
        if (!record->have || late != record->late || record->firstMoment != record->nextFree)
            serviceDevice<Kind>(record, device);
    }
    g_deviceKind[Kind].originalProcess(device);
}

template<int Kind>
void deviceInit(void* device, void* scheduler) {
    g_deviceKind[Kind].originalInit(device, scheduler);
    if (DeviceRecord* record = deviceRecord<Kind>(device)) {
        record->have = false;
        record->first = true;
        record->late = 0;
        record->firstMoment = record->nextFree = 0;
    }
}

bool installUnitHook() {
    s_originalConnect = reinterpret_cast<FnUnit>(at(kUnitConnect));
    s_originalDisconnect = reinterpret_cast<FnUnit>(at(kUnitDisconnect));
    const bool disconnect = swapPointer(at(kUnitVtable + 8 * kDisconnectSlot),
                                        at(kUnitDisconnect),
                                        reinterpret_cast<void*>(detach),
                                        "unit disconnect");
    const bool connect = disconnect && swapPointer(at(kUnitVtable + 8 * kConnectSlot),
                                                   at(kUnitConnect),
                                                   reinterpret_cast<void*>(attach),
                                                   "unit connect");
    if (!connect && disconnect) {
        // Restore the first entry if the pair could not be installed.
        swapPointer(at(kUnitVtable + 8 * kDisconnectSlot),
                    reinterpret_cast<void*>(detach),
                    at(kUnitDisconnect), "restore unit disconnect");
    }
    return connect;
}

bool installKitUnitHook() {
    for (int i = 0; i < kKitClassCount; ++i) {
        KitUnitClass& item = g_kitClasses[i];
        void *connect = nullptr, *disconnect = nullptr;
        if (!safeRead(at(item.vtable + 8 * kConnectSlot), &connect, sizeof(connect)) ||
            !safeRead(at(item.vtable + 8 * kDisconnectSlot), &disconnect, sizeof(disconnect)) ||
            connect != at(item.connect) || disconnect != at(item.disconnect)) {
            logLine("validation failed for built-in unit class %d", i);
            return false;
        }
        item.originalConnect = reinterpret_cast<FnUnit>(connect);
        item.originalDisconnect = reinterpret_cast<FnUnit>(disconnect);
    }
    bool connected[kKitClassCount]{}, disconnected[kKitClassCount]{};
    for (int i = 0; i < kKitClassCount; ++i) {
        KitUnitClass& item = g_kitClasses[i];
        disconnected[i] = swapPointer(at(item.vtable + 8 * kDisconnectSlot),
                                      at(item.disconnect), reinterpret_cast<void*>(s_kitDisconnectHooks[i]),
                                      "built-in unit disconnect");
        connected[i] = disconnected[i] && swapPointer(at(item.vtable + 8 * kConnectSlot),
                                                      at(item.connect), reinterpret_cast<void*>(s_kitConnectHooks[i]),
                                                      "built-in unit connect");
        if (!connected[i]) {
            for (int j = 0; j <= i; ++j) {
                KitUnitClass& rollback = g_kitClasses[j];
                if (connected[j])
                    swapPointer(at(rollback.vtable + 8 * kConnectSlot), reinterpret_cast<void*>(s_kitConnectHooks[j]),
                                at(rollback.connect), "restore built-in unit connect");
                if (disconnected[j])
                    swapPointer(at(rollback.vtable + 8 * kDisconnectSlot), reinterpret_cast<void*>(s_kitDisconnectHooks[j]),
                                at(rollback.disconnect), "restore built-in unit disconnect");
            }
            return false;
        }
    }
    return true;
}

template<int Kind>
bool installDevice() {
    DeviceKind& kind = g_deviceKind[Kind];
    struct Entry {
        uintptr_t where, expected;
        void* replacement;
        const char* name;
    };
    const Entry entries[] = {
        {kind.processGot, kind.process, reinterpret_cast<void*>(deviceSample<Kind>), "device process"},
        {kind.initGot, kind.init, reinterpret_cast<void*>(deviceInit<Kind>), "device init"},
        {kind.jumpGot, kind.jump, reinterpret_cast<void*>(deviceMoment<Kind, 0>), "device jump"},
        {kind.tempoGot, kind.tempo, reinterpret_cast<void*>(deviceMoment<Kind, 1>), "device tempo"},
        {kind.transportGot, kind.transport, reinterpret_cast<void*>(deviceMoment<Kind, 2>), "device transport"},
    };
    void* originals[5]{};
    for (int i = 0; i < 5; ++i) {
        if (!safeRead(at(entries[i].where), &originals[i], sizeof(originals[i])) ||
            originals[i] != at(entries[i].expected)) {
            logLine("validation failed for %s (%s)", kind.label, entries[i].name);
            return false;
        }
    }
    kind.originalProcess = reinterpret_cast<FnObj>(originals[0]);
    kind.originalInit = reinterpret_cast<FnInit>(originals[1]);
    kind.originalJump = reinterpret_cast<FnObj>(originals[2]);
    kind.originalTempo = reinterpret_cast<FnObj>(originals[3]);
    kind.originalTransport = reinterpret_cast<FnObj>(originals[4]);
    for (int i = 0; i < 5; ++i) {
        if (!swapPointer(at(entries[i].where), originals[i], entries[i].replacement, entries[i].name)) {
            for (int j = 0; j < i; ++j)
                swapPointer(at(entries[j].where), entries[j].replacement, originals[j], "restore device callback");
            return false;
        }
    }
    kind.installed = true;
    logLine("installed built-in transport hooks: %s", kind.label);
    return true;
}

bool installDeviceHooks() {
    const bool installed[] = {
        installDevice<0>(), installDevice<1>(), installDevice<2>(), installDevice<3>(),
        installDevice<4>(), installDevice<5>(), installDevice<6>(), installDevice<7>(),
    };
    bool all = true;
    for (bool value : installed)
        all &= value;
    return all;
}

bool installPluginHooks() {
    if (g_enabledVst3) {
        s_vst3Block = reinterpret_cast<FnBlock>(at(kVst3Process));
        g_vst3Installed = swapPointer(at(kVst3Vtable + 8 * kProcessSlot),
                                      at(kVst3Process),
                                      reinterpret_cast<void*>(blockVst3),
                                      "VST3 process");
    }
    if (g_enabledVst2) {
        s_vst2Block = reinterpret_cast<FnBlock>(at(kVst2Process));
        g_vst2Installed = swapPointer(at(kVst2Vtable + 8 * kProcessSlot),
                                      at(kVst2Process),
                                      reinterpret_cast<void*>(blockVst2),
                                      "VST2 process");
    }
    return (!g_enabledVst3 || g_vst3Installed) &&
           (!g_enabledVst2 || g_vst2Installed);
}

void initialize() {
    if (isHelperProcess())
        return;
    makeDirectories();
    logLine("starting %s for %s", kVersion, kTarget);
    loadSettings();
    if (!validateImage())
        return;
    keepFromChildren();

    // No audio-side hook is useful without its per-unit latency record. Install
    // the unit pair first, then the format hooks; all failures fail closed.
    g_unitInstalled = installUnitHook();
    if (!g_unitInstalled) {
        logLine("unit hook installation failed; VST hooks were not installed");
        writeStatus();
        return;
    }
    const bool plugins = installPluginHooks();
    if (g_enabledDevices) {
        g_devicesInstalled = installDeviceHooks();
        g_kitInstalled = installKitUnitHook();
    }
    logLine("unit hook: yes; VST3: %s; VST2: %s; built-ins: %s",
            g_enabledVst3 ? (g_vst3Installed ? "yes" : "FAILED") : "disabled",
            g_enabledVst2 ? (g_vst2Installed ? "yes" : "FAILED") : "disabled",
            !g_enabledDevices ? "disabled" :
            (g_devicesInstalled && g_kitInstalled ? "transport yes" : "FAILED / partial"));
    if (!plugins)
        logLine("one or more VST hooks failed; unaffected formats remain usable");
    if (g_enabledDevices && (!g_devicesInstalled || !g_kitInstalled))
        logLine("built-in transport initialization incomplete; unlinked processors pass through unchanged");
    writeStatus();
    dispatch_async(dispatch_get_main_queue(), ^{
        startTimer();
        Lock lock;
        writeStatus();
    });
}

} // namespace

__attribute__((constructor))
static void pdcAlignInitialize() {
    initialize();
}
