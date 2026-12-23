#pragma once

#include <Loom/Thread_Pool.hpp>
#include <Loom/detail/Range_Task.hpp>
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


namespace Loom
{

    namespace detail
    {
        template <typename Body>
        void Parallel_for_leaves(Thread_Pool& pool, std::size_t index_begin, std::size_t index_count,
                                 std::size_t leaf_count, const Body& body);
    }
    class Task_Group
    {

public:

    [[nodiscard]] Task_Group() noexcept : Task_Group(Current_pool_or_terminate()){}
    [[nodiscard]] explicit Task_Group(Thread_Pool& _pool) noexcept
    :pool(_pool), creation_depth(Thread_Pool::Current_task_depth()),state(pool.Current_slot_index())
    {
        assert(state.owner_index != detail::no_slot
            && "Task_Group created on a thread with no slot in this pool: create a Thread_Registration first");
    }

	~Task_Group()
	{
		Wait();
	}

	Task_Group(const Task_Group&) = delete;
	Task_Group& operator=(const Task_Group&) = delete;
	template <typename Function> void Submit(Function&& function) noexcept
	{
	    Assert_owner_thread();
		Task* task = new (Next_task_address()) Task (std::forward<Function>(function), state) ;
		++task_count;
		state.pending_count.fetch_add(1,std::memory_order_relaxed);
		pool.Schedule(task);
	}


	template <typename Body>
	void Submit_for_each(std::size_t count, const Body&& body) = delete;
	template <typename Body>
	void Submit_for_each(std::size_t count, std::size_t grain, const Body&& body) =delete;

	template <typename Body>
	void Submit_for_each(std::size_t index_count, std::size_t grain, const Body& body) noexcept
	{
        Assert_owner_thread();
        assert(grain >= 1 && "grain is 0: use 1 for one task per index");
        if(index_count == 0) return;
        const std::size_t leaf_count = (index_count -1) / grain +1;
        Submit_leaves(index_count, leaf_count, body);
	}
	template <typename Body>
	void Submit_for_each(std::size_t index_count, const Body& body) noexcept
	{
        Assert_owner_thread();
        if(index_count == 0) return;
        const std::size_t leaf_count = pool.Default_leaf_count(index_count);
        Submit_leaves(index_count, leaf_count, body);
	}
	void Wait() noexcept
	{
	    Assert_owner_thread();
		if (state.pending_count.load(std::memory_order_acquire) != 0)
			pool.Wait_until_done(state);
		Destroy_tasks_and_reset();
	}

private:
    static constexpr std::size_t tasks_per_block = 64;
    static constexpr std::size_t inline_task_count = 4;
    struct Task_Block
    {
        alignas(Task) std::byte bytes[tasks_per_block * sizeof(Task)];
    };
    static Thread_Pool& Current_pool_or_terminate() noexcept
    {
        if ( Thread_Pool* const current_pool = Thread_Pool::Current()) return *current_pool;
        assert(false && "Task_Group created on a thread with no pool: register the thread or pass the pool");
        std::fputs("Loom: Task_Group created on a thread with no pool\n", stderr);
        std::terminate();
    }
    void* Next_task_address() noexcept
    {
        if (task_count >= inline_task_count)
        {
            const std::size_t block_index = (task_count - inline_task_count) / tasks_per_block;
            assert(block_index <= task_blocks.size() && "Task blocks must be filled in order");
            if (block_index == task_blocks.size()) [[unlikely]]
                task_blocks.push_back(std::make_unique_for_overwrite<Task_Block>());
        }

        std::byte* task_address = Task_address(task_count);
        assert(reinterpret_cast<std::uintptr_t>(task_address) % alignof(Task) == 0
            && "Task storage is misaligned");
        return task_address;
    }
    void Destroy_tasks_and_reset() noexcept
    {
        assert((state.pending_count.load(std::memory_order_relaxed)==0) && "Destroying tasks while some are still pending");
        for (std::size_t task_index = 0; task_index < task_count; ++task_index)
        {
            std::byte* task_address = Task_address(task_index);
            Task* task = std::launder(reinterpret_cast<Task*>(task_address));
            std::destroy_at(task);
        }
        while (ranges != nullptr)
        {
            detail::Range_Header* const next_range = ranges->next;
            detail::Destroy_range(ranges);
            ranges = next_range;
        }
        task_count = 0;
    }

    void Assert_owner_thread() const noexcept
    {
        assert(pool.Current_slot_index() == state.owner_index
            && "Task_Group used from a thread that is not its owner");
        assert(Thread_Pool::Current_task_depth() == creation_depth
            && "Task_Group used from inside a task: a task must create its own group");
    }
    std::byte* Task_address(std::size_t task_index) noexcept
    {
        if (task_index < inline_task_count) return inline_bytes + task_index * sizeof(Task);
        task_index -= inline_task_count;
        return task_blocks[task_index / tasks_per_block]->bytes + (task_index% tasks_per_block) * sizeof(Task);
    }

    template <typename Body>
    detail::Range_Header& Add_range(std::size_t index_begin, std::size_t index_count, std::size_t leaf_count,
                                      std::size_t range_task_count, const Body& body) noexcept
    {
        assert(range_task_count <= INT_MAX
            && "Range has more tasks than pending_count (an int) can hold");
        auto header = detail::Create_range(pool, state, std::addressof(body), index_begin, index_count, leaf_count, range_task_count);
        header->next = ranges;
        ranges = header;
        state.pending_count.fetch_add(static_cast<int>(range_task_count), std::memory_order_relaxed);
        return *header;
    }
    template <typename Body>
    void Submit_leaves (std::size_t index_count, std::size_t leaf_count, const Body& body) noexcept
    {
        detail::Range_Header& header = Add_range(0, index_count, leaf_count, leaf_count, body);
        const bool has_woken = detail::Push_right_halves<Body>(header, 0, leaf_count);

        Task* first_leaf_task = new (detail::Task_address(header, leaf_count - 1))
            Task(detail::Range_Task<Body>{&header, 0, 1}, state);
        pool.Push_or_run(first_leaf_task);

        if (!has_woken) detail::Wake_for_leaves(header, leaf_count);
    }
    template <typename Body>
    friend void detail::Parallel_for_leaves(Thread_Pool&, std::size_t, std::size_t, std::size_t, const Body&);
	Loom::Thread_Pool& pool;
	[[maybe_unused]] std::int32_t creation_depth{0};
	std::vector<std::unique_ptr<Task_Block>> task_blocks;
	detail::Range_Header* ranges{nullptr};
	std::size_t task_count{0};
	Group_State state;
	alignas(Task) std::byte inline_bytes[inline_task_count * sizeof(Task)];

    };
}
