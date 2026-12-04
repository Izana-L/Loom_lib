#pragma once

#include "Loom/detail/Spin_wait.hpp"
#include <Loom/Thread_Pool.hpp>
#include <Loom/Task.hpp>
#include <cassert>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <cstdio>
#include <exception>
#include <new>
#include <utility>

namespace Loom
{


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
	    assert(pool.Thread_index() == group_counter.owner_index && "Tasks_Group used from a thread that is not its owner" );
		assert(Thread_Pool::Task_depth_of_this_thread() == creation_depth
            && "Tasks_Group used from inside a task: a task must create its own Tasks_Group instead of using an outer one");
		Task* task = new (Storage_for_next_task()) Task (std::forward<F>(function), group_counter) ;
		++task_count;
		group_counter.pending.fetch_add(1,std::memory_order_relaxed);
		pool.Schedule_task(task);
	}
	void Wait() noexcept
	{
	    assert(pool.Thread_index() == group_counter.owner_index && "Tasks_Group used from a thread that is not its owner" );
		assert(Thread_Pool::Task_depth_of_this_thread() == creation_depth
            && "Tasks_Group used from inside a task: a task must create its own Tasks_Group instead of using an outer one");
		for (unsigned round = 0; group_counter.pending.load(std::memory_order_acquire) != 0; )
		{
            if (pool.Try_run_one()) round = 0;
            else if (round < detail::spin_total_rounds) detail::Back_off(round++);
            else { pool.Park_waiter(group_counter); round = 0; }
		}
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
        task_count = 0;
    }




    std::byte* Get_task_address(std::size_t index) noexcept
    {
        if (index < inline_tasks) return inline_bytes + index * sizeof(Task);
        index -= inline_tasks;
        return task_blocks[index / tasks_per_block]->bytes + (index% tasks_per_block) * sizeof(Task);
    }

	Loom::Thread_Pool& pool;
	[[maybe_unused]] std::int32_t creation_depth{0};
	std::vector<std::unique_ptr<Task_block>> task_blocks;
	std::size_t task_count{0};
	Group_counter group_counter;
	alignas(Task) std::byte inline_bytes[inline_tasks * sizeof(Task)];

    };
}
