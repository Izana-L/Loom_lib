#include <Loom/Chase_Lev_Deque.hpp>
#include <Loom/Parker.hpp>
#include <Loom/Task.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/detail/Spin_wait.hpp>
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
	std::uint32_t Next_random(std::uint32_t&_random_state) noexcept
	{
        _random_state ^= _random_state << 13;
        _random_state ^= _random_state >> 17;
        _random_state ^= _random_state << 5;
        return _random_state;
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
        for (unsigned index = 0; index < slot_count; ++index)
            slots.push_back(std::make_unique<Slot>(config.min_deque_capacity, index));
        worker_threads.reserve(worker_count);
        try
        {
            for (unsigned index = 0; index < worker_count; ++index)
                worker_threads.emplace_back([this, index] { Worker_loop(index); });
        }
        catch (...)
        {
            Stop_and_join_workers();
            throw;
        }
    }

    Thread_Pool::~Thread_Pool()
    {
        assert(this_thread_identity.joined_pool != this
               && "Thread_Pool destroyed from one of its own threads (a worker or a thread still registered in it)");
        Assert_idle();
        Stop_and_join_workers();
    }
    bool Thread_Pool::Counters_enabled() noexcept
    {
        return counters_enabled;
    }
    Pool_counters Thread_Pool::Counters() const noexcept
    {
        Pool_counters result{};
        if constexpr (counters_enabled)
        {
            for (const std::unique_ptr<Slot>& slot : slots)
            {
                for (std::size_t i = 0; i < pool_counter_count; ++i)
                {
                    result.values[i] += slot->counters[i].load(std::memory_order_relaxed);
                }
            }
        }
        return result;
    }
    void Thread_Pool::Count_event(Slot& slot, Pool_counter counter) noexcept
    {
        if constexpr (counters_enabled)
        {
            assert(&slot == &Self()
                && "Count_event with another thread's slot: count only in your own");
            auto& cell = slot.counters[Counter_index(counter)];
            cell.store( cell.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }

    }
    // ---- Submitting and helping ----
    void Thread_Pool::Schedule_task(Task *task) noexcept
    {
        if (!Push_task(task)) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (searching_worker_count.load() == 0)
            Wake_idle_workers(1);
    }
    bool Thread_Pool::Try_run_one() noexcept
    {
        const unsigned index = Slot_index_of_this_thread();
        assert(index != detail::no_participant &&
                "Try_run_one called from a thread without a slot in this pool: create a Thread_Registration first");
        Slot& self = *slots[index];
        Task* task = self.work_deque.Pop().value_or(nullptr);
        if (!task) task = Find_task_by_stealing(index);
        if (!task) return false;
        const std::int64_t mark = self.work_deque.Bottom_mark();
        Execute(self,task);
        while (auto brought_task = self.work_deque.Pop_above(mark))
        {
            Execute(self, *brought_task);
        }
        return true;
    }
    void Thread_Pool::Park_waiter(const Group_counter& group_counter) noexcept
    {
        Slot& _self = Self();
        assert(Slot_index_of_this_thread() == group_counter.owner_index
            && "Park_waiter called from a thread that does not own the group: the last task wakes the owner's slot, so any other thread would sleep forever");

        _self.is_waiting.store(true);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (group_counter.pending.load() != 0 && !Any_task_queued())
        {
            Count_event(_self, Pool_counter::Waiter_sleeps);
            _self.parker.Park();
            assert(!_self.is_waiting.load()
                && "Returned from Park with the waiting flag still set: Park consumed a stale notice instead of a claim");
        }
        else if (!_self.is_waiting.exchange(false))
            _self.parker.Park();
    }
    void Thread_Pool::Wait_until_done(const Group_counter& group_counter) noexcept
    {
        assert(Slot_index_of_this_thread() == group_counter.owner_index
            && "Wait_until_done called from a thread that does not own the group: only the owner is woken when pending reaches 0");
        Slot& self = Self();
        auto spin = detail::Spin_wait(spin_budget);
        while (group_counter.pending.load(std::memory_order_acquire) != 0)
        {
            if (Try_run_one())
            {
                spin.Reset();
                continue;
            }
            if (!spin.Started())
                Count_event(self, Pool_counter::Waiter_spins);
            if (!spin.Keep_spinning())
            {
                Park_waiter(group_counter);
                spin.Reset();
            }
        }
    }
    bool Thread_Pool::Push_task(Task* task) noexcept
    {
        assert(task->Counter()->pending.load(std::memory_order_relaxed) > 0 && "Task must have pending work");
        auto& self = Self();
        if (self.work_deque.Push(task)) [[likely]]
            return true;
        Count_event(self, Pool_counter::Executed_on_full_deque);
        Execute(self, task);
        return false;
    }
    void Thread_Pool::Wake_for_tasks(unsigned count) noexcept
    {
        if (count == 0) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        Wake_idle_workers(count);
    }

    void Thread_Pool::Wake_for_range(unsigned count, const Group_counter& group_counter) noexcept
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if(count != 0) Wake_idle_workers(count);
        Wake_waiter(Self(), group_counter.owner_index);

    }
    // ---- Startup and shutdown ----
    unsigned Thread_Pool::Resolve_worker_count(std::optional<unsigned> requested_worker_count)noexcept
    {
        if (!requested_worker_count.has_value())
        {
            const unsigned hardware = std::thread::hardware_concurrency();
            const unsigned by_default = hardware > 1 ? hardware - 1 : 1;
            return std::min(max_workers, by_default);
        }
        const unsigned requested = *requested_worker_count;
        assert(requested <= max_workers && "More workers than max_workers (64)");
        return std::min(requested, max_workers);
    }
    void Thread_Pool::Stop_and_join_workers() noexcept
    {
        stopping.store(true);
        for (unsigned index = 0; index < worker_count; ++index)
            slots[index]->parker.Unpark();
        for (std::thread& thread : worker_threads)
            thread.join();
    }

    void Thread_Pool::Assert_idle() const noexcept
    {
        for ([[maybe_unused]] const std::unique_ptr<Slot>& slot : slots)
        {
            assert(!slot->is_registered.load()
                   && "Thread_Pool destroyed while an external thread is still registered: destroy its Thread_Registration first");
            assert(slot->work_deque.Empty()
                   && "Thread_Pool destroyed with pending tasks: every Group must finish waiting before the pool is destroyed");
            assert(!slot->is_waiting.load()
                   && "Thread_Pool destroyed while a thread is marked as sleeping in Tasks_Group::Wait: every Group must finish waiting before the pool is destroyed");
        }
    }
    // ---- Thread identity and registration ----
    unsigned Thread_Pool::Slot_index_of_this_thread() const noexcept
    {
        return this_thread_identity.joined_pool == this ? this_thread_identity.participant_index : detail::no_participant;
    }
    Thread_Pool::Slot& Thread_Pool::Self() noexcept
    {
        const unsigned index = Slot_index_of_this_thread();
        assert(index != detail::no_participant
               && "Called from a thread without a slot in this pool: create a Thread_Registration first");
        return *slots[index];
    }
    unsigned Thread_Pool::Register_current_thread() noexcept
    {
        assert(this_thread_identity.joined_pool == nullptr
               && "Thread already belongs to a Thread_Pool: it is a worker, or it is already registered in this or another pool");

        for (unsigned index = worker_count; index < slot_count; ++index)
        {
            bool expected = false;
            if(slots[index]->is_registered.compare_exchange_strong(expected, true,
                                                                           std::memory_order_acquire,
                                                                           std::memory_order_relaxed))
            {
                assert(slots[index]->work_deque.Empty()
                       && "Acquired an external slot whose deque is not empty: its previous owner released it with pending tasks");
                assert(!slots[index]->is_waiting.load()
                       && "Acquired an external slot whose waiting flag is still set: its previous owner released it while sleeping in Tasks_Group::Wait");
                this_thread_identity.joined_pool = this;
                this_thread_identity.participant_index = index;
                return index;
            }
        }
        return detail::no_participant;
    }

    void Thread_Pool::Unregister_current_thread() noexcept
    {
        assert(Slot_index_of_this_thread() >= worker_count
            && "Thread is not registered as an external thread of this pool: it was never registered,it belongs to another pool, or it is a worker");
        Slot& self   = Self();
        assert(self.work_deque.Empty()
            && "Releasing an external slot with pending tasks: wait for every Group that submitted from this thread before destroying its Thread_Registration");
        assert(self.is_waiting.load() == false
            && "Releasing an external slot with its waiting flag set: the flag must be cleared before Tasks_Group::Wait returns");
        assert(this_thread_identity.task_depth == 0
               && "Releasing an external slot from inside a task: the Thread_Registration must be destroyed outside any task");
        this_thread_identity = detail::Thread_identity{};
        self.is_registered.store(false, std::memory_order_release);
    }
    // ---- Worker loop ----
    void Thread_Pool::Worker_loop(unsigned worker_index) noexcept
    {
        this_thread_identity = detail::Thread_identity{this, worker_index};
        Slot& self = *slots[worker_index];
        while(true)
        {
            while (std::optional<Task*> own_task = self.work_deque.Pop())
            {
                 Execute(self,*own_task);
            }
            Task* task = Search_for_task(worker_index);
            if(!task) return;
            Stop_searching();
            Execute(self,task);
        }
    }
    Task* Thread_Pool::Search_for_task(unsigned worker_index) noexcept
    {
        Start_searching();
        Task* task = nullptr;
        while(true)
        {
           if ((task = Spin_for_task(worker_index))) return task;
           if(stopping.load()) return nullptr;
           if((task = Announce_idle_and_park(worker_index))) return task;
        }
    }
    Task* Thread_Pool::Spin_for_task(unsigned int worker_index) noexcept
    {
        auto spin = detail::Spin_wait(spin_budget);
        while(true)
        {
            if (stopping.load()) return nullptr;
            if (Task* task = Find_task_by_stealing(worker_index)) return task;
            if (!spin.Keep_spinning()) return nullptr;
        }
    }
    Task* Thread_Pool::Announce_idle_and_park(unsigned int worker_index) noexcept
    {

        assert(worker_index< worker_count && "Announce_idle_and_park called with a non-worker index: only workers park, external slots never do");
        Slot& self = *slots[worker_index];
        Parker& own_parker = slots[worker_index]->parker;
        const std::uint64_t own_idle_bit = std::uint64_t{1} << worker_index;
        [[maybe_unused]] const std::uint64_t mask_before_announce = idle_worker_mask.fetch_or(own_idle_bit);
        assert((mask_before_announce & own_idle_bit) == 0 && "Worker's idle bit was already set: a previous park cycle did not clear it");
        [[maybe_unused]] const std::int32_t searching_before_announce = searching_worker_count.fetch_sub(1);
        assert(searching_before_announce>= 1 && "Worker announced idle without being counted as searching: Worker_loop called Announce_idle_and_park twice, or again after a shutdown return");
        Task* stolen_task = Find_task_by_stealing(worker_index);
        if (stolen_task == nullptr)
        {
            Count_event(self, Pool_counter::Worker_sleeps);
            own_parker.Park();
            assert((stopping.load() || (idle_worker_mask.load() & own_idle_bit) == 0)
                   && "Worker returned from Park with its idle bit still set: Park consumed a stale notice instead of a claim");
            return nullptr;

        }
        const std::uint64_t mask_before_cancel = idle_worker_mask.fetch_and(~own_idle_bit);
        if (mask_before_cancel & own_idle_bit)
        {
              Count_event(self, Pool_counter::Worker_sleeps_cancelled);
              Start_searching();
        }
        else
        {
            Count_event(self, Pool_counter::Worker_wakes_while_awake);
            own_parker.Park();
        }
        return stolen_task;
    }
    // ---- Work stealing ----
    Task* Thread_Pool::Find_task_by_stealing(unsigned thief_index) noexcept
    {
        Slot& thief = *slots[thief_index];
        const unsigned last_victim = thief.last_victim;
        if(thief_index != last_victim)
        {
            Task* _stolen_task = Steal_from(thief,last_victim);
            if (_stolen_task)
            {
                Count_event(thief, Pool_counter::Steal_last_victim_hits);
                return _stolen_task;
            }
        }
        std::uint32_t _random_state = Next_random(thief.random_state);
        unsigned _slot =  static_cast<uint32_t>((std::uint64_t{_random_state}* slot_count) >> 32);
        for (unsigned index = 0; index < slot_count; ++index)
        {
            if (++_slot == slot_count) _slot = 0;
            if (thief_index == _slot || _slot == last_victim) continue;
            Task* _stolen_task = Steal_from(thief,_slot);
            if (_stolen_task)
            {
                 thief.last_victim = _slot;
                 return _stolen_task;
            }
        }
        return nullptr;
    }
    Task* Thread_Pool::Steal_from(Slot& self, unsigned victim_index) noexcept
	{
	    assert(victim_index < slot_count);
	    while (true)
		{
            const Task_deque::Steal_result result = slots[victim_index]->work_deque.Steal();
            if (result.status == Steal_status::Stolen)
            {
                Count_event(self, Pool_counter::Steal_successes);
                return result.value;
            }
            if (result.status == Steal_status::Empty)
            {
                return nullptr;
            }
            Count_event(self, Pool_counter::Steal_lost_races);
            detail::Cpu_pause();
		}
	}
	bool Thread_Pool::Any_task_queued() const noexcept
	{
	    for (const std::unique_ptr<Slot>& slot : slots)
		{
		    if(!slot->work_deque.Empty())
						return true;
	    }
		return false;
	}
	// ---- Searching count and wake-ups ----
    void Thread_Pool::Wake_idle_workers(unsigned count) noexcept
    {
        std::uint64_t worker_mask = idle_worker_mask.load();
        while (worker_mask != 0 && count > 0)
        {
            const unsigned i = static_cast<unsigned>(std::countr_zero(worker_mask));
            const std::uint64_t bit = std::uint64_t{1} << i;
            const std::uint64_t previous = idle_worker_mask.fetch_and(~bit);
            if (previous & bit)
            {
                searching_worker_count.fetch_add(1);
                Count_event(Self(), Pool_counter::Worker_wakes);
                slots[i]->parker.Unpark();
                --count;
            }
            worker_mask = previous & ~bit;
        }
    }
    void Thread_Pool::Start_searching() noexcept
    {
        [[maybe_unused]] const std::int32_t previous = searching_worker_count.fetch_add(1);
        assert(previous >= 0 && "searching_worker_count was negative: a searcher was decremented more times than it was counted");
    }
    void Thread_Pool::Stop_searching() noexcept
    {
       const std::int32_t searching_workers = searching_worker_count.fetch_sub(1);
       assert(searching_workers >= 1 && "Stop_searching called by a thread that was not counted as searching");
       if (searching_workers == 1)
       {
           Wake_idle_workers(1);
       }
    }
    // ---- Task execution ----
    void Thread_Pool::Execute(Slot& self,Task* task) noexcept
    {
        assert(task != nullptr && "Run_and_complete called with a null Task");
        Group_counter* group_counter = task->Counter();
        assert(group_counter != nullptr && "Task has no group counter");
        ++this_thread_identity.task_depth;
        task->Run();
        --this_thread_identity.task_depth;
        Count_event(self, Pool_counter::Executed_tasks);
        const unsigned owner = group_counter->owner_index;
        if (group_counter->pending.fetch_sub(1) == 1)
        {
            Wake_waiter(self, owner);
        }
    }
    void Thread_Pool::Wake_waiter(Slot& self, unsigned owner_index) noexcept
    {
        assert(owner_index < slot_count && "Group counter has an owner index outside this pool");
        Slot& waiter = *slots[owner_index];
        if (waiter.is_waiting.load() && waiter.is_waiting.exchange(false))
        {
            Count_event(self, Pool_counter::Waiter_wakes);
            waiter.parker.Unpark();
        }
    }
}
