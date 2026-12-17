#pragma once

// Spin-wait policy shared by Thread_Pool and Tasks_Group::Wait: growing CPU pauses
// first, then yields. Internal to Loom, not part of the public API.

#include <chrono>
#include <cassert>
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    #include <immintrin.h>   // _mm_pause
#elif defined(_M_ARM64)
    #include <intrin.h>      // __isb
#endif

namespace Loom::detail
{

    // Round r of the pause phase issues 2^r CPU pauses (1, 2, 4, ... 32).
    inline constexpr unsigned spin_pause_rounds = 6;


    static_assert(spin_pause_rounds < 32, "1u << round would overflow");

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

    inline void Back_off(unsigned round) noexcept
    {
        assert(round < spin_pause_rounds && "Back_off round out of range: 1u << round would overflow the pause budget");
        const unsigned pause_count = 1u << round;
        for (unsigned i = 0; i < pause_count; ++i) Cpu_pause();
    }
    class Spin_wait
    {
    public:
        explicit Spin_wait(std::chrono::microseconds _budget) noexcept : budget(_budget){ }
        [[nodiscard]] bool Keep_spinning() noexcept
        {
            if (budget <= std::chrono::microseconds::zero())
                return false;
            const auto now = Clock::now();
            if (!started)
            {
                started  = true;
                deadline = now + budget;
            }
            else if (now >= deadline)
                return false;
            Back_off(round);
            round += (round + 1 < spin_pause_rounds);
            return true;
        }
        void Reset() noexcept
        {
            round =0;
            started = false;
        }
        [[nodiscard]] bool Started() const noexcept{return started;}
    private:
            using Clock = std::chrono::steady_clock;
            std::chrono::microseconds budget;
            Clock::time_point deadline{};
            unsigned round = 0;
            bool started = false;
    };
}
