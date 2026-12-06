#ifndef _src_tracer_tracer_h
#define _src_tracer_tracer_h

#include "../shared/api.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

class ProfileBuffer;

struct FnSym
{
    uint64_t addr;
    uint32_t nameId;
    uint32_t moduleNameId;
};

struct FnEntry
{
    explicit FnEntry(uint64_t functionId) : id(functionId) {}

    uint64_t id;
    std::atomic<uint32_t> resolved{0};
    std::atomic<uint32_t> fnIndex{0};
    FnSym sym{};
    std::atomic<uint8_t> hooked{0};
};

static_assert(offsetof(FnEntry, id) == 0, "FnEntry::id offset used by ELT3 asm");
static_assert(offsetof(FnEntry, resolved) == 8, "FnEntry::resolved offset used by ELT3 asm");
static_assert(offsetof(FnEntry, fnIndex) == 12, "FnEntry::fnIndex offset");

static constexpr uint32_t kMaxOpenFrames = 2048;

struct alignas(32) OpenFrame
{
    std::atomic<uint64_t> seq{0};
    uint64_t payload{0};
    uint64_t ticks{0};
    uint64_t pad{0};
};

static_assert(sizeof(OpenFrame) == 32, "OpenFrame stride (1 << 5) used by ELT3 asm");
static_assert(offsetof(OpenFrame, seq) == 0, "OpenFrame::seq offset used by ELT3 asm");
static_assert(offsetof(OpenFrame, payload) == 8, "OpenFrame::payload offset used by ELT3 asm");
static_assert(offsetof(OpenFrame, ticks) == 16, "OpenFrame::ticks offset used by ELT3 asm");

struct alignas(64) ThreadState
{
    std::atomic<uint32_t> depth{0};
    std::atomic<uint32_t> osThreadId{0};
    std::atomic<uint32_t> inProfileWrite{0};
    uint32_t unwindPop{0};
    std::atomic<ProfileBuffer*> profile{nullptr};
    FnEntry* unwindEntry{nullptr};
    uint64_t pad[4]{};
    OpenFrame frames[kMaxOpenFrames];
};

static_assert(offsetof(ThreadState, depth) == 0, "ThreadState::depth offset used by ELT3 asm");
static_assert(offsetof(ThreadState, osThreadId) == 4, "ThreadState::osThreadId offset");
static_assert(offsetof(ThreadState, inProfileWrite) == 8, "ThreadState::inProfileWrite offset");
static_assert(offsetof(ThreadState, unwindPop) == 12, "ThreadState::unwindPop offset");
static_assert(offsetof(ThreadState, profile) == 16, "ThreadState::profile offset");
static_assert(offsetof(ThreadState, frames) == 64, "ThreadState::frames offset used by ELT3 asm");

static_assert(alignof(FnEntry) >= 8, "FnEntry must be at least 8-byte aligned for bit-0 tagging");

#ifdef _WIN32
#define TRACER_ASM_DATA_ATTR
#define TRACER_ASM_FUNC extern "C"
#define TRACER_ASM_TLS_ATTR __declspec(thread)
#else
#define TRACER_ASM_DATA_ATTR __attribute__((used, visibility("hidden")))
#define TRACER_ASM_FUNC extern "C" __attribute__((used, visibility("hidden")))
#define TRACER_ASM_TLS_ATTR __attribute__((used, visibility("hidden"))) thread_local
#endif

extern "C"
{
    // Bit 0: profiling active; Bit 1: no invariant TSC (force ChronoNs slow path on Enter)
#ifdef _WIN32
    extern std::atomic<uint8_t> g_tracerFastFlags;
    extern __declspec(thread) ThreadState* g_tlState;
#else
    extern __attribute__((visibility("hidden"))) std::atomic<uint8_t> g_tracerFastFlags;
    extern __attribute__((visibility("hidden"))) thread_local ThreadState* g_tlState;
#endif
}

// Slow-path entry points invoked by handwritten ELT3 assembly stubs
TRACER_ASM_FUNC void TracerOnEnterSlow(FnEntry* e);
TRACER_ASM_FUNC void TracerOnExitSlow(FnEntry* e);
TRACER_ASM_FUNC void TracerOnTailcallSlow(FnEntry* e);

#ifdef _WIN32
#define TRACER_NOINLINE_DECL __declspec(noinline)
#else
#define TRACER_NOINLINE_DECL __attribute__((noinline))
#endif

// Profiler-provided symbol resolver (called only on first execution of an unresolved FnEntry)
TRACER_NOINLINE_DECL const FnSym& ProfilerResolveEntrySlow(FnEntry* e);
TRACER_NOINLINE_DECL FnEntry* ProfilerFindHookedFunction(uint64_t functionId);

// Event & open-frame operations used by CorProfiler callbacks
void RecordNonFrameEvent(EventType type, uint64_t a = 0, uint64_t b = 0, uint32_t nameId = 0, uint32_t sourceId = 0);
void RecordUnmanagedToManaged(FnEntry* e);
void RecordManagedToUnmanaged(FnEntry* e);
void TracerOnExceptionUnwindEnter(uint64_t functionId);
void TracerOnExceptionUnwindLeave();
FnEntry* TracerTopManagedFunction();

uint32_t InternString(std::string_view s);

bool ProfilerSetObjectTracking(bool enabled);
bool ProfilerObjectTracking();
uint32_t ProfilerThreadNameId(uint32_t osThreadId);

#endif
