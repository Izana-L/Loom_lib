#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <cassert>
#include <Loom/Task.hpp>
#include <Loom/Chase_Lev_Deque.hpp>
#include <Loom/Parker.hpp>
#include <Loom/detail/Cache_line.hpp>
#include <thread>
#include <vector>
#include <memory>
#include <atomic>
#include <optional>
#include <chrono>

namespace Loom
{
    using Task_deque = Chase_Lev_Deque<Task*>;
    class Thread_Pool;
    struct Pool_Config
    {
        std::optional<unsigned> requested_worker_count;
        unsigned max_external_threads = 4;
        std::int64_t min_deque_capacity = 1024;
        std::chrono::microseconds spin_budget{30};
        unsigned leaves_per_thread = 8;
    };
    enum class Pool_counter : unsigned
    {
        // ---- Execution ----
        Executed_tasks,            // Every call to Execute, whatever its source. Counted by the executing thread after Run() and before decrementing pending.
        Executed_on_full_deque,    // Tasks run inside Schedule_task because the deque was full. Subset of Executed_tasks.

        // ---- Stealing ----
        Steal_successes,           // Steals that returned Stolen, including the final round before parking and those made from Try_run_one.
        Steal_last_victim_hits,    // Successful steals from the remembered last victim. Subset of Steal_successes.
        Steal_lost_races,          // Every Lost_race result, that is, every retry on the same victim.

        // ---- Worker sleep ----
        Worker_sleeps,             // Park() calls after an empty final round: the worker really went to sleep.
        Worker_sleeps_cancelled,   // Final round found a task and the idle bit was still set: nobody had claimed the worker.
        Worker_wakes,              // Idle bits won in Wake_one_idle_worker. Counted by the waker before Unpark(). Excludes shutdown unparks.
        Worker_wakes_while_awake,  // Final round found a task but the idle bit was already cleared: the Unpark() is only consumed. Subset of Worker_wakes.

        // ---- Waiter sleep ----
        Waiter_sleeps,             // Park() calls in Park_waiter with pending != 0: the waiter really went to sleep.
        Waiter_wakes,              // Waiters woken by the thread that brought pending to 0 and won the exchange. Counted before Unpark().
        Waiter_spins,

        Count                      // Not a counter: the number of counters.
    };

    constexpr std::size_t Counter_index(Pool_counter counter) noexcept
    {
        return static_cast<std::size_t>(counter);
    }
    inline constexpr std::size_t pool_counter_count = Counter_index(Pool_counter::Count);

    struct Pool_counters
    {
        std::array<std::uint64_t, pool_counter_count> values{};

        std::uint64_t operator[](Pool_counter counter) const noexcept
        {
            assert(Counter_index(counter) < pool_counter_count );
            return values[Counter_index(counter)];
        }
    };
    inline Pool_counters operator-(const Pool_counters& after, const Pool_counters& before) noexcept
    {
        Pool_counters result{};
        for (std::size_t i = 0;i < pool_counter_count ;++i)
        {
            assert(after.values[i] >= before.values[i]&& "Counter went backwards: arguments swapped or snapshots from different pools");
            result.values[i] = after.values[i] - before.values[i];
        }
        return result;
    }
    namespace detail
    {
        inline constexpr unsigned no_participant = ~0u;

        struct Thread_identity
        {
            Thread_Pool* joined_pool = nullptr;
            unsigned participant_index = no_participant;
            std::int32_t task_depth = 0;
        };
    }

    class Thread_Pool
    {
         friend class Thread_Registration;

    public:

        // ---- Construction and destruction ----
        // Builds the participant slots and launches the worker threads last.
        // The pool is neither copyable nor movable. Destroying it requires an idle pool:
        // no pending tasks and no external thread still registered.
        explicit Thread_Pool(const Pool_Config& config = {});
        ~Thread_Pool();
        Thread_Pool(const Thread_Pool&) = delete;
        Thread_Pool& operator=(const Thread_Pool&) = delete;

        // ---- Submitting and helping ----
        // Entry points for threads that own a slot in this pool (workers and registered threads).
        // Schedule_task pushes to the caller's own deque, or runs the task inline if it is full.
        // Try_run_one_task lets a waiting thread help with pending work instead of blocking.
        void Schedule_task(Task* task) noexcept;
        bool Try_run_one() noexcept;
        void Park_waiter(const Group_counter& group_counter) noexcept;
        void Wait_until_done(const Group_counter& group_counter) noexcept;
        bool Push_task(Task* task) noexcept;
        void Wake_for_tasks(unsigned count) noexcept;
        void Wake_for_range(unsigned count, const Group_counter& group_counter) noexcept;
        // ---- Queries ----
        // Cheap read-only accessors, safe to call from any thread.
        static Thread_Pool* Pool_of_this_thread() noexcept{return this_thread_identity.joined_pool;}
        static std::int32_t Task_depth_of_this_thread() noexcept { return this_thread_identity.task_depth; }
        unsigned  Thread_index() const noexcept{ return Slot_index_of_this_thread();}
        unsigned Worker_count() const noexcept{return worker_count;}
        unsigned Thread_count() const noexcept{return slot_count;}
        std::size_t Leaf_count( std::size_t count) const noexcept
        {
            return std::min(count,static_cast<std::size_t>(leaves_per_thread) * (static_cast<std::size_t>(worker_count) + 1));
        }
        Pool_counters Counters() const noexcept;
        static bool Counters_enabled() noexcept;

    private:

        // ---- Constants and types ----
        // Fixed limits of the pool and the per-slot state. Each Participant (a worker or an
        // external slot) owns a work deque and a parker. The participant array never changes
        // size, so thieves can scan it without locking.
        static constexpr unsigned max_workers = 64;
        struct Slot
        {
            Task_deque work_deque;
            std::atomic<bool> is_registered{false};
            std::atomic<bool> is_waiting{false};
            Parker parker;
            std::uint32_t random_state;
            unsigned last_victim;
            alignas(detail::cache_line_size)
            std::array<std::atomic<std::uint64_t>, pool_counter_count> counters{};
            explicit Slot(std::int64_t capacity, unsigned index ): work_deque(capacity)
                                                                        , random_state((index + 1u) * 0x9E3779B9u),last_victim{index}
            {}
        };

        void Count_event(Slot& slot, Pool_counter counter) noexcept;
        // ---- Startup and shutdown ----
        // Helpers for the constructor and the destructor: resolving the worker count,
        // stopping and joining the workers, and the debug checks of the destruction preconditions.
        static unsigned int Resolve_worker_count(std::optional<unsigned> requested_worker_count)noexcept;
        void Stop_and_join_workers() noexcept;
        void Assert_idle() const noexcept;

        // ---- Thread identity and registration ----
        // Which slot of this pool the calling thread owns. Every lookup goes through
        // Participant_index_of_this_thread. Registering and unregistering an external thread
        // is done only through Thread_Registration.
        unsigned Slot_index_of_this_thread() const noexcept;
        Slot& Self() noexcept;
        [[nodiscard]] unsigned Register_current_thread() noexcept;
        void Unregister_current_thread() noexcept;

        // ---- Worker loop ----
        // What each worker thread runs: drain its own deque, search for work (spin first, then
        // announce itself idle and park), and execute what it finds. This is where the protocol
        // that keeps searching_worker_count and idle_worker_mask consistent lives.
        void Worker_loop(unsigned worker_index) noexcept;
        [[nodiscard]] Task* Search_for_task(unsigned worker_index) noexcept;
        [[nodiscard]] Task* Spin_for_task(unsigned worker_index) noexcept;
        [[nodiscard]] Task* Announce_idle_and_park(unsigned worker_index) noexcept;

        // ---- Work stealing ----
        // Taking one task from another slot's deque. The last successful victim is tried first,
        // then a ring traversal from a random start that visits every slot except the caller's.
        // Lost_race is retried on the same victim and never treated as empty.
        Task* Find_task_by_stealing(unsigned thief_index) noexcept;
        Task* Steal_from(Slot& thief, unsigned victim_index) noexcept;
        [[nodiscard]] bool Any_task_queued() const noexcept;
        // ---- Searching count and wake-ups ----
        // searching_worker_count tracks the workers looking for work without having any.
        // A worker is woken only when nobody is searching: the waker claims its idle bit,
        // counts it as searching, and only then unparks it.
        void Start_searching() noexcept;
        void Stop_searching() noexcept;
        void Wake_idle_workers(unsigned count) noexcept;

        // ---- Task execution ----
        // The only place that runs a task: read pending, Run(), then decrement pending.
        // After the decrement the Task and its Group may already be destroyed,
        // so nothing may touch them.
        void Execute(Slot& self, Task* task) noexcept;
        void Wake_waiter(Slot& self, unsigned owner_index) noexcept;

        // ---- Data ----
        // Declaration order matters: members are initialized in this order (participant_count
        // depends on worker_count), worker_threads goes last, and the atomics that are written
        // often sit on their own cache lines.
        inline static constinit thread_local detail::Thread_identity this_thread_identity{};
        const unsigned worker_count;
        const unsigned slot_count;
        const std::chrono::microseconds spin_budget;
        const unsigned leaves_per_thread;
        std::vector<std::unique_ptr<Slot>> slots;
        std::atomic<bool> stopping{false};
        alignas(detail::cache_line_size) std::atomic<std::uint64_t> idle_worker_mask{0};
        std::atomic<std::int32_t> searching_worker_count{0};
        std::vector<std::thread> worker_threads;


    };
}
