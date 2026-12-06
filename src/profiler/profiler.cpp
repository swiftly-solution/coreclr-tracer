#include "../shared/extern.h"
#ifdef _WIN32
#include <windows.h>
#define IMAGE_DATA_DIRECTORY_DEFINED
#endif
#include "../stack/stack.h"
#include "../tracer/tracer.h"
#include "profiler.h"
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

extern "C" void STDMETHODCALLTYPE EnterStub3(FunctionIDOrClientID functionId);
extern "C" void STDMETHODCALLTYPE ExitStub3(FunctionIDOrClientID functionId);
extern "C" void STDMETHODCALLTYPE TailcallStub3(FunctionIDOrClientID functionId);

static std::atomic<ICorProfilerInfo10*> g_info{nullptr};

template <class C> static std::string ToUtf8(const C* s, size_t n)
{
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
    {
        uint32_t c = static_cast<uint32_t>(s[i]);
        if (sizeof(C) == 2 && c >= 0xD800 && c < 0xDC00 && i + 1 < n)
        {
            uint32_t lo = static_cast<uint32_t>(s[i + 1]);
            if (lo >= 0xDC00 && lo < 0xE000)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }

        if (c < 0x80)
        {
            out += static_cast<char>(c);
        }
        else if (c < 0x800)
        {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

static std::string ToUtf8(const std::wstring& w)
{
    return ToUtf8(w.data(), w.size());
}

static std::string ResolveModuleName(ICorProfilerInfo10* info, ModuleID id)
{
    WCHAR buf[4096];
    ULONG n = 0;
    if (FAILED(info->GetModuleInfo(id, nullptr, 4096, &n, buf, nullptr)))
    {
        return {};
    }
    return ToUtf8(buf, n > 0 ? n - 1 : 0);
}

struct ModuleCacheEntry
{
    uint32_t nameId;
    bool hooked;
};

static std::shared_mutex g_symMutex;
static std::unordered_map<ModuleID, ModuleCacheEntry> g_modules;
static std::unordered_map<FunctionID, FnEntry*> g_functions;
static std::unordered_map<ClassID, uint32_t> g_classes;
static std::mutex g_resolveMutex;

static ModuleCacheEntry GetModuleEntry(ICorProfilerInfo10* info, ModuleID moduleId)
{
    {
        std::shared_lock<std::shared_mutex> lock(g_symMutex);
        auto it = g_modules.find(moduleId);
        if (it != g_modules.end())
        {
            return it->second;
        }
    }

    static const char* const kSkipped[] = {"System.", "Microsoft.", "mscorlib", "netstandard"};

    std::string path = ResolveModuleName(info, moduleId);
    size_t slash = path.find_last_of("\\/");
    std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
    bool hooked = true;
    for (const char* prefix : kSkipped)
    {
        if (file.rfind(prefix, 0) == 0)
        {
            hooked = false;
            break;
        }
    }

    ModuleCacheEntry entry{hooked ? InternString(path) : 0u, hooked};
    std::unique_lock<std::shared_mutex> lock(g_symMutex);
    return g_modules.emplace(moduleId, entry).first->second;
}

static uint64_t QueryCodeAddr(ICorProfilerInfo10* info, FunctionID id)
{
    ULONG32 count = 0;
    COR_PRF_CODE_INFO code[1] = {};
    if (SUCCEEDED(info->GetCodeInfo2(id, 1, &count, code)) && count > 0)
    {
        return static_cast<uint64_t>(code[0].startAddress);
    }
    return 0;
}

// Called inside synchronous CoreCLR callbacks (FunctionMapper / UnmanagedToManaged / ManagedToUnmanaged)
// where GetModuleMetaData (SYNC entrypoint) is allowed.
static void PopulateFunctionMetadata(ICorProfilerInfo10* info, FnEntry* e, uint32_t cachedModuleNameId)
{
    std::lock_guard<std::mutex> lock(g_resolveMutex);
    if (e->sym.nameId == 0)
    {
        FunctionInfo fn;
        if (SUCCEEDED(GetFunctionInfo(info, e->id, fn)))
        {
            e->sym.nameId = InternString(ToUtf8(GetFunctionFullName(fn)));
            if (cachedModuleNameId != 0)
            {
                e->sym.moduleNameId = cachedModuleNameId;
            }
            else
            {
                ModuleCacheEntry mod = GetModuleEntry(info, fn.moduleId);
                e->sym.moduleNameId = mod.nameId != 0 ? mod.nameId : InternString(ResolveModuleName(info, fn.moduleId));
            }
        }
    }

    if (e->sym.addr == 0)
    {
        e->sym.addr = QueryCodeAddr(info, e->id);
    }

    if (e->sym.nameId != 0 && e->sym.addr != 0)
    {
        e->resolved.store(1u, std::memory_order_release);
    }
}

// Called on first execution from direct fast-path EnterStub3Slow (outside BEGIN_PROFILER_CALLBACK):
// ONLY calls async-safe GetCodeInfo2 to fill the JITted native code address!
const FnSym& ProfilerResolveEntrySlow(FnEntry* e)
{
    std::lock_guard<std::mutex> lock(g_resolveMutex);
    if (e->resolved.load(std::memory_order_relaxed) == 0)
    {
        ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire);
        if (info != nullptr && e->sym.addr == 0)
        {
            e->sym.addr = QueryCodeAddr(info, e->id);
        }
        e->resolved.store(1u, std::memory_order_release);
    }
    return e->sym;
}

static inline const FnSym& ResolveEntry(FnEntry* e)
{
    return e->resolved.load(std::memory_order_acquire) != 0 ? e->sym : ProfilerResolveEntrySlow(e);
}

FnEntry* ProfilerFindHookedFunction(uint64_t functionId)
{
    std::shared_lock<std::shared_mutex> lock(g_symMutex);
    auto it = g_functions.find(functionId);
    if (it != g_functions.end() && it->second->hooked.load(std::memory_order_acquire) != 0)
    {
        return it->second;
    }
    return nullptr;
}

static FnEntry* GetOrCreateFunctionEntry(FunctionID id)
{
    {
        std::shared_lock<std::shared_mutex> lock(g_symMutex);
        auto it = g_functions.find(id);
        if (it != g_functions.end())
        {
            return it->second;
        }
    }

    std::unique_lock<std::shared_mutex> lock(g_symMutex);
    FnEntry*& e = g_functions[id];
    if (e == nullptr)
    {
        e = new FnEntry(id);
    }
    return e;
}

static uint32_t ResolveClassNameShared(ClassID id)
{
    {
        std::shared_lock<std::shared_mutex> lock(g_symMutex);
        auto it = g_classes.find(id);
        if (it != g_classes.end())
        {
            return it->second;
        }
    }

    ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire);
    if (info == nullptr)
    {
        return 0;
    }

    uint32_t nameId = InternString(ToUtf8(GetClassName(info, id)));
    std::unique_lock<std::shared_mutex> lock(g_symMutex);
    return g_classes.emplace(id, nameId).first->second;
}

struct ClassCacheEntry
{
    ClassID id;
    uint32_t nameId;
};

static thread_local ClassCacheEntry tl_classes[64];

static uint32_t ResolveClassName(ClassID id)
{
    ClassCacheEntry& cached = tl_classes[(id >> 4) & 63];
    if (id != 0 && cached.id == id)
    {
        return cached.nameId;
    }

    uint32_t nameId = ResolveClassNameShared(id);
    cached = ClassCacheEntry{id, nameId};
    return nameId;
}

static UINT_PTR STDMETHODCALLTYPE FunctionMapper(FunctionID id, void*, BOOL* hook)
{
    ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire);
    ModuleID moduleId = 0;
    if (info == nullptr || FAILED(info->GetFunctionInfo2(id, 0, nullptr, &moduleId, nullptr, 0, nullptr, nullptr)))
    {
        *hook = FALSE;
        return 0;
    }

    ModuleCacheEntry mod = GetModuleEntry(info, moduleId);
    if (!mod.hooked)
    {
        *hook = FALSE;
        return 0;
    }

    *hook = TRUE;
    FnEntry* e = GetOrCreateFunctionEntry(id);
    e->hooked.store(1u, std::memory_order_release);
    if (e->resolved.load(std::memory_order_acquire) == 0)
    {
        PopulateFunctionMetadata(info, e, mod.nameId);
    }
    return reinterpret_cast<UINT_PTR>(e);
}

struct ThreadSym
{
    uint32_t nameId;
    uint32_t osId;
};

static std::mutex g_threadMutex;
static std::unordered_map<ThreadID, ThreadSym> g_threads;

uint32_t ProfilerThreadNameId(uint32_t osThreadId)
{
    if (osThreadId == 0)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_threadMutex);
    for (const auto& entry : g_threads)
    {
        if (entry.second.osId == osThreadId)
        {
            return entry.second.nameId;
        }
    }
    return 0;
}

static std::mutex g_maskMutex;
static std::atomic<bool> g_objectTracking{false};

bool ProfilerSetObjectTracking(bool enabled)
{
    std::lock_guard<std::mutex> lock(g_maskMutex);
    ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire);
    DWORD mask = 0;
    if (info == nullptr || FAILED(info->GetEventMask(&mask)))
    {
        return false;
    }

    constexpr DWORD kFlag = COR_PRF_MONITOR_OBJECT_ALLOCATED;
    mask = enabled ? (mask | kFlag) : (mask & ~kFlag);
    if (FAILED(info->SetEventMask(mask)))
    {
        return false;
    }

    g_objectTracking.store(enabled, std::memory_order_release);
    return true;
}

bool ProfilerObjectTracking()
{
    return g_objectTracking.load(std::memory_order_acquire);
}

CorProfiler::CorProfiler() : m_iRefCount(0), m_pCoreProfilerInfo(nullptr) {}

CorProfiler::~CorProfiler()
{
    Shutdown();
}

HRESULT STDMETHODCALLTYPE CorProfiler::Initialize(IUnknown* pICorProfilerInfoUnk)
{
    if (FAILED(pICorProfilerInfoUnk->QueryInterface(__uuidof(ICorProfilerInfo10), reinterpret_cast<void**>(&m_pCoreProfilerInfo))))
    {
        return E_FAIL;
    }
    g_info.store(m_pCoreProfilerInfo, std::memory_order_release);

    constexpr DWORD kEventMask = COR_PRF_MONITOR_ENTERLEAVE | COR_PRF_MONITOR_THREADS | COR_PRF_MONITOR_CODE_TRANSITIONS | COR_PRF_MONITOR_EXCEPTIONS /*| COR_PRF_ENABLE_OBJECT_ALLOCATED*/;

    if (m_pCoreProfilerInfo->SetEventMask(kEventMask) != S_OK || FAILED(m_pCoreProfilerInfo->SetFunctionIDMapper2(FunctionMapper, nullptr)))
    {
        return E_FAIL;
    }

    return m_pCoreProfilerInfo->SetEnterLeaveFunctionHooks3(EnterStub3, ExitStub3, TailcallStub3);
}

HRESULT STDMETHODCALLTYPE CorProfiler::Shutdown()
{
    g_info.store(nullptr, std::memory_order_release);
    if (m_pCoreProfilerInfo != nullptr)
    {
        m_pCoreProfilerInfo->Release();
        m_pCoreProfilerInfo = nullptr;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ThreadCreated(ThreadID threadId)
{
    {
        std::lock_guard<std::mutex> lock(g_threadMutex);
        g_threads.try_emplace(threadId);
    }
    RecordNonFrameEvent(EventType::ThreadCreated, threadId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ThreadDestroyed(ThreadID threadId)
{
    ThreadSym t{};
    {
        std::lock_guard<std::mutex> lock(g_threadMutex);
        auto it = g_threads.find(threadId);
        if (it != g_threads.end())
        {
            t = it->second;
            g_threads.erase(it);
        }
    }
    RecordNonFrameEvent(EventType::ThreadDestroyed, threadId, t.osId, t.nameId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ThreadAssignedToOSThread(ThreadID managedThreadId, DWORD osThreadId)
{
    uint32_t nameId;
    {
        std::lock_guard<std::mutex> lock(g_threadMutex);
        ThreadSym& t = g_threads[managedThreadId];
        t.osId = osThreadId;
        nameId = t.nameId;
    }
    RecordNonFrameEvent(EventType::ThreadAssignedToOSThread, managedThreadId, osThreadId, nameId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ThreadNameChanged(ThreadID threadId, ULONG cchName, WCHAR name[])
{
    while (name != nullptr && cchName > 0 && name[cchName - 1] == 0)
    {
        --cchName;
    }

    uint32_t nameId = name != nullptr ? InternString(ToUtf8(name, cchName)) : 0;
    uint32_t osId;
    {
        std::lock_guard<std::mutex> lock(g_threadMutex);
        ThreadSym& t = g_threads[threadId];
        t.nameId = nameId;
        osId = t.osId;
    }
    RecordNonFrameEvent(EventType::ThreadNameChanged, threadId, osId, nameId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::UnmanagedToManagedTransition(FunctionID functionId, COR_PRF_TRANSITION_REASON reason)
{
    if (reason == COR_PRF_TRANSITION_CALL && functionId != 0)
    {
        FnEntry* e = GetOrCreateFunctionEntry(functionId);
        if (e->resolved.load(std::memory_order_acquire) == 0)
        {
            if (ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire))
            {
                PopulateFunctionMetadata(info, e, 0);
            }
        }
        RecordUnmanagedToManaged(e);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ManagedToUnmanagedTransition(FunctionID functionId, COR_PRF_TRANSITION_REASON reason)
{
    if (reason == COR_PRF_TRANSITION_RETURN && functionId != 0)
    {
        FnEntry* e = GetOrCreateFunctionEntry(functionId);
        if (e->resolved.load(std::memory_order_acquire) == 0)
        {
            if (ICorProfilerInfo10* info = g_info.load(std::memory_order_acquire))
            {
                PopulateFunctionMetadata(info, e, 0);
            }
        }
        RecordManagedToUnmanaged(e);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ObjectAllocated(ObjectID objectId, ClassID classId)
{
    if (!g_objectTracking.load(std::memory_order_relaxed))
    {
        return S_OK;
    }

    SIZE_T size = 0;
    m_pCoreProfilerInfo->GetObjectSize2(objectId, &size);
    FnEntry* source = TracerTopManagedFunction();
    RecordNonFrameEvent(EventType::ObjectAllocated, objectId, size, ResolveClassName(classId), source != nullptr ? ResolveEntry(source).nameId : 0);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ExceptionUnwindFunctionEnter(FunctionID functionId)
{
    TracerOnExceptionUnwindEnter(functionId);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CorProfiler::ExceptionUnwindFunctionLeave()
{
    TracerOnExceptionUnwindLeave();
    return S_OK;
}
