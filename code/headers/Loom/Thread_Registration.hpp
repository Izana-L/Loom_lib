#pragma once

#include <Loom/Thread_Pool.hpp>
#include <cstdio>
#include <exception>
namespace  Loom
{
    // Registers the calling thread as an external participant of a Thread_Pool for as long
    // as this object lives. While registered, the thread owns one external slot (its own
    // deque): it may submit tasks and help while waiting. Meant for threads the pool did
    // not create, such as main, render or asset loading.
    class Thread_Registration
    {
    public:
        // ---- Construction and destruction ----
        // The constructor takes a free external slot; if none is left, the program
        // terminates (raise Pool_Config::max_external_threads). [[nodiscard]] catches a
        // temporary that would register and unregister on the same line.
        // The destructor releases the slot. It must run on the thread that registered,
        // after every Group that submitted from this thread has finished waiting, and
        // before the pool is destroyed. Neither copyable nor movable: a registration
        // belongs to one thread.
        [[nodiscard]] explicit Thread_Registration(Thread_Pool& _pool) noexcept: pool(_pool),participant_index(pool.Register_current_thread())
    	{

    		assert(participant_index == detail::no_participant && "No free external slot in the Thread_Pool: increase Pool_Config::max_external_threads");
    		if ( participant_index == detail::no_participant ) [[unlikely]]
    		{
                std::fputs("Loom: no free external slot in the Thread_Pool\n", stderr);
                std::terminate();
    		}

    	}
    	~Thread_Registration()
    	{
    	    assert(pool.Participant_index_of_this_thread() == participant_index && "Thread_Registration destroyed on a different thread from the one that created it");
    		pool.Unregister_current_thread();
    	}

    	Thread_Registration(const Thread_Registration&) = delete;
    	Thread_Registration& operator=(const Thread_Registration&) = delete;

    private:
        // ---- Data ----
        // pool must be declared before participant_index: participant_index is
        // initialized by calling pool.Register_current_thread().
        Thread_Pool& pool;
        const int participant_index;
    };
}
