#include <Loom/Chase_Lev_Deque.hpp>
#include <Loom/Parker.hpp>
#include <Loom/Task.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/detail/Spin_Wait.hpp>
#include <atomic>
#include <cassert>
#include <bit>
#include <cstdint>
#include <optional>
#include <algorithm>


#ifndef LOOM_POOL_COUNTERS
#  ifdef NDEBUG
#    define LOOM_POOL_COUNTERS 0
#  else
#    define LOOM_POOL_COUNTERS 1
#  endif
#endif

// ---- File-local helpers ----
// the xorshift32 generator used to pick
// the first victim
namespace
{
    constexpr bool counters_enabled = LOOM_POOL_COUNTERS != 0;
	std::uint32_t Next_random(std::uint32_t& random_state) noexcept
	{
        random_state ^= random_state << 13;
        random_state ^= random_state >> 17;
        random_state ^= random_state << 5;
        return random_state;
	}

}

namespace Loom
{
    // ---- Construction and destruction ----
    Thread_Pool::Thread_Pool(const Pool_Config& config):worker_count(Resolve_worker_count(config.requested_worker_count))
                                                                     ,slot_count(worker_count + config.max_external_threads)
                                                                     ,spin_budget(config.spin_budget)
                                                                     ,leaves_per_thread(config.leaves_per_thread)
    {
        assert(config.spin_budget >= std::chrono::microseconds::zero()
            && "Pool_Config::spin_budget is negative: use 0 to park as soon as there is nothing to do");
        assert(slot_count >= 1 && "No slots: ask for at least one worker or one external thread");
        slots.reserve(slot_count);
        for (unsigned slot_index = 0; slot_index < slot_count; ++slot_index)
            slots.push_back(std::make_unique<Slot>(config.min_deque_capacity, slot_index));
        worker_threads.reserve(worker_count);
        try
        {
            for (unsigned worker_index = 0; worker_index < worker_count; ++worker_index)
                worker_threads.emplace_back([this, worker_index] { Worker_loop(worker_index); });
        }
        catch (...)
        {
            Stop_and_join_workers();
            throw;
        }
    }

    Thread_Pool::~Thread_Pool()
    {
        assert(current_thread.pool != this
               && "Thread_Pool destroyed from one of its own threads (a worker or a thread still registered in it)");
        Assert_ready_to_destroy();
        Stop_and_join_workers();
    }
    bool Thread_Pool::Counters_enabled() noexcept
    {
        return counters_enabled;
    }
    Pool_Counters Thread_Pool::Counters() const noexcept
    {
        Pool_Counters result{};
        if constexpr (counters_enabled)
        {
            for (const std::unique_ptr<Slot>& slot : slots)
            {
                for (std::size_t event_index = 0; event_index < pool_event_count; ++event_index)
                {
                    result.values[event_index] += slot->counters[event_index].load(std::memory_order_relaxed);
                }
            }
        }
        return result;
    }
    void Thread_Pool::Count_event(Slot& self, Pool_Event event) noexcept
    {
        if constexpr (counters_enabled)
        {
            assert(&self == &Self()
                && "Count_event with another thread's slot: count only in your own");
            auto& counter = self.counters[Event_index(event)];
            counter.store( counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
    // ---- Submitting and helping ----
    void Thread_Pool::Schedule(Task *task) noexcept
    {
        if (!Push_or_run(task)) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (searching_worker_count.load() == 0)
            Wake_workers(1);
    }
    bool Thread_Pool::Try_run_task() noexcept
    {
        const unsigned slot_index = Slot_index_of_this_thread();
        assert(slot_index != detail::no_slot &&
                "Try_run_one called from a thread without a slot in this pool: create a Thread_Registration first");
        Slot& self = *slots[slot_index];
        Task* task = self.work_deque.Pop().value_or(nullptr);
        if (!task) task = Try_steal(slot_index);
        if (!task) return false;
        const std::int64_t bottom_mark = self.work_deque.Bottom_mark();
        Execute(self,task);
        while (auto spawned_task = self.work_deque.Pop_above(bottom_mark))
        {
            Execute(self, *spawned_task);
        }
        return true;
    }
    void Thread_Pool::Park_owner(const Group_State& group_counter) noexcept
    {
        Slot& self = Self();
        assert(Slot_index_of_this_thread() == group_counter.owner_index
            && "Park_waiter called from a thread that does not own the group: the last task wakes the owner's slot, so any other thread would sleep forever");

        self.needs_wake.store(true);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (group_counter.pending_count.load() != 0 && !Any_task_queued())
        {
            Count_event(self, Pool_Event::Waiter_sleeps);
            self.parker.Park();
            assert(!self.needs_wake.load()
                && "Returned from Park with the waiting flag still set: Park consumed a stale notice instead of a claim");
        }
        else if (!self.needs_wake.exchange(false))
            self.parker.Park();
    }
    void Thread_Pool::Wait_until_done(const Group_State& group_counter) noexcept
    {
        assert(Slot_index_of_this_thread() == group_counter.owner_index
            && "Wait_until_done called from a thread that does not own the group: only the owner is woken when pending reaches 0");
        Slot& self = Self();
        auto spin = detail::Spin_Wait(spin_budget);
        while (group_counter.pending_count.load(std::memory_order_acquire) != 0)
        {
            if (Try_run_task())
            {
                spin.Reset();
                continue;
            }
            if (!spin.Has_started())
                Count_event(self, Pool_Event::Waiter_spins);
            if (!spin.Spin_once())
            {
                Park_owner(group_counter);
                spin.Reset();
            }
        }
    }
    bool Thread_Pool::Push_or_run(Task* task) noexcept
    {
        assert(task->Group()->pending_count.load(std::memory_order_relaxed) > 0 && "Task must have pending work");
        auto& self = Self();
        if (self.work_deque.Push(task)) [[likely]]
            return true;
        Count_event(self, Pool_Event::Executed_on_full_deque);
        Execute(self, task);
        return false;
    }
    void Thread_Pool::Wake_workers_after_push(unsigned count) noexcept
    {
        if (count == 0) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        Wake_workers(count);
    }

    void Thread_Pool::Wake_workers_and_owner(unsigned count, const Group_State& group_counter) noexcept
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if(count != 0) Wake_workers(count);
        Wake_owner(Self(), group_counter.owner_index);

    }
    // ---- Startup and shutdown ----
    unsigned Thread_Pool::Resolve_worker_count(std::optional<unsigned> requested_worker_count)noexcept
    {
        if (!requested_worker_count.has_value())
        {
            const unsigned hardware_thread_count = std::thread::hardware_concurrency();
            const unsigned default_worker_count = hardware_thread_count > 1 ? hardware_thread_count - 1 : 1;
            return std::min(max_workers, default_worker_count);
        }
        const unsigned requested_count = *requested_worker_count;
        assert(requested_count <= max_workers && "More workers than max_workers (64)");
        return std::min(requested_count, max_workers);
    }
    void Thread_Pool::Stop_and_join_workers() noexcept
    {
        is_stopping.store(true);
        for (unsigned worker_index = 0; worker_index < worker_count; ++worker_index)
            slots[worker_index]->parker.Unpark();
        for (std::thread& thread : worker_threads)
            thread.join();
    }

    void Thread_Pool::Assert_ready_to_destroy() const noexcept
    {
        for ([[maybe_unused]] const std::unique_ptr<Slot>& slot : slots)
        {
            assert(!slot->is_registered.load()
                   && "Thread_Pool destroyed while an external thread is still registered: destroy its Thread_Registration first");
            assert(slot->work_deque.Is_empty()
                   && "Thread_Pool destroyed with pending tasks: every Group must finish waiting before the pool is destroyed");
            assert(!slot->needs_wake.load()
                   && "Thread_Pool destroyed while a thread is marked as sleeping in Tasks_Group::Wait: every Group must finish waiting before the pool is destroyed");
        }
    }
    // ---- Thread identity and registration ----
    unsigned Thread_Pool::Slot_index_of_this_thread() const noexcept
    {
        return current_thread.pool == this ? current_thread.slot_index : detail::no_slot;
    }
    Thread_Pool::Slot& Thread_Pool::Self() noexcept
    {
        const unsigned slot_index = Slot_index_of_this_thread();
        assert(slot_index != detail::no_slot
               && "Called from a thread without a slot in this pool: create a Thread_Registration first");
        return *slots[slot_index];
    }
    unsigned Thread_Pool::Register_current_thread() noexcept
    {
        assert(current_thread.pool == nullptr
               && "Thread already belongs to a Thread_Pool: it is a worker, or it is already registered in this or another pool");

        for (unsigned slot_index = worker_count; slot_index < slot_count; ++slot_index)
        {
            bool expected = false;
            if(slots[slot_index]->is_registered.compare_exchange_strong(expected, true,
                                                                           std::memory_order_acquire,
                                                                           std::memory_order_relaxed))
            {
                assert(slots[slot_index]->work_deque.Is_empty()
                       && "Acquired an external slot whose deque is not empty: its previous owner released it with pending tasks");
                assert(!slots[slot_index]->needs_wake.load()
                       && "Acquired an external slot whose waiting flag is still set: its previous owner released it while sleeping in Tasks_Group::Wait");
                current_thread.pool = this;
                current_thread.slot_index = slot_index;
                return slot_index;
            }
        }
        return detail::no_slot;
    }

    void Thread_Pool::Unregister_current_thread() noexcept
    {
        assert(Slot_index_of_this_thread() >= worker_count
            && "Thread is not registered as an external thread of this pool: it was never registered,it belongs to another pool, or it is a worker");
        Slot& self   = Self();
        assert(self.work_deque.Is_empty()
            && "Releasing an external slot with pending tasks: wait for every Group that submitted from this thread before destroying its Thread_Registration");
        assert(self.needs_wake.load() == false
            && "Releasing an external slot with its waiting flag set: the flag must be cleared before Tasks_Group::Wait returns");
        assert(current_thread.task_depth == 0
               && "Releasing an external slot from inside a task: the Thread_Registration must be destroyed outside any task");
        current_thread = detail::Thread_Identity{};
        self.is_registered.store(false, std::memory_order_release);
    }
    // ---- Worker loop ----
    void Thread_Pool::Worker_loop(unsigned worker_index) noexcept
    {
        current_thread = detail::Thread_Identity{this, worker_index};
        Slot& self = *slots[worker_index];
        while(true)
        {
            while (std::optional<Task*> own_task = self.work_deque.Pop())
            {
                 Execute(self,*own_task);
            }
            Task* task = Search_for_task(worker_index);
            if(!task) return;
            Hand_off_search();
            Execute(self,task);
        }
    }
    Task* Thread_Pool::Search_for_task(unsigned worker_index) noexcept
    {
        Start_search();
        Task* task = nullptr;
        while(true)
        {
           if ((task = Spin_for_task(worker_index))) return task;
           if(is_stopping.load()) return nullptr;
           if((task = Park_worker(worker_index))) return task;
        }
    }
    Task* Thread_Pool::Spin_for_task(unsigned int worker_index) noexcept
    {
        auto spin = detail::Spin_Wait(spin_budget);
        while(true)
        {
            if (is_stopping.load()) return nullptr;
            if (Task* task = Try_steal(worker_index)) return task;
            if (!spin.Spin_once()) return nullptr;
        }
    }
    Task* Thread_Pool::Park_worker(unsigned int worker_index) noexcept
    {

        assert(worker_index< worker_count && "Announce_idle_and_park called with a non-worker index: only workers park, external slots never do");
        Slot& self = *slots[worker_index];
        Parker& own_parker = slots[worker_index]->parker;
        const std::uint64_t own_idle_bit = std::uint64_t{1} << worker_index;
        [[maybe_unused]] const std::uint64_t mask_before_announce = idle_worker_mask.fetch_or(own_idle_bit);
        assert((mask_before_announce & own_idle_bit) == 0 && "Worker's idle bit was already set: a previous park cycle did not clear it");
        [[maybe_unused]] const std::int32_t searching_before_announce = searching_worker_count.fetch_sub(1);
        assert(searching_before_announce>= 1 && "Worker announced idle without being counted as searching: Worker_loop called Announce_idle_and_park twice, or again after a shutdown return");
        Task* stolen_task = Try_steal(worker_index);
        if (stolen_task == nullptr)
        {
            Count_event(self, Pool_Event::Worker_sleeps);
            own_parker.Park();
            assert((is_stopping.load() || (idle_worker_mask.load() & own_idle_bit) == 0)
                   && "Worker returned from Park with its idle bit still set: Park consumed a stale notice instead of a claim");
            return nullptr;

        }
        const std::uint64_t mask_before_cancel = idle_worker_mask.fetch_and(~own_idle_bit);
        if (mask_before_cancel & own_idle_bit)
        {
              Count_event(self, Pool_Event::Worker_sleeps_cancelled);
              Start_search();
        }
        else
        {
            Count_event(self, Pool_Event::Worker_wakes_while_awake);
            own_parker.Park();
        }
        return stolen_task;
    }
    // ---- Work stealing ----
    Task* Thread_Pool::Try_steal(unsigned thief_index) noexcept
    {
        Slot& thief = *slots[thief_index];
        const unsigned last_victim_index = thief.last_victim_index;
        if(thief_index != last_victim_index)
        {
            Task* stolen_task = Steal_from(thief,last_victim_index);
            if (stolen_task)
            {
                Count_event(thief, Pool_Event::Steal_last_victim_hits);
                return stolen_task;
            }
        }
        std::uint32_t random_value = Next_random(thief.random_state);
        unsigned victim_index =  static_cast<uint32_t>((std::uint64_t{random_value}* slot_count) >> 32);
        for (unsigned attempt = 0; attempt < slot_count; ++attempt)
        {
            if (++victim_index == slot_count) victim_index = 0;
            if (thief_index == victim_index || victim_index == last_victim_index) continue;
            Task* stolen_task = Steal_from(thief,victim_index);
            if (stolen_task)
            {
                 thief.last_victim_index = victim_index;
                 return stolen_task;
            }
        }
        return nullptr;
    }
    Task* Thread_Pool::Steal_from(Slot& thief, unsigned victim_index) noexcept
	{
	    assert(victim_index < slot_count);
	    while (true)
		{
            const Task_Deque::Steal_Result result = slots[victim_index]->work_deque.Steal();
            if (result.status == Steal_Status::Stolen)
            {
                Count_event(thief, Pool_Event::Steal_successes);
                return result.value;
            }
            if (result.status == Steal_Status::Empty)
            {
                return nullptr;
            }
            Count_event(thief, Pool_Event::Steal_lost_races);
            detail::Cpu_pause();
		}
	}
	bool Thread_Pool::Any_task_queued() const noexcept
	{
	    for (const std::unique_ptr<Slot>& slot : slots)
		{
		    if(!slot->work_deque.Is_empty())
						return true;
	    }
		return false;
	}
	// ---- Searching count and wake-ups ----
    void Thread_Pool::Wake_workers(unsigned wake_count) noexcept
    {
        std::uint64_t idle_mask = idle_worker_mask.load();
        while (idle_mask != 0 && wake_count > 0)
        {
            const unsigned worker_index = static_cast<unsigned>(std::countr_zero(idle_mask));
            const std::uint64_t idle_bit = std::uint64_t{1} << worker_index;
            const std::uint64_t mask_before = idle_worker_mask.fetch_and(~idle_bit);
            if (mask_before & idle_bit)
            {
                searching_worker_count.fetch_add(1);
                Count_event(Self(), Pool_Event::Worker_wakes);
                slots[worker_index]->parker.Unpark();
                --wake_count;
            }
            idle_mask = mask_before & ~idle_bit;
        }
    }
    void Thread_Pool::Start_search() noexcept
    {
        [[maybe_unused]] const std::int32_t searching_before = searching_worker_count.fetch_add(1);
        assert(searching_before >= 0 && "searching_worker_count was negative: a searcher was decremented more times than it was counted");
    }
    void Thread_Pool::Hand_off_search() noexcept
    {
       const std::int32_t searching_before = searching_worker_count.fetch_sub(1);
       assert(searching_before >= 1 && "Stop_searching called by a thread that was not counted as searching");
       if (searching_before == 1)
       {
           Wake_workers(1);
       }
    }
    // ---- Task execution ----
    void Thread_Pool::Execute(Slot& self,Task* task) noexcept
    {
        assert(task != nullptr && "Run_and_complete called with a null Task");
        Group_State* group = task->Group();
        assert(group != nullptr && "Task has no group counter");
        ++current_thread.task_depth;
        task->Run();
        --current_thread.task_depth;
        Count_event(self, Pool_Event::Executed_tasks);
        const unsigned owner_index = group->owner_index;
        if (group->pending_count.fetch_sub(1) == 1)
        {
            Wake_owner(self, owner_index);
        }
    }
    void Thread_Pool::Wake_owner(Slot& self, unsigned owner_index) noexcept
    {
        assert(owner_index < slot_count && "Group counter has an owner index outside this pool");
        Slot& owner = *slots[owner_index];
        if (owner.needs_wake.load() && owner.needs_wake.exchange(false))
        {
            Count_event(self, Pool_Event::Waiter_wakes);
            owner.parker.Unpark();
        }
    }
}
