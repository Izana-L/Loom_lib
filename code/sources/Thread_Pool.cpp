#include "Loom/Chase_Lev_Deque.hpp"
#include "Loom/Parker.hpp"
#include "Loom/Task.hpp"
#include <Loom/Thread_Pool.hpp>
#include <Loom/detail/Spin_wait.hpp>
#include <atomic>
#include <cassert>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <algorithm>
// ---- File-local helpers ----
// the xorshift32 generator used to pick
// the first victim
namespace
{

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
    {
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

        assert(No_external_thread_registered()
               && "Thread_Pool destroyed while an external thread is still registered: destroy its Thread_Registration first");

        assert(All_deques_empty()
               && "Thread_Pool destroyed with pending tasks: every Group must finish waiting before the pool is destroyed");
        Stop_and_join_workers();
        assert(No_thread_waiting()
               && "Thread_Pool destroyed while a thread is marked as sleeping in Tasks_Group::Wait: every Group must finish waiting before the pool is destroyed");
    }

    // ---- Submitting and helping ----
    void Thread_Pool::Schedule_task(Task *task) noexcept
    {
        assert(task->Counter()->pending.load(std::memory_order_relaxed) > 0);
        if (!Self().work_deque.Push(task))
        {
            Execute(task);
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (searching_worker_count.load() == 0)
            Wake_one_idle_worker();
    }
    bool Thread_Pool::Try_run_one() noexcept
    {
        const int index = Slot_index_of_this_thread();
        assert(index != detail::no_participant &&
                "Try_run_one_task called from a thread without a slot in this pool: create a Thread_Registration first");
        Slot& self = *slots[static_cast<size_t>(index)];
        Task* task = self.work_deque.Pop().value_or(nullptr);
        if (!task) task = Find_task_by_stealing(static_cast<unsigned>(index));
        if (!task) return false;
        Execute(task);
        return true;
    }
    void Thread_Pool::Park_waiter(const Group_counter& group_counter) noexcept
    {
        Slot& _self = Self();
        assert(Slot_index_of_this_thread() == group_counter.owner_index
            && "Park_waiter called from a thread that does not own the group: the last task wakes the owner's slot, so any other thread would sleep forever");

        _self.is_waiting.store(true);
        if (group_counter.pending.load() != 0)
        {
            _self.parker.Park();
            assert(!_self.is_waiting.load()
                && "Returned from Park with the waiting flag still set: Park consumed a stale notice instead of a claim");
        }
        else if (!_self.is_waiting.exchange(false))
            _self.parker.Park();
    }
    // ---- Startup and shutdown ----
    unsigned Thread_Pool::Resolve_worker_count(unsigned requested_worker_count)noexcept
    {
            const unsigned hardware = std::thread::hardware_concurrency();
            const unsigned by_default = hardware > 1 ? hardware - 1 : 1;
            if (requested_worker_count == 0)
                return std::min(max_workers, by_default);
            assert(requested_worker_count <= max_workers);
            return std::min(requested_worker_count, max_workers);
    }
    void Thread_Pool::Stop_and_join_workers() noexcept
    {
        stopping.store(true);
        for (unsigned index = 0; index < worker_count; ++index)
            slots[index]->parker.Unpark();
        for (std::thread& thread : worker_threads)
            thread.join();
    }
    bool Thread_Pool::No_external_thread_registered() const noexcept
    {
        for (unsigned index = worker_count; index < slot_count; ++index)
        {
            if(slots[index]->is_registered.load(std::memory_order_acquire))return false;
        }
        return true;
    }
    bool Thread_Pool::All_deques_empty() const noexcept
    {
        for (unsigned index = 0; index < slot_count; ++index)
        {
            if(!slots[index]->work_deque.Empty())return false;
        }
        return true;
    }
    bool Thread_Pool::No_thread_waiting() const noexcept
    {
        for (unsigned index = 0; index < slot_count; ++index)
        {
            if(slots[index]->is_waiting.load())return false;
        }
        return true;
    }
    // ---- Thread identity and registration ----
    int Thread_Pool::Slot_index_of_this_thread() const noexcept
    {
        return this_thread_identity.joined_pool == this ? this_thread_identity.participant_index : detail::no_participant;
    }
    Thread_Pool::Slot& Thread_Pool::Self() noexcept
    {
        const int index = Slot_index_of_this_thread();
        assert(index != detail::no_participant
               && "Called from a thread without a slot in this pool: create a Thread_Registration first");
        return *slots[static_cast<std::size_t>(index)];
    }
    int Thread_Pool::Register_current_thread() noexcept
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
                assert(participants[index]->work_deque.Empty()
                       && "Acquired an external slot whose deque is not empty: its previous owner released it with pending tasks");
                assert(!participants[index]->is_waiting.load()
                       && "Acquired an external slot whose waiting flag is still set: its previous owner released it while sleeping in Tasks_Group::Wait");
                this_thread_identity.joined_pool = this;
                this_thread_identity.participant_index = static_cast<int>(index);
                return static_cast<int>(index);
            }
        }
        return detail::no_participant;
    }

    void Thread_Pool::Unregister_current_thread() noexcept
    {
        assert(Participant_index_of_this_thread() >= static_cast<int>(worker_count)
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
        this_thread_identity = detail::Thread_identity{this, static_cast<std::int32_t>(worker_index)};
        Slot& self = *slots[worker_index];
        while(true)
        {
            while (std::optional<Task*> own_task = self.work_deque.Pop())
            {
                 Execute(*own_task);
            }
            Task* task = Search_for_task(worker_index);
            if(!task) return;
            Stop_searching();
            Execute(task);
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
        for (unsigned round = 0; round < detail::spin_total_rounds; ++round)
            {
                if (stopping.load()) return nullptr;
                if (Task* task = Find_task_by_stealing(worker_index)) return task;
                if (round + 1 == detail::spin_total_rounds) break;
                detail::Back_off(round);
            }
            return nullptr;
    }
    Task* Thread_Pool::Announce_idle_and_park(unsigned int worker_index) noexcept
    {
        assert(worker_index< worker_count && "Announce_idle_and_park called with a non-worker index: only workers park, external slots never do");
        Parker& own_parker = slots[worker_index]->parker;
        const std::uint64_t own_idle_bit = std::uint64_t{1} << worker_index;
        [[maybe_unused]] const std::uint64_t mask_before_announce = idle_worker_mask.fetch_or(own_idle_bit);
        assert((mask_before_announce & own_idle_bit) == 0 && "Worker's idle bit was already set: a previous park cycle did not clear it");
        [[maybe_unused]] const std::int32_t searching_before_announce = searching_worker_count.fetch_sub(1);
        assert(searching_before_announce>= 1 && "Worker announced idle without being counted as searching: Worker_loop called Announce_idle_and_park twice, or again after a shutdown return");
        Task* stolen_task = Find_task_by_stealing(worker_index);
        if (stolen_task == nullptr)
        {
            own_parker.Park();
            assert((shutdown_requested.load() || (idle_worker_mask.load() & own_idle_bit) == 0)
                   && "Worker returned from Park with its idle bit still set: Park consumed a stale notice instead of a claim");
            return nullptr;

        }
        const std::uint64_t mask_before_cancel = idle_worker_mask.fetch_and(~own_idle_bit);
        if (mask_before_cancel & own_idle_bit)
        {
              Start_searching();
        }
        else
        {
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
            Task* _stolen_task = Steal_from(last_victim);
            if (_stolen_task) return _stolen_task;
        }
        std::uint32_t _random_state = Next_random(thief.random_state);
        unsigned _slot =  static_cast<uint32_t>((std::uint64_t{_random_state}* slot_count) >> 32);
        for (unsigned index = 0; index < slot_count; ++index)
        {
            if (++_slot == slot_count) _slot = 0;
            if (thief_index == _slot || _slot == last_victim) continue;
            Task* _stolen_task = Steal_from(_slot);
            if (_stolen_task)
            {
                 thief.last_victim = _slot;
                 return _stolen_task;
            }
        }
        return nullptr;
    }
    Task* Thread_Pool::Steal_from(unsigned victim_index) noexcept
	{
	    assert(victim_index < participant_count);
	    while (true)
		{
            const Task_deque::Steal_result result = slots[victim_index]->work_deque.Steal();///////////////////////////////////////
            if (result.status != Steal_status::Lost_race) return result.value;
            detail::Cpu_pause();
		}
	}
	// ---- Searching count and wake-ups ----
    void Thread_Pool::Wake_one_idle_worker() noexcept
    {
        std::uint64_t worker_mask = idle_worker_mask.load();
        while (worker_mask != 0)
        {
            const unsigned i = static_cast<unsigned>(std::countr_zero(worker_mask));
            const std::uint64_t bit = std::uint64_t{1} << i;
            const std::uint64_t previous = idle_worker_mask.fetch_and(~bit);
            if (previous & bit)
            {
                searching_worker_count.fetch_add(1);
                slots[i]->parker.Unpark();
                return;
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
           Wake_one_idle_worker();
       }
    }
    // ---- Task execution ----
    void Thread_Pool::Execute(Task* task) noexcept
    {
        assert(task != nullptr && "Run_and_complete called with a null Task");
        Group_counter* group_counter = task->Counter();
        assert(group_counter != nullptr && "Task has no group counter");
        ++this_thread_identity.task_depth;
        task->Run();
        --this_thread_identity.task_depth;
        const std::size_t owner = static_cast<size_t>(group_counter->owner_index);
        assert(group_counter->owner_index >= 0 && owner < participant_count
               && "Group counter has an owner index outside this pool");
        if (group_counter->pending.fetch_sub(1) == 1)
        {
            Slot& waiter = *slots[owner];
            if (waiter.is_waiting.load() && waiter.is_waiting.exchange(false))
                waiter.parker.Unpark();
        }
    }

}
