#include "tracer.h"
#include "clock.h"
#include "profile_buffer.h"
#include "profile_writer.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <intrin.h>
#include <windows.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#ifdef __x86_64__
#include <immintrin.h>
#endif
#if defined(__linux__) && defined(__has_include)
#if __has_include(<linux/membarrier.h>)
#include <linux/membarrier.h>
#endif
#endif
#ifndef MEMBARRIER_CMD_PRIVATE_EXPEDITED
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED (1 << 3)
#endif
#ifndef MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#endif
#endif

static_assert(sizeof(std::atomic<uint8_t>) == 1, "g_tracerFastFlags must be 1 byte for ELT3 asm");
static_assert(std::atomic<uint8_t>::is_always_lock_free, "g_tracerFastFlags must be lock-free");

extern "C"
{
    TRACER_ASM_DATA_ATTR std::atomic<uint8_t> g_tracerFastFlags{g_useTsc ? uint8_t{0} : uint8_t{2}};
    TRACER_ASM_TLS_ATTR ThreadState* g_tlState = nullptr;
}

static inline void CpuPause()
{
#if defined(_WIN32) || defined(__x86_64__)
    _mm_pause();
#endif
}

static bool InitAsymmetricBarrier()
{
#ifdef _WIN32
    return true;
#elif defined(__linux__) && defined(SYS_membarrier)
    return syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
#else
    return false;
#endif
}

static const bool g_hasAsymmetricBarrier = InitAsymmetricBarrier();

#ifdef _WIN32
#define TRACER_NOINLINE __declspec(noinline)
#else
#define TRACER_NOINLINE __attribute__((noinline))
#endif

static inline void AsymmetricWriterFence()
{
    if (g_hasAsymmetricBarrier) [[likely]]
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    else
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
}

static void AsymmetricHeavyBarrier()
{
#ifdef _WIN32
    FlushProcessWriteBuffers();
#elif defined(__linux__) && defined(SYS_membarrier)
    if (g_hasAsymmetricBarrier)
    {
        syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0);
    }
#endif
}

static uint32_t QueryOsThreadId()
{
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return static_cast<uint32_t>(syscall(SYS_gettid));
#endif
}

static constexpr uint32_t kStateChunk = 256;
static constexpr uint32_t kStateChunks = 1024;

static std::mutex g_statesMutex;
static std::atomic<uint32_t> g_stateCount{0};
static std::atomic<ThreadState**> g_stateChunks[kStateChunks]{};
static std::vector<ThreadState*> g_freeStates;

static void RegisterThreadStateLocked(ThreadState* state)
{
    uint32_t idx = g_stateCount.load(std::memory_order_relaxed);
    if (idx >= kStateChunk * kStateChunks)
    {
        return;
    }
    ThreadState** chunk = g_stateChunks[idx / kStateChunk].load(std::memory_order_relaxed);
    if (chunk == nullptr)
    {
        chunk = new ThreadState*[kStateChunk]{};
        g_stateChunks[idx / kStateChunk].store(chunk, std::memory_order_release);
    }
    chunk[idx % kStateChunk] = state;
    g_stateCount.store(idx + 1, std::memory_order_release);
}

static inline ThreadState* GetRegisteredThreadState(uint32_t idx)
{
    ThreadState** chunk = g_stateChunks[idx / kStateChunk].load(std::memory_order_acquire);
    return chunk != nullptr ? chunk[idx % kStateChunk] : nullptr;
}

static void ReleaseThreadState(ThreadState* state)
{
    state->depth.store(0, std::memory_order_release);
    state->osThreadId.store(0, std::memory_order_release);
    state->unwindPop = 0;
    state->unwindEntry = nullptr;

    std::lock_guard<std::mutex> lock(g_statesMutex);
    g_freeStates.push_back(state);
}

struct ThreadStateGuard
{
    bool armed = false;

    ~ThreadStateGuard()
    {
        if (g_tlState != nullptr)
        {
            ReleaseThreadState(g_tlState);
            g_tlState = nullptr;
        }
    }
};

static thread_local ThreadStateGuard tl_stateGuard;

static TRACER_NOINLINE ThreadState* AcquireThreadStateSlow()
{
    uint32_t tid = QueryOsThreadId();
    ThreadState* state = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_statesMutex);
        if (!g_freeStates.empty())
        {
            state = g_freeStates.back();
            g_freeStates.pop_back();
        }
        else
        {
            state = new ThreadState();
            RegisterThreadStateLocked(state);
        }
    }
    state->depth.store(0, std::memory_order_relaxed);
    state->unwindPop = 0;
    state->unwindEntry = nullptr;
    state->osThreadId.store(tid, std::memory_order_release);
    tl_stateGuard.armed = true;
    g_tlState = state;
    return state;
}

static inline ThreadState* EnsureThreadState()
{
    ThreadState* state = g_tlState;
    if (state == nullptr) [[unlikely]]
    {
        return AcquireThreadStateSlow();
    }
    return state;
}

static inline void PushOpenFrame(ThreadState* state, uint64_t payload, uint64_t ticks)
{
    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d < kMaxOpenFrames)
    {
        OpenFrame& slot = state->frames[d];
        uint64_t s = slot.seq.load(std::memory_order_relaxed);
        slot.seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.payload = payload;
        slot.ticks = ticks;
        slot.seq.store(s + 2, std::memory_order_release);
    }
    state->depth.store(d + 1, std::memory_order_release);
}

static inline void PopOpenFrame(ThreadState* state)
{
    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d > 0)
    {
        state->depth.store(d - 1, std::memory_order_release);
    }
}

static void PopUnmanagedToManagedFrame(ThreadState* state, uint64_t functionId)
{
    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d == 0)
    {
        return;
    }

    uint32_t visible = d < kMaxOpenFrames ? d : kMaxOpenFrames;
    if (d <= kMaxOpenFrames)
    {
        uint64_t topPayload = state->frames[d - 1].payload;
        if ((topPayload & 1ULL) != 0 && reinterpret_cast<FnEntry*>(topPayload & ~1ULL)->id == functionId)
        {
            state->depth.store(d - 1, std::memory_order_release);
            return;
        }
    }

    for (uint32_t i = visible; i-- > 0;)
    {
        uint64_t p = state->frames[i].payload;
        if ((p & 1ULL) != 0 && reinterpret_cast<FnEntry*>(p & ~1ULL)->id == functionId)
        {
            for (uint32_t j = i; j + 1 < visible; ++j)
            {
                OpenFrame& dst = state->frames[j];
                const OpenFrame& src = state->frames[j + 1];
                uint64_t s = dst.seq.load(std::memory_order_relaxed);
                dst.seq.store(s + 1, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);
                dst.payload = src.payload;
                dst.ticks = src.ticks;
                dst.seq.store(s + 2, std::memory_order_release);
            }
            state->depth.store(d - 1, std::memory_order_release);
            return;
        }
    }
}

static std::vector<ProfileBuffer*> ProfileBuffers()
{
    uint32_t count = g_stateCount.load(std::memory_order_acquire);
    std::vector<ProfileBuffer*> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        ThreadState* state = GetRegisteredThreadState(i);
        if (state == nullptr)
        {
            continue;
        }
        if (ProfileBuffer* buf = state->profile.load(std::memory_order_acquire))
        {
            out.push_back(buf);
        }
    }
    return out;
}

constexpr uint64_t kGoldenRatio64 = 0x9E3779B97F4A7C15ull;

static size_t HashCombine(size_t seed, uint64_t value)
{
    return seed ^ (std::hash<uint64_t>{}(value) + kGoldenRatio64 + (seed << 6) + (seed >> 2));
}

struct FnKeyHash
{
    size_t operator()(const FnKey& key) const
    {
        size_t hash = std::hash<uint64_t>{}(key.a);
        hash = HashCombine(hash, key.b);
        hash = HashCombine(hash, key.nameId);
        hash = HashCombine(hash, key.sourceId);
        return hash;
    }
};

class FnTable
{
public:
    // Returns 0 when the table is full.
    uint32_t Index(const FnKey& key)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_ids.find(key);
        if (it != m_ids.end())
        {
            return it->second;
        }

        uint32_t id = m_count.load(std::memory_order_relaxed) + 1;
        if (id > kChunk * kChunks)
        {
            return 0;
        }

        FnKey* chunk = m_chunks[(id - 1) / kChunk].load(std::memory_order_relaxed);
        if (chunk == nullptr)
        {
            chunk = new FnKey[kChunk];
            m_chunks[(id - 1) / kChunk].store(chunk, std::memory_order_relaxed);
        }
        chunk[(id - 1) % kChunk] = key;
        m_ids.emplace(key, id);
        m_count.store(id, std::memory_order_release);
        return id;
    }

    FnKey Get(uint32_t id) const
    {
        if (id == 0 || id > m_count.load(std::memory_order_acquire))
        {
            return FnKey{};
        }
        return m_chunks[(id - 1) / kChunk].load(std::memory_order_relaxed)[(id - 1) % kChunk];
    }

private:
    static constexpr uint32_t kChunk = 4096;
    static constexpr uint32_t kChunks = 1024;

    std::mutex m_mutex;
    std::atomic<uint32_t> m_count{0};
    std::atomic<FnKey*> m_chunks[kChunks]{};
    std::unordered_map<FnKey, uint32_t, FnKeyHash> m_ids;
};

using ThreadEvents = std::map<uint32_t, std::vector<Event>>;

class Tracer final : public ITracer
{
public:
    uint32_t Intern(std::string_view s)
    {
        if (s.empty())
        {
            return 0;
        }

        {
            std::shared_lock<std::shared_mutex> lock(m_stringMutex);
            auto it = m_stringIds.find(s);
            if (it != m_stringIds.end())
            {
                return it->second;
            }
        }

        std::unique_lock<std::shared_mutex> lock(m_stringMutex);
        auto it = m_stringIds.find(s);
        if (it != m_stringIds.end())
        {
            return it->second;
        }

        uint32_t id = m_stringCount.load(std::memory_order_relaxed) + 1;
        if (id > kStringChunk * kStringChunks)
        {
            return 0;
        }

        std::string* chunk = m_stringChunks[(id - 1) / kStringChunk].load(std::memory_order_relaxed);
        if (chunk == nullptr)
        {
            chunk = new std::string[kStringChunk];
            m_stringChunks[(id - 1) / kStringChunk].store(chunk, std::memory_order_relaxed);
        }

        std::string& stored = chunk[(id - 1) % kStringChunk];
        stored.assign(s);
        m_stringIds.emplace(std::string_view(stored), id);
        m_stringCount.store(id, std::memory_order_release);
        return id;
    }

    const char* GetString(uint32_t id) override
    {
        if (id == 0 || id > m_stringCount.load(std::memory_order_acquire))
        {
            return "";
        }
        return m_stringChunks[(id - 1) / kStringChunk].load(std::memory_order_relaxed)[(id - 1) % kStringChunk].c_str();
    }

    inline bool IsProfilingFast() const
    {
        return (g_tracerFastFlags.load(std::memory_order_relaxed) & 1u) != 0;
    }

    TRACER_NOINLINE uint32_t ResolveFnIndexSlow(FnEntry* e)
    {
        if (e->resolved.load(std::memory_order_acquire) == 0)
        {
            ProfilerResolveEntrySlow(e);
        }
        const FnSym& sym = e->sym;
        uint32_t index = m_fns.Index(FnKey{e->id, sym.addr, sym.nameId, sym.moduleNameId});
        if (index != 0)
        {
            e->fnIndex.store(index, std::memory_order_relaxed);
        }
        return index;
    }

    static TRACER_NOINLINE ProfileBuffer* AllocateProfileBufferSlow(ThreadState* state)
    {
        ProfileBuffer* buf = new ProfileBuffer();
        state->profile.store(buf, std::memory_order_release);
        return buf;
    }

    inline void RecordFunctionProfile(ThreadState* state, EventType type, FnEntry* e, uint64_t ticks)
    {
        uint32_t fn = e->fnIndex.load(std::memory_order_relaxed);
        if (fn == 0) [[unlikely]]
        {
            fn = ResolveFnIndexSlow(e);
            if (fn == 0) [[unlikely]]
            {
                return;
            }
        }

        ProfileBuffer* buf = state->profile.load(std::memory_order_relaxed);
        if (buf == nullptr) [[unlikely]]
        {
            buf = AllocateProfileBufferSlow(state);
        }

        state->inProfileWrite.store(1, std::memory_order_relaxed);
        AsymmetricWriterFence();
        if ((m_profileSession.load(std::memory_order_acquire) & 1u) != 0) [[likely]]
        {
            buf->AppendFunction(ticks, type, state->osThreadId.load(std::memory_order_relaxed), fn);
        }
        state->inProfileWrite.store(0, std::memory_order_release);
    }

    void RecordEventProfile(ThreadState* state, const Event& e)
    {
        ProfileBuffer* buf = state->profile.load(std::memory_order_relaxed);
        if (buf == nullptr) [[unlikely]]
        {
            buf = AllocateProfileBufferSlow(state);
        }

        state->inProfileWrite.store(1, std::memory_order_relaxed);
        AsymmetricWriterFence();
        if ((m_profileSession.load(std::memory_order_acquire) & 1u) != 0) [[likely]]
        {
            buf->AppendEvent(e);
        }
        state->inProfileWrite.store(0, std::memory_order_release);
    }

    ThreadEvents TakeCrashSnapshot() override
    {
        uint32_t stateCount = g_stateCount.load(std::memory_order_acquire);

        struct RawFrame
        {
            uint32_t osThreadId;
            uint64_t payload;
            uint64_t ticks;
        };

        std::vector<RawFrame> raw;
        raw.reserve(256);

        for (uint32_t idx = 0; idx < stateCount; ++idx)
        {
            ThreadState* state = GetRegisteredThreadState(idx);
            if (state == nullptr)
            {
                continue;
            }
            uint32_t tid = state->osThreadId.load(std::memory_order_acquire);
            if (tid == 0)
            {
                continue;
            }

            uint32_t d = state->depth.load(std::memory_order_acquire);
            if (d == 0)
            {
                continue;
            }

            uint32_t count = d < kMaxOpenFrames ? d : kMaxOpenFrames;
            for (uint32_t i = 0; i < count; ++i)
            {
                const OpenFrame& slot = state->frames[i];
                uint64_t payload = 0;
                uint64_t ticks = 0;
                bool ok = false;

                for (int tries = 0; tries < 64; ++tries)
                {
                    uint64_t s1 = slot.seq.load(std::memory_order_acquire);
                    if ((s1 & 1ULL) != 0)
                    {
                        CpuPause();
                        continue;
                    }
                    if (i >= state->depth.load(std::memory_order_acquire) || state->osThreadId.load(std::memory_order_acquire) != tid)
                    {
                        break;
                    }

                    payload = slot.payload;
                    ticks = slot.ticks;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    uint64_t s2 = slot.seq.load(std::memory_order_relaxed);
                    if (s1 == s2 && s1 != 0 && i < state->depth.load(std::memory_order_acquire) && state->osThreadId.load(std::memory_order_acquire) == tid)
                    {
                        ok = true;
                        break;
                    }
                }

                if (!ok)
                {
                    if (i >= state->depth.load(std::memory_order_acquire) || state->osThreadId.load(std::memory_order_acquire) != tid)
                    {
                        break;
                    }
                    continue;
                }

                raw.push_back(RawFrame{tid, payload, ticks});
            }
        }

        // Sample calibration anchor AFTER capturing all ticks so every tick <= calib.now.tsc.
        Calib calib = MakeCalib();
        ThreadEvents out;
        for (const RawFrame& frame : raw)
        {
            bool isU2M = (frame.payload & 1ULL) != 0;
            FnEntry* e = reinterpret_cast<FnEntry*>(frame.payload & ~1ULL);
            if (e == nullptr)
            {
                continue;
            }

            FnSym sym{};
            if (e->resolved.load(std::memory_order_acquire) != 0)
            {
                sym = e->sym;
            }

            auto& threadVec = out[frame.osThreadId];
            uint64_t ts = calib.ToNs(frame.ticks);
            if (!threadVec.empty() && ts <= threadVec.back().timestampNs)
            {
                ts = threadVec.back().timestampNs + 1;
            }

            Event ev{};
            ev.timestampNs = ts;
            ev.type = isU2M ? EventType::UnmanagedToManaged : EventType::FunctionEnter;
            ev.osThreadId = frame.osThreadId;
            ev.a = e->id;
            ev.b = sym.addr;
            ev.nameId = sym.nameId;
            ev.sourceId = sym.moduleNameId;
            threadVec.push_back(ev);
        }
        return out;
    }

    void StartProfiling() override
    {
        std::lock_guard<std::mutex> lock(m_controlMutex);
        if ((m_profileSession.load(std::memory_order_relaxed) & 1u) != 0)
        {
            return;
        }
        m_profileSession.fetch_add(1, std::memory_order_release);
        g_tracerFastFlags.fetch_or(1u, std::memory_order_release);
    }

    bool WriteProfile(ProfileBlockWriter write, void* context) override
    {
        if (write == nullptr)
        {
            return false;
        }

        std::shared_lock<std::shared_mutex> saving(m_saveMutex);

        std::vector<ProfileBuffer::View> views;
        for (ProfileBuffer* buf : ProfileBuffers())
        {
            ProfileBuffer::View view = buf->Freeze();
            if (!view.Empty())
            {
                views.push_back(view);
            }
        }

        Calib calib = MakeCalib();
        uint64_t endOfTraceTicks = 0;

        ProfileWriter writer(write, context);
        auto resolve = [this](uint32_t index) { return m_fns.Get(index); };
        for (const ProfileBuffer::View& view : views)
        {
            view.ForEach(resolve, [&](const Event& e) {
                if (e.timestampNs > endOfTraceTicks)
                {
                    endOfTraceTicks = e.timestampNs;
                }
                writer.Add(e, calib.ToNs(e.timestampNs));
            });
            if (writer.Failed())
            {
                return false;
            }
        }

        uint32_t stringCount = m_stringCount.load(std::memory_order_acquire);
        return writer.Finish(calib.ToNs(endOfTraceTicks), stringCount, ProfilerThreadNameId, [this](uint32_t id) { return std::string_view(GetString(id)); });
    }

    void StopProfiling() override
    {
        std::lock_guard<std::mutex> lock(m_controlMutex);
        if ((m_profileSession.load(std::memory_order_relaxed) & 1u) == 0)
        {
            return;
        }

        g_tracerFastFlags.fetch_and(static_cast<uint8_t>(~1u), std::memory_order_seq_cst);
        m_profileSession.fetch_add(1, std::memory_order_seq_cst);

        std::unique_lock<std::shared_mutex> saving(m_saveMutex);
        AsymmetricHeavyBarrier();

        uint32_t stateCount = 0;
        {
            std::lock_guard<std::mutex> slock(g_statesMutex);
            stateCount = g_stateCount.load(std::memory_order_acquire);
        }

        for (uint32_t idx = 0; idx < stateCount; ++idx)
        {
            ThreadState* state = GetRegisteredThreadState(idx);
            if (state == nullptr)
            {
                continue;
            }
            uint32_t spins = 0;
            while (state->inProfileWrite.load(std::memory_order_acquire) != 0)
            {
                CpuPause();
                if (++spins >= 1000)
                {
                    std::this_thread::yield();
                    spins = 0;
                }
            }
            if (ProfileBuffer* buf = state->profile.load(std::memory_order_acquire))
            {
                buf->Clear();
            }
        }
    }

    void CustomBegin(const char* name, const char* source) override
    {
        if (!IsProfilingFast())
        {
            return;
        }
        ThreadState* state = EnsureThreadState();
        RecordEventProfile(state, Event{Ticks(), EventType::CustomBegin, state->osThreadId.load(std::memory_order_relaxed), 0, 0, Intern(name != nullptr ? name : ""), Intern(source != nullptr ? source : "")});
    }

    void CustomEnd(const char* name) override
    {
        if (!IsProfilingFast())
        {
            return;
        }
        ThreadState* state = EnsureThreadState();
        RecordEventProfile(state, Event{Ticks(), EventType::CustomEnd, state->osThreadId.load(std::memory_order_relaxed), 0, 0, Intern(name != nullptr ? name : ""), 0});
    }

    const char* GetThreadName(uint32_t osThreadId) override
    {
        return GetString(ProfilerThreadNameId(osThreadId));
    }

    bool SetObjectTracking(bool enabled) override
    {
        return ProfilerSetObjectTracking(enabled);
    }

    bool IsObjectTracking() override
    {
        return ProfilerObjectTracking();
    }

private:
    std::mutex m_controlMutex;
    std::atomic<uint64_t> m_profileSession{0};
    std::shared_mutex m_saveMutex;
    FnTable m_fns;

    static constexpr uint32_t kStringChunk = 1024;
    static constexpr uint32_t kStringChunks = 1024;

    std::shared_mutex m_stringMutex;
    std::atomic<uint32_t> m_stringCount{0};
    std::atomic<std::string*> m_stringChunks[kStringChunks]{};
    std::unordered_map<std::string_view, uint32_t> m_stringIds;
};

static Tracer g_tracer;

TRACER_ASM_FUNC void TracerOnEnterSlow(FnEntry* e)
{
    if (e->resolved.load(std::memory_order_acquire) == 0) [[unlikely]]
    {
        ProfilerResolveEntrySlow(e);
    }

    ThreadState* state = EnsureThreadState();
    uint64_t ticks = Ticks();
    PushOpenFrame(state, reinterpret_cast<uint64_t>(e), ticks);

    if (g_tracer.IsProfilingFast()) [[likely]]
    {
        g_tracer.RecordFunctionProfile(state, EventType::FunctionEnter, e, ticks);
    }
}

TRACER_ASM_FUNC void TracerOnExitSlow(FnEntry* e)
{
    ThreadState* state = EnsureThreadState();
    uint64_t ticks = Ticks();
    PopOpenFrame(state);

    if (g_tracer.IsProfilingFast()) [[likely]]
    {
        g_tracer.RecordFunctionProfile(state, EventType::FunctionExit, e, ticks);
    }
}

TRACER_ASM_FUNC void TracerOnTailcallSlow(FnEntry* e)
{
    ThreadState* state = EnsureThreadState();
    uint64_t ticks = Ticks();
    PopOpenFrame(state);

    if (g_tracer.IsProfilingFast()) [[likely]]
    {
        g_tracer.RecordFunctionProfile(state, EventType::FunctionTailcall, e, ticks);
    }
}

void RecordNonFrameEvent(EventType type, uint64_t a, uint64_t b, uint32_t nameId, uint32_t sourceId)
{
    if (!g_tracer.IsProfilingFast())
    {
        return;
    }
    ThreadState* state = EnsureThreadState();
    g_tracer.RecordEventProfile(state, Event{Ticks(), type, state->osThreadId.load(std::memory_order_relaxed), a, b, nameId, sourceId});
}

void RecordUnmanagedToManaged(FnEntry* e)
{
    if (e->resolved.load(std::memory_order_acquire) == 0)
    {
        ProfilerResolveEntrySlow(e);
    }

    ThreadState* state = EnsureThreadState();
    uint64_t ticks = Ticks();
    PushOpenFrame(state, reinterpret_cast<uint64_t>(e) | 1ULL, ticks);

    if (g_tracer.IsProfilingFast())
    {
        g_tracer.RecordFunctionProfile(state, EventType::UnmanagedToManaged, e, ticks);
    }
}

void RecordManagedToUnmanaged(FnEntry* e)
{
    ThreadState* state = EnsureThreadState();
    PopUnmanagedToManagedFrame(state, e->id);

    if (g_tracer.IsProfilingFast())
    {
        g_tracer.RecordFunctionProfile(state, EventType::ManagedToUnmanaged, e, Ticks());
    }
}

void TracerOnExceptionUnwindEnter(uint64_t functionId)
{
    ThreadState* state = g_tlState;
    if (state == nullptr)
    {
        return;
    }

    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d == 0)
    {
        state->unwindPop = 0u;
        state->unwindEntry = nullptr;
        return;
    }

    if (d <= kMaxOpenFrames)
    {
        uint64_t p = state->frames[d - 1].payload;
        if ((p & 1ULL) == 0 && reinterpret_cast<FnEntry*>(p)->id == functionId)
        {
            state->unwindPop = 1u;
            state->unwindEntry = reinterpret_cast<FnEntry*>(p);
            return;
        }
        state->unwindPop = 0u;
        state->unwindEntry = nullptr;
        return;
    }

    // Recursion exceeded kMaxOpenFrames: check if this unwinding frame is a hooked function
    // so depth unwinds cleanly back down through kMaxOpenFrames without getting permanently stuck.
    if (FnEntry* e = ProfilerFindHookedFunction(functionId))
    {
        state->unwindPop = 1u;
        state->unwindEntry = e;
    }
    else
    {
        state->unwindPop = 0u;
        state->unwindEntry = nullptr;
    }
}

void TracerOnExceptionUnwindLeave()
{
    ThreadState* state = g_tlState;
    if (state == nullptr || state->unwindPop == 0u)
    {
        return;
    }

    FnEntry* e = state->unwindEntry;
    state->unwindPop = 0u;
    state->unwindEntry = nullptr;

    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d == 0)
    {
        return;
    }

    state->depth.store(d - 1, std::memory_order_release);

    if (e != nullptr && g_tracer.IsProfilingFast())
    {
        g_tracer.RecordFunctionProfile(state, EventType::FunctionExit, e, Ticks());
    }
}

FnEntry* TracerTopManagedFunction()
{
    ThreadState* state = g_tlState;
    if (state == nullptr)
    {
        return nullptr;
    }
    uint32_t d = state->depth.load(std::memory_order_relaxed);
    if (d == 0 || d > kMaxOpenFrames)
    {
        return nullptr;
    }
    for (uint32_t i = d; i-- > 0;)
    {
        uint64_t p = state->frames[i].payload;
        if ((p & 1ULL) == 0)
        {
            return reinterpret_cast<FnEntry*>(p);
        }
    }
    return nullptr;
}

uint32_t InternString(std::string_view s)
{
    return g_tracer.Intern(s);
}

#ifdef _WIN32
#define TRACER_EXPORT extern "C"
#else
#define TRACER_EXPORT extern "C" __attribute__((visibility("default")))
#endif

TRACER_EXPORT ITracer* GetTracer()
{
    return &g_tracer;
}

TRACER_EXPORT size_t TracerCrashSnapshot(Event* out, size_t capacity)
{
    size_t written = 0;
    for (auto& [threadId, events] : g_tracer.TakeCrashSnapshot())
    {
        size_t take = std::min(capacity - written, events.size());
        std::copy_n(events.begin(), take, out + written);
        written += take;
    }
    return written;
}
