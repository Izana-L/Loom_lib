#pragma once

#include <Loom/Thread_Pool.hpp>
#include <Loom/detail/Range_task.hpp>
#include <Loom/Task.hpp>
#include <cassert>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <cstdio>
#include <exception>
#include <new>
#include <utility>
#include <algorithm>
#include <limits>

namespace Loom
{

    namespace detail
    {
        template <typename Body>
        void Parallel_for_leaves(Thread_Pool& pool, std::size_t begin, std::size_t count,
                                 std::size_t leaves, const Body& body);
    }
    class Tasks_Group
    {

public:

    [[nodiscard]] Tasks_Group() noexcept : Tasks_Group(Pool_of_this_thread_or_terminate()){}
    [[nodiscard]] explicit Tasks_Group(Thread_Pool& _pool) noexcept
    :pool(_pool), creation_depth(Thread_Pool::Task_depth_of_this_thread()),group_counter(pool.Thread_index())
    {
        assert(group_counter.owner_index != detail::no_participant && "Tasks_Group created on a thread with no slot in this pool: create a Thread_Registration first");
    }

	~Tasks_Group()
	{
		Wait();
	}

	Tasks_Group(const Tasks_Group&) = delete;
	Tasks_Group& operator=(const Tasks_Group&) = delete;
	template <typename F> void Submit(F&& function) noexcept
	{
	    Assert_owner_thread();
		Task* task = new (Storage_for_next_task()) Task (std::forward<F>(function), group_counter) ;
		++task_count;
		group_counter.pending.fetch_add(1,std::memory_order_relaxed);
		pool.Schedule_task(task);
	}


	template <typename Body>
	void Submit_for_each(std::size_t count, const Body&& body) = delete;
	template <typename Body>
	void Submit_for_each(std::size_t count, std::size_t grain, const Body&& body) =delete;

	template <typename Body>
	void Submit_for_each(std::size_t count, std::size_t grain, const Body& body) noexcept
	{
        Assert_owner_thread();
        assert(grain >= 1 && "Submit_for_each with grain 0: every task needs at least one index; use 1 for one task per index");
        if(count == 0) return;
        const std::size_t leaves = (count -1) / grain +1;
        Submit_leaves(count, leaves, body);
	}
	template <typename Body>
	void Submit_for_each(std::size_t count, const Body& body) noexcept
	{
        Assert_owner_thread();
        if(count == 0) return;
        const std::size_t leaves = pool.Leaf_count(count);
        Submit_leaves(count, leaves, body);
	}
	void Wait() noexcept
	{
	    Assert_owner_thread();
		if (group_counter.pending.load(std::memory_order_acquire) != 0)
			pool.Wait_until_done(group_counter);
		Destroy_tasks_and_reset();
	}

private:
    static constexpr std::size_t tasks_per_block = 64;
    static constexpr std::size_t inline_tasks = 4;
    struct Task_block
    {
        alignas(Task) std::byte bytes[tasks_per_block * sizeof(Task)];
    };
    static Thread_Pool& Pool_of_this_thread_or_terminate() noexcept
    {
        if ( Thread_Pool* const _pool = Thread_Pool::Pool_of_this_thread()) return *_pool;
        assert(false && "Tasks_Group created on a thread with no pool: create a Thread_Registration first, or pass the pool explicitly");
        std::fputs("Loom: Tasks_Group created on a thread with no pool\n", stderr);
        std::terminate();
    }
    void* Storage_for_next_task() noexcept
    {
        if (task_count >= inline_tasks)
        {
            const std::size_t block_index = (task_count - inline_tasks) / tasks_per_block;
            assert(block_index <= task_blocks.size());
            if (block_index == task_blocks.size()) [[unlikely]]
                task_blocks.push_back(std::make_unique_for_overwrite<Task_block>());
        }

        std::byte* task_address = Get_task_address(task_count);
        assert(reinterpret_cast<std::uintptr_t>(task_address) % alignof(Task) == 0);
        return task_address;
    }
    void Destroy_tasks_and_reset() noexcept
    {
        assert((group_counter.pending.load(std::memory_order_relaxed)==0) && "Destroying tasks while some are still pending");
        for (std::size_t index = 0; index < task_count; ++index)
        {
            std::byte* task_address = Get_task_address(index);
            Task* recovered_task = std::launder(reinterpret_cast<Task*>(task_address));
            std::destroy_at(recovered_task);
        }
        while (ranges != nullptr)
        {
            detail::Range_header* const next = ranges->next;
            detail::Destroy_range(ranges);
            ranges = next;
        }
        task_count = 0;
    }

    void Assert_owner_thread() const noexcept
    {
        assert(pool.Thread_index() == group_counter.owner_index && "Tasks_Group used from a thread that is not its owner" );
		assert(Thread_Pool::Task_depth_of_this_thread() == creation_depth
               && "Tasks_Group used from inside a task: a task must create its own Tasks_Group instead of using an outer one");
    }
    std::byte* Get_task_address(std::size_t index) noexcept
    {
        if (index < inline_tasks) return inline_bytes + index * sizeof(Task);
        index -= inline_tasks;
        return task_blocks[index / tasks_per_block]->bytes + (index% tasks_per_block) * sizeof(Task);
    }

    template <typename Body>
    detail::Range_header& Start_range(std::size_t begin, std::size_t count, std::size_t leaves,
                                      std::size_t range_tasks, const Body& body) noexcept
    {
        assert(range_tasks <= INT_MAX && "Range with more tasks than pending can count");
        auto header = detail::Create_range(pool, group_counter, std::addressof(body), begin, count, leaves, range_tasks);
        header->next = ranges;
        ranges = header;
        group_counter.pending.fetch_add(static_cast<int>(range_tasks), std::memory_order_relaxed);
        return *header;
    }
    template <typename Body>
    void Submit_leaves (std::size_t count, std::size_t leaves, const Body& body) noexcept
    {
        detail::Range_header& header = Start_range(0, count, leaves, leaves, body);
        const bool woken = detail::Push_right_halves<Body>(header, 0, leaves);

        Task* first_leaf = new (detail::Range_slot(header, leaves - 1))
            Task(detail::Range_task<Body>{&header, 0, 1}, group_counter);
        pool.Push_task(first_leaf);

        if (!woken) detail::Wake_for_leaves(header, leaves);
    }
    template <typename Body>
    friend void detail::Parallel_for_leaves(Thread_Pool&, std::size_t, std::size_t, std::size_t, const Body&);
	Loom::Thread_Pool& pool;
	[[maybe_unused]] std::int32_t creation_depth{0};
	std::vector<std::unique_ptr<Task_block>> task_blocks;
	detail::Range_header* ranges{nullptr};
	std::size_t task_count{0};
	Group_counter group_counter;
	alignas(Task) std::byte inline_bytes[inline_tasks * sizeof(Task)];

    };
}
