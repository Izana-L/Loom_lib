#include "Loom/Chase_Lev_Deque.hpp"
#include "Loom/Parker.hpp"
#include "Loom/Task.hpp"
#include <Loom/Thread_Pool.hpp>
#include <atomic>
#include <cassert>
#include <bit>
#include <cstddef>
#include <cstdint>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
	#define LOOM_CPU_X86 1
	#include <immintrin.h>       // _mm_pause
#elif defined(_M_ARM64)
	#define LOOM_CPU_MSVC_ARM64 1
	#include <intrin.h>          // __isb
#elif defined(__aarch64__)
	#define LOOM_CPU_ARM64 1
#endif
// ---- File-local helpers ----
// CPU pause instruction for each platform, the xorshift32 generator used to pick
// the first victim, and the spin back-off schedule (growing pauses first, then yields).
namespace
{

	void Cpu_pause() noexcept
	{
#if defined(LOOM_CPU_X86)
		_mm_pause();
#elif defined(LOOM_CPU_MSVC_ARM64)
		__isb(_ARM64_BARRIER_SY);
#elif defined(LOOM_CPU_ARM64)
		__asm__ __volatile__("isb" ::: "memory");
#endif

	}
	std::uint32_t Next_random(std::uint32_t&_random_state) noexcept
	{
        _random_state ^= _random_state << 13;
        _random_state ^= _random_state >> 17;
        _random_state ^= _random_state << 5;
        return _random_state;
	}
    constexpr unsigned spin_pause_rounds = 6;
    constexpr unsigned spin_yield_rounds = 3;
    constexpr unsigned spin_total_rounds = spin_pause_rounds + spin_yield_rounds;
    static_assert(spin_pause_rounds < 32, "1u << round would overflow");
    static_assert(spin_total_rounds > 0, "Spin_for_task needs at least one round");

    void Back_off(unsigned round) noexcept
    {
        if (round < spin_pause_rounds)
        {
            const unsigned pause_count = 1u << round;
            for (unsigned i = 0; i < pause_count; ++i) Cpu_pause();
        }
        else
        {
            std::this_thread::yield();
        }
    }

}

namespace Loom
{
    // ---- Construction and destruction ----
    Thread_Pool::Thread_Pool(const Pool_Config& config):worker_count(Resolve_worker_count(config.requested_worker_count))
                                                                     ,participant_count(worker_count + config.max_external_threads)
    {
        participants.reserve(participant_count);
        for (unsigned index = 0; index < participant_count; ++index)
            participants.push_back(std::make_unique<Participant>(config.min_deque_capacity, index));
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
    }

    // ---- Submitting and helping ----
    void Thread_Pool::Schedule_task(Task *task) noexcept
    {
        const int index = Participant_index_of_this_thread();
        assert(index != detail::no_participant &&
                "Schedule_task called from a thread without a slot in this pool: create a Thread_Registration first");
        assert(task->Pending()->load(std::memory_order_relaxed) > 0);
        if (!participants[static_cast<size_t>(index)]->work_deque.Push(task))
        {
            Run_and_complete(task);
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (searching_worker_count.load() == 0)
            Wake_one_idle_worker();
    }
    bool Thread_Pool::Try_run_one_task() noexcept
    {
        const int index = Participant_index_of_this_thread();
        assert(index != detail::no_participant &&
                "Try_run_one_task called from a thread without a slot in this pool: create a Thread_Registration first");
        Participant& self = *participants[static_cast<size_t>(index)];
        Task* task = self.work_deque.Pop().value_or(nullptr);
        if (!task) task = Find_task_by_stealing(static_cast<unsigned>(index));
        if (!task) return false;
        Run_and_complete(task);
        return true;
    }
    // ---- Startup and shutdown ----
    unsigned Thread_Pool::Resolve_worker_count(unsigned requested_worker_count)noexcept
    {
            const unsigned hardware = std::thread::hardware_concurrency();
            const unsigned by_default = hardware > 1 ? hardware - 1 : 1; // -3
            if (requested_worker_count == 0)
                return std::min(max_workers, by_default);
            assert(requested_worker_count <= max_workers);
            return requested_worker_count;
    }
    void Thread_Pool::Stop_and_join_workers() noexcept
    {
        shutdown_requested.store(true);
        for (unsigned index = 0; index < worker_count; ++index)
            participants[index]->parker.Unpark();
        for (std::thread& thread : worker_threads)
            thread.join();
    }
    bool Thread_Pool::No_external_thread_registered() const noexcept
    {
        for (unsigned index = worker_count; index < participant_count; ++index)
        {
            if(participants[index]->is_registered.load(std::memory_order_acquire))return false;
        }
        return true;
    }
    bool Thread_Pool::All_deques_empty() const noexcept
    {
        for (unsigned index = 0; index < participant_count; ++index)
        {
            if(!participants[index]->work_deque.Empty())return false;
        }
        return true;
    }
    // ---- Thread identity and registration ----
    int Thread_Pool::Participant_index_of_this_thread() const noexcept
    {
        return this_thread_identity.joined_pool == this ? this_thread_identity.participant_index : detail::no_participant;
    }

    int Thread_Pool::Register_current_thread() noexcept
    {
        assert(this_thread_identity.joined_pool == nullptr
               && "Thread already belongs to a Thread_Pool: it is a worker, or it is already registered in this or another pool");

        for (unsigned index = worker_count; index < participant_count; ++index)
        {
            bool expected = false;
            if(participants[index]->is_registered.compare_exchange_strong(expected, true,
                                                                           std::memory_order_acquire,
                                                                           std::memory_order_relaxed))
            {
                assert(participants[index]->work_deque.Empty()
                       && "Acquired an external slot whose deque is not empty: its previous owner released it with pending tasks");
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
        unsigned released_index = static_cast<unsigned>(this_thread_identity.participant_index);
        assert(participants[released_index]->work_deque.Empty()
               && "Releasing an external slot with pending tasks: wait for every Group that submitted from this thread before destroying its Thread_Registration");
        this_thread_identity = detail::Thread_identity{};
        participants[released_index]->is_registered.store(false, std::memory_order_release);
    }
    // ---- Worker loop ----
    void Thread_Pool::Worker_loop(unsigned worker_index) noexcept
    {
        this_thread_identity = detail::Thread_identity{this, static_cast<std::int32_t>(worker_index)};
        Participant& self = *participants[worker_index];
        while(true)
        {
            while (std::optional<Task*> own_task = self.work_deque.Pop())
            {
                 Run_and_complete(*own_task);
            }

            if(shutdown_requested.load()) return;

            Task* task = Search_for_task(worker_index);
            if(!task) return;
            Stop_searching();
            Run_and_complete(task);
        }
    }
    Task* Thread_Pool::Search_for_task(unsigned worker_index) noexcept
    {
        Start_searching();
        Task* task = nullptr;
        while(true)
        {
           if ((task = Spin_for_task(worker_index))) return task;
           if(shutdown_requested.load()) return nullptr;
           if((task = Announce_idle_and_park(worker_index))) return task;
        }
    }
    Task* Thread_Pool::Spin_for_task(unsigned int worker_index) noexcept
    {
        for (unsigned round = 0; round < spin_total_rounds; ++round)
            {
                if (shutdown_requested.load()) return nullptr;
                if (Task* task = Find_task_by_stealing(worker_index)) return task;
                if (round + 1 == spin_total_rounds) break;
                Back_off(round);
            }
            return nullptr;
    }
    Task* Thread_Pool::Announce_idle_and_park(unsigned int worker_index) noexcept
    {
        assert(worker_index< worker_count && "Announce_idle_and_park called with a non-worker index: only workers park, external slots never do");
        Parker& own_parker = participants[worker_index]->parker;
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
        Participant& thief = *participants[thief_index];
        const unsigned last_victim = thief.last_successful_victim;
        if(thief_index != last_victim)
        {
            Task* _stolen_task = Steal_from(last_victim);
            if (_stolen_task) return _stolen_task;
        }
        std::uint32_t _random_state = Next_random(thief.random_state);
        unsigned _slot =  static_cast<uint32_t>((std::uint64_t{_random_state}* participant_count) >> 32);
        for (unsigned index = 0; index < participant_count; ++index)
        {
            if (++_slot == participant_count) _slot = 0;
            if (thief_index == _slot || _slot == last_victim) continue;
            Task* _stolen_task = Steal_from(_slot);
            if (_stolen_task)
            {
                 thief.last_successful_victim = _slot;
                 return _stolen_task;
            }
        }
        return nullptr;
    }
    Task* Thread_Pool::Steal_from(unsigned victim_index) noexcept
	{
	    assert(victim_index < participant_count);
	    Task_deque::Steal_result result{Steal_status::Empty};
		do
		{   result = participants[victim_index]->work_deque.Steal();
            if (result.status == Steal_status::Lost_race) Cpu_pause();
		}
		while (result.status == Steal_status::Lost_race);
		if (result.status == Steal_status::Empty) return nullptr;
		return result.value;
	}
	// ---- Searching count and wake-ups ----
    bool Thread_Pool::Wake_one_idle_worker() noexcept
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
                participants[i]->parker.Unpark();
                return true;
            }
            worker_mask = previous & ~bit;
        }
        return false;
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
    void Thread_Pool::Run_and_complete(Task* task) noexcept
    {
            assert(task != nullptr && "Run_and_complete called with a null Task");
            std::atomic<int>* group_pending = task->Pending();
            assert(group_pending != nullptr && "Task has no pending counter");
            task->Run();
            group_pending->fetch_sub(1,std::memory_order_release);
    }

}
