#pragma once

#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <algorithm>
#include <cassert>
#include <cstddef>

namespace Loom
{

    template <typename Body>
    void Parallel_for(Thread_Pool& pool, std::size_t begin, std::size_t end, std::size_t grain, const Body& body)
    {
        assert(grain >= 1 && "Parallel_for with grain 0: the range would never stop splitting");
        assert(begin <= end && "Parallel_for with begin > end: end - begin would wrap around");
        if (end - begin <= grain)
        {
            for (std::size_t i = begin; i < end; ++i)
            {
                body(i);
            }
            return;
        }
        const std::size_t count = end - begin;
        const std::size_t leaves = (count - 1) / grain + 1;
        Tasks_Group group(pool);
        detail::Range_header& header = group.Start_range(begin, count, leaves, leaves - 1, body);
        detail::Run_range<Body>(header, 0, leaves);
        group.Wait();
    }
}
