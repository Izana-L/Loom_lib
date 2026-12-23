#pragma once
#include <atomic>
#include <cassert>
#include <type_traits>
#include <cstddef>
#include <memory>
#include <cstdint>
#include <bit>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <optional>
#include <Loom/detail/Cache_Line.hpp>

namespace Loom
{
    enum class Steal_Status : std::uint8_t { Stolen, Empty, Lost_race };

    template <class Type>
    class Chase_Lev_Deque
    {
        // ---- Requirements on Type ----
        // Slots are std::atomic<Type>, so Type must be trivially copyable
        // and its atomic must be lock-free.
        static_assert(std::is_trivially_copyable_v<Type>, "Type must be trivially copyable");

        static_assert(std::atomic<Type>::is_always_lock_free, "std::atomic<Type> must be lock-free");

    public:

        // ---- Types ----
        // Result of Steal: Stolen carries the value; Empty and Lost_race carry nothing.
        // Lost_race means another thread took the element: there was work, so it is not Empty.
        struct Steal_Result
        {
            Steal_Status status;
            Type value{};
        };

        // ---- Construction ----
        // The capacity is fixed: the requested minimum is rounded up to a power of two
        // (at least 2). Throws std::length_error if it cannot be represented.
        // Neither copyable nor movable.
        explicit Chase_Lev_Deque(std::int64_t min_capacity): capacity(Round_up_capacity(min_capacity)),
                                mask(capacity - 1),buffer(std::make_unique<std::atomic<Type>[]>(static_cast<std::size_t>(capacity)))
        {}
        Chase_Lev_Deque(const Chase_Lev_Deque&) = delete;
        Chase_Lev_Deque& operator=(const Chase_Lev_Deque&) = delete;

        // ---- Owner operations ----
        // Only the thread that owns the deque may call these. Push adds at the bottom and
        // returns false when the deque is full. Pop takes from the bottom (LIFO) and can
        // race with a thief only for the last element.
        [[nodiscard]]  bool Push(const Type& value) noexcept
        {
            const std::int64_t local_bottom = bottom.load(std::memory_order_relaxed);
            if (local_bottom - cached_top == capacity)
            {
                cached_top = top.load(std::memory_order_acquire);
                if (local_bottom - cached_top == capacity) { return false; }
            }
            buffer[static_cast<size_t>(local_bottom & mask)].store(value, std::memory_order_relaxed);
            bottom.store(local_bottom + 1, std::memory_order_release);
            return true;
        }
        [[nodiscard]] std::optional<Type> Pop() noexcept
        {
            std::int64_t local_bottom = bottom.load(std::memory_order_relaxed) - 1;
            if (top.load(std::memory_order_relaxed) > local_bottom) return std::nullopt;
            bottom.store(local_bottom);
            std::int64_t local_top = top.load(std::memory_order_seq_cst);
            if (local_top < local_bottom)
                return buffer[static_cast<size_t>(local_bottom & mask)].load(std::memory_order_relaxed);

            const bool won_race = local_top == local_bottom && top.compare_exchange_strong(local_top, local_top + 1);
            bottom.store(local_bottom + 1, std::memory_order_relaxed);
            if (!won_race) return std::nullopt;
            return buffer[static_cast<size_t>(local_bottom & mask)].load(std::memory_order_relaxed);
        }
        std::int64_t Bottom_mark() const noexcept {return bottom.load(std::memory_order_relaxed);}
        [[nodiscard]] std::optional<Type> Pop_above(std::int64_t bottom_mark) noexcept
        {
            if(bottom.load(std::memory_order_relaxed) <= bottom_mark)
                return std::nullopt;
            return Pop();
        }
        // ---- Thief operations ----
        // Any thread may call Steal. It takes from the top (FIFO) and never blocks.
        [[nodiscard]] Steal_Result Steal() noexcept
        {
            std::int64_t local_top = top.load(std::memory_order_seq_cst);
            if (local_top >= bottom.load(std::memory_order_seq_cst) )
             return {Steal_Status::Empty};
            const Type value = buffer[static_cast<size_t>(local_top & mask)].load(std::memory_order_relaxed);
            return top.compare_exchange_strong(local_top, local_top + 1) ? Steal_Result{Steal_Status::Stolen, value} :
                                                                         Steal_Result{Steal_Status::Lost_race};
        }

        // ---- Queries ----
        // Capacity is fixed after construction. Empty is only a snapshot while other threads
        // operate on the deque; it is exact only when the deque is quiescent.
        std::int64_t Capacity() const noexcept { return capacity; }
        [[nodiscard]] bool Is_empty() const noexcept
        {
            std::int64_t local_top = top.load(std::memory_order_acquire);
            return local_top >= bottom.load(std::memory_order_acquire);
        }
    private:

        // ---- Constants and helpers ----
        static std::int64_t Round_up_capacity(std::int64_t min_capacity)
        {
            constexpr std::int64_t max_capacity = std::int64_t{1} << (std::numeric_limits<std::int64_t>::digits - 1);
            if (min_capacity < 0 || min_capacity > max_capacity)
                throw std::length_error("Chase_Lev_Deque: capacity is negative or too large");
            return static_cast<std::int64_t>(std::bit_ceil(static_cast<std::uint64_t>(std::max<std::int64_t>(min_capacity, 2))));
        }

        // ---- Data ----
        // Read-only fields first. top (written by thieves) and bottom (written by the owner)
        // sit on separate cache lines; cached_top is owner-only and shares bottom's line.
        // capacity must be declared before mask and buffer: both are initialized from it.
        const std::int64_t capacity;
        const std::int64_t mask;
        const std::unique_ptr<std::atomic<Type>[]> buffer;
        alignas(detail::cache_line_size) std::atomic<std::int64_t> top{0};
        alignas(detail::cache_line_size) std::atomic<std::int64_t> bottom{0};
        std::int64_t cached_top{0};

    };

}
