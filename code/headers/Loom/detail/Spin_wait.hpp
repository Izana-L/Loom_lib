#pragma once

// Spin-wait policy shared by Thread_Pool and Tasks_Group::Wait: growing CPU pauses
// first, then yields. Internal to Loom, not part of the public API.

#include <thread>
#include <chrono>
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    #include <immintrin.h>   // _mm_pause
#elif defined(_M_ARM64)
    #include <intrin.h>      // __isb
#endif

namespace Loom::detail
{
    inline constexpr std::chrono::microseconds spin_budget{30};
    // Round r of the pause phase issues 2^r CPU pauses (1, 2, 4, ... 32).
    inline constexpr unsigned spin_pause_rounds = 6;
    // Yield rounds after the pause phase, before a worker gives up and parks.
    inline constexpr unsigned spin_yield_rounds = 3;
    inline constexpr unsigned spin_total_rounds = spin_pause_rounds + spin_yield_rounds;

    static_assert(spin_pause_rounds < 32, "1u << round would overflow");
    static_assert(spin_total_rounds > 0, "The spin budget needs at least one round");

    // Tells the CPU this is a spin-wait loop. No-op on platforms not listed.
    inline void Cpu_pause() noexcept
    {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
        _mm_pause();
#elif defined(_M_ARM64)
        __isb(_ARM64_BARRIER_SY);
#elif defined(__aarch64__)
        __asm__ __volatile__("isb" ::: "memory");
#endif
    }

    // One back-off step: 2^round pauses while round < spin_pause_rounds, one yield after that.
    // Valid for any round, so a wait without a budget can keep calling it past the pause phase.
    inline void Back_off(unsigned round) noexcept
    {
        if (round < spin_pause_rounds)
        {
            const unsigned pause_count = 1u << round;
            for (unsigned i = 0; i < pause_count; ++i) Cpu_pause();
        }
        else
        {
            std::this_thread::yield();
        }
    }
}
