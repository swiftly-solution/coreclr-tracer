#ifndef _src_tracer_clock_h
#define _src_tracer_clock_h

#include <chrono>
#include <cstdint>

#if defined(_WIN32)
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

const auto g_start = std::chrono::steady_clock::now();

static inline uint64_t ChronoNs()
{
    auto elapsed = std::chrono::steady_clock::now() - g_start;
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
}

#if defined(_WIN32) || defined(__x86_64__)

static bool HasInvariantTsc()
{
#ifdef _WIN32
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000));
    if (static_cast<unsigned>(regs[0]) < 0x80000007u)
    {
        return false;
    }
    __cpuid(regs, static_cast<int>(0x80000007));
    return ((static_cast<unsigned>(regs[3]) >> 8) & 1u) != 0;
#else
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
    if (!__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx) || eax < 0x80000007u)
    {
        return false;
    }
    if (!__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx))
    {
        return false;
    }
    return ((edx >> 8) & 1u) != 0;
#endif
}

const bool g_useTsc = HasInvariantTsc();

static inline uint64_t Ticks()
{
    return g_useTsc ? __rdtsc() : ChronoNs();
}

struct Anchor
{
    uint64_t tsc;
    uint64_t ns;
};

static Anchor SampleAnchor()
{
    uint64_t before = __rdtsc();
    uint64_t ns = ChronoNs();
    uint64_t after = __rdtsc();
    return Anchor{before + (after - before) / 2, ns};
}

const Anchor g_loadAnchor = g_useTsc ? SampleAnchor() : Anchor{};

struct Calib
{
    Anchor now;

    uint64_t ToNs(uint64_t ticks) const
    {
        if (!g_useTsc)
        {
            return ticks;
        }
        if (ticks <= g_loadAnchor.tsc || now.tsc <= g_loadAnchor.tsc || now.ns <= g_loadAnchor.ns)
        {
            return g_loadAnchor.ns;
        }
        uint64_t dt = ticks - g_loadAnchor.tsc;
        uint64_t dn = now.ns - g_loadAnchor.ns;
        uint64_t dTsc = now.tsc - g_loadAnchor.tsc;
#ifdef _WIN32
        uint64_t high = 0;
        uint64_t remainder = 0;
        uint64_t low = _umul128(dt, dn, &high);
        if (high >= dTsc)
        {
            return now.ns;
        }
        return g_loadAnchor.ns + _udiv128(high, low, dTsc, &remainder);
#else
        return g_loadAnchor.ns + static_cast<uint64_t>((static_cast<unsigned __int128>(dt) * dn) / dTsc);
#endif
    }
};

static inline Calib MakeCalib()
{
    return Calib{g_useTsc ? SampleAnchor() : Anchor{}};
}

#else

const bool g_useTsc = false;

static inline uint64_t Ticks()
{
    return ChronoNs();
}

struct Calib
{
    uint64_t ToNs(uint64_t ticks) const
    {
        return ticks;
    }
};

static inline Calib MakeCalib()
{
    return {};
}

#endif

#endif
