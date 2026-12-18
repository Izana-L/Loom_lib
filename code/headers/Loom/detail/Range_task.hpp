#pragma once

// Range tasks: the machinery shared by Tasks_Group::Submit_for_each and Parallel_for.
// Internal to Loom, not part of the public API.
//
// ---- Layout ----
// One allocation per range, aligned to a cache line:
//
//     [Range_header][Task slot 0][Task slot 1] ... [Task slot task_count - 1]
//
// ---- Leaves ----
// The range [begin, begin + N) is split into leaves of consecutive indices. With
// leaf_size = N / leaves and remainder = N % leaves, leaf k starts at
// begin + k * leaf_size + min(k, remainder): the first 'remainder' leaves have one more index.
// It never overflows, even when the range ends at SIZE_MAX.
//
// ---- Descent ----
// The task for leaves [first, end) pushes [middle, end) as a new task and keeps
// [first, middle), until one leaf is left, which it runs. The task for [middle, end) is built
// in slot middle - 1. Every middle is a cut point exactly once, so every slot has one writer.
//
// ---- Who touches what ----
// The owner of the group creates the header, adds every task of the range to pending at once,
// and destroys the slots and frees the allocation once pending is 0. Any thread that cuts a
// range writes the slot of the half it pushes. The header is read-only after creation.

#include <Loom/Task.hpp>
#include <Loom/Thread_Pool.hpp>
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>

namespace Loom::detail
{
    // ---- Header ----
    // Everything the tasks of one range share. Exactly one cache line, so the slots that
    // follow it keep the alignment of Task.
    struct alignas(Task) Range_header
    {
        Range_header* next;       // Next range of the same group. Only the owner reads it.
        Thread_Pool* pool;
        Group_counter* counter;
        const void* body;         // The caller's body, by address: never copied or moved.
        std::size_t begin;        // First index of the range.
        std::size_t leaf_size;    // N / leaves.
        std::size_t remainder;    // N % leaves.
        std::size_t task_count;   // Task slots after the header.
    };
    static_assert(sizeof(Range_header) == 64, "Range_header must be exactly one cache line");
    static_assert(sizeof(Range_header) % alignof(Task) == 0, "The Task slots after the header must stay aligned");
    static_assert(std::is_trivially_destructible_v<Range_header>, "Range_header is freed without running its destructor");

    // ---- Slots and leaves ----
    inline void* Range_slot(Range_header& header, std::size_t index) noexcept
    {
        assert(index < header.task_count && "Range slot index out of range");
        return reinterpret_cast<std::byte*>(&header) + sizeof(Range_header) + index * sizeof(Task);
    }

    inline std::size_t Leaf_begin(const Range_header& header, std::size_t leaf) noexcept
    {
        return header.begin + leaf * header.leaf_size + std::min(leaf, header.remainder);
    }

    // ---- Allocation ----
    // Create_range is called only by the owner of the group, which links the header into its
    // list and adds task_count to pending. Out of memory terminates, as in the rest of the group.
    inline Range_header* Create_range(Thread_Pool& pool, Group_counter& counter, const void* body,
                                      std::size_t begin, std::size_t count, std::size_t leaves,
                                      std::size_t task_count) noexcept
    {
        assert(leaves >= 1 && leaves <= count && "A range needs between 1 and count leaves");
        assert(task_count <= leaves && "A range has one task per leaf at most");
        void* memory = ::operator new(sizeof(Range_header) + task_count * sizeof(Task),
                                      std::align_val_t{alignof(Range_header)});
        return ::new (memory) Range_header{nullptr, &pool, &counter, body, begin,
                                           count / leaves, count % leaves, task_count};
    }

    // Only the owner, once pending is 0: every slot holds a Task that has already run.
    inline void Destroy_range(Range_header* header) noexcept
    {
        for (std::size_t index = 0; index < header->task_count; ++index)
            std::destroy_at(std::launder(static_cast<Task*>(Range_slot(*header, index))));
        ::operator delete(static_cast<void*>(header), std::align_val_t{alignof(Range_header)});
    }

    // ---- Waking ----
    // Whoever starts a task with 'leaves' leaves keeps one and wakes up to one sleeping worker
    // for each of the others, and also the owner of the range if it sleeps in Wait.
    inline void Wake_for_leaves(const Range_header& header, std::size_t leaves) noexcept
    {
        if (leaves <= 1) return;
        const auto count = static_cast<unsigned>(std::min<std::size_t>(leaves - 1, header.pool->Worker_count()));
        header.pool->Wake_for_range(count, *header.counter);
    }

    // ---- Task ----
    // The callable stored in each slot: the leaves [first_leaf, end_leaf) of one range.
    template <typename Body>
    struct Range_task
    {
        Range_header* header;
        std::size_t first_leaf;
        std::size_t end_leaf;
        void operator()() const noexcept;   // Defined at the end: it needs Run_range.
    };

    // ---- Descent ----
    // Pushes the right half of [first, end) until one leaf is left. If a push fails (full
    // deque), Push_task runs that half inline and the wake-up happens right then. Returns
    // whether it already woke.
    template <typename Body>
    [[nodiscard]] bool Push_right_halves(Range_header& header, std::size_t first, std::size_t end) noexcept
    {
        assert(first < end && "Empty leaf range");
        const std::size_t leaves = end - first;
        bool woken = false;
        while (end - first > 1)
        {
            const std::size_t middle = first + (end - first) / 2;
            Task* half = ::new (Range_slot(header, middle - 1))
                Task(Range_task<Body>{&header, middle, end}, *header.counter);
            if (!header.pool->Push_task(half) && !woken)
            {
                Wake_for_leaves(header, leaves);
                woken = true;
            }
            end = middle;
        }
        return woken;
    }

    // Runs every index of one leaf, in order, on the calling thread.
    template <typename Body>
    void Run_leaf(const Range_header& header, std::size_t leaf) noexcept
    {
        const Body& body = *static_cast<const Body*>(header.body);
        const std::size_t leaf_end = Leaf_begin(header, leaf + 1);
        for (std::size_t index = Leaf_begin(header, leaf); index < leaf_end; ++index)
            body(index);
    }

    // What a range task does, and what Parallel_for does on the calling thread: push the
    // halves, wake, run the first leaf.
    template <typename Body>
    void Run_range(Range_header& header, std::size_t first, std::size_t end) noexcept
    {
        if (!Push_right_halves<Body>(header, first, end))
            Wake_for_leaves(header, end - first);
        Run_leaf<Body>(header, first);
    }

    template <typename Body>
    void Range_task<Body>::operator()() const noexcept
    {
        Run_range<Body>(*header, first_leaf, end_leaf);
    }
}
