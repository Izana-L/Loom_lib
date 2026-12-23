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
    struct alignas(Task) Range_Header
    {
        Range_Header* next;       // Next range of the same group. Only the owner reads it.
        Thread_Pool* pool;
        Group_State* group;
        const void* body;         // The caller's body, by address: never copied or moved.
        std::size_t index_begin;        // First index of the range.
        std::size_t leaf_size;    // N / leaves.
        std::size_t remainder;    // N % leaves.
        std::size_t task_count;   // Task slots after the header.
    };
    static_assert(sizeof(Range_Header) == 64, "Range_Header must be exactly one cache line");

    static_assert(sizeof(Range_Header) % alignof(Task) == 0, "The Tasks stored after the header must stay aligned");

    static_assert(std::is_trivially_destructible_v<Range_Header>, "Range_Header is freed without running its destructor");

    // ---- Slots and leaves ----
    inline void* Task_address(Range_Header& header, std::size_t task_index) noexcept
    {
        assert(task_index < header.task_count && "Task index outside the range");
        return reinterpret_cast<std::byte*>(&header) + sizeof(Range_Header) + task_index * sizeof(Task);
    }

    inline std::size_t Leaf_first_index(const Range_Header& header, std::size_t leaf_index) noexcept
    {
        return header.index_begin + leaf_index * header.leaf_size + std::min(leaf_index, header.remainder);
    }

    // ---- Allocation ----
    // Create_range is called only by the owner of the group, which links the header into its
    // list and adds task_count to pending. Out of memory terminates, as in the rest of the group.
    inline Range_Header* Create_range(Thread_Pool& pool, Group_State& group, const void* body,
                                      std::size_t index_begin, std::size_t index_count, std::size_t leaf_count,
                                      std::size_t task_count) noexcept
    {
        assert(leaf_count >= 1 && leaf_count <= index_count
            && "A range needs between 1 and index_count leaves");
        assert(task_count <= leaf_count && "A range has one task per leaf at most");
        void* memory = ::operator new(sizeof(Range_Header) + task_count * sizeof(Task),
                                      std::align_val_t{alignof(Range_Header)});
        return ::new (memory) Range_Header{nullptr, &pool, &group, body, index_begin,
                                           index_count / leaf_count, index_count % leaf_count, task_count};
    }

    // Only the owner, once pending is 0: every slot holds a Task that has already run.
    inline void Destroy_range(Range_Header* header) noexcept
    {
        for (std::size_t task_index = 0; task_index < header->task_count; ++task_index)
            std::destroy_at(std::launder(static_cast<Task*>(Task_address(*header, task_index))));
        ::operator delete(static_cast<void*>(header), std::align_val_t{alignof(Range_Header)});
    }

    // ---- Waking ----
    // Whoever starts a task with 'leaves' leaves keeps one and wakes up to one sleeping worker
    // for each of the others, and also the owner of the range if it sleeps in Wait.
    inline void Wake_for_leaves(const Range_Header& header, std::size_t leaf_count) noexcept
    {
        if (leaf_count <= 1) return;
        const auto wake_count = static_cast<unsigned>(std::min<std::size_t>(leaf_count - 1, header.pool->Worker_count()));
        header.pool->Wake_workers_and_owner(wake_count, *header.group);
    }

    // ---- Task ----
    // The callable stored in each slot: the leaves [leaf_begin, end_leaf) of one range.
    template <typename Body>
    struct Range_Task
    {
        Range_Header* header;
        std::size_t leaf_begin;
        std::size_t leaf_end;
        void operator()() const noexcept;   // Defined at the end: it needs Run_range.
    };

    // ---- Descent ----
    // Pushes the right half of [first, end) until one leaf is left. If a push fails (full
    // deque), Push_task runs that half inline and the wake-up happens right then. Returns
    // whether it already woke.
    template <typename Body>
    [[nodiscard]] bool Push_right_halves(Range_Header& header, std::size_t leaf_begin, std::size_t leaf_end) noexcept
    {
        assert(leaf_begin < leaf_end && "Empty leaf range");
        const std::size_t leaf_count = leaf_end - leaf_begin;
        bool has_woken = false;
        while (leaf_end - leaf_begin > 1)
        {
            const std::size_t leaf_middle = leaf_begin + (leaf_end - leaf_begin) / 2;
            Task* right_half = ::new (Task_address(header, leaf_middle - 1))
                Task(Range_Task<Body>{&header, leaf_middle, leaf_end}, *header.group);
            if (!header.pool->Push_or_run(right_half) && !has_woken)
            {
                Wake_for_leaves(header, leaf_count);
                has_woken = true;
            }
            leaf_end = leaf_middle;
        }
        return has_woken;
    }

    // Runs every index of one leaf, in order, on the calling thread.
    template <typename Body>
    void Run_leaf(const Range_Header& header, std::size_t leaf_index) noexcept
    {
        const Body& body = *static_cast<const Body*>(header.body);
        const std::size_t index_end = Leaf_first_index(header, leaf_index + 1);
        for (std::size_t index = Leaf_first_index(header, leaf_index); index < index_end; ++index)
            body(index);
    }

    // What a range task does, and what Parallel_for does on the calling thread: push the
    // halves, wake, run the first leaf.
    template <typename Body>
    void Run_leaves(Range_Header& header, std::size_t leaf_begin, std::size_t leaf_end) noexcept
    {
        if (!Push_right_halves<Body>(header, leaf_begin, leaf_end))
            Wake_for_leaves(header, leaf_end - leaf_begin);
        Run_leaf<Body>(header, leaf_begin);
    }

    template <typename Body>
    void Range_Task<Body>::operator()() const noexcept
    {
        Run_leaves<Body>(*header, leaf_begin, leaf_end);
    }
}
