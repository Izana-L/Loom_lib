#pragma once

#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <cassert>
#include <cstddef>

namespace Loom
{
    template <typename Body>
    void Parallel_for(Thread_Pool& pool, std::size_t begin, std::size_t end, std::size_t grain, const Body& body)
    {
        assert(grain >= 1 && "Parallel_for with grain 0: the range would never stop splitting");
        assert(begin <= end && "Parallel_for with begin > end: end - begin would wrap around");
        if(end - begin <= grain)
        {
            for ( std::size_t i = begin;i < end; ++i)
            {
                body(i);
            }
            return;
        }
        const std::size_t middle = begin + (end - begin) / 2;
        Tasks_Group group(pool);
        group.Submit([&pool, &body, middle, end, grain]{Parallel_for(pool, middle, end, grain, body);});
        Parallel_for(pool, begin, middle, grain, body);
        group.Wait();
    }
}
