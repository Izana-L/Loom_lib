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

        const std::size_t count = end - begin;
        const std::size_t leaves = count == 0 ? 0 : (count - 1) / grain + 1;
        detail::Parallel_for_leaves(pool, begin, count, leaves, body);
    }
    template <typename Body>
    void Parallel_for(Thread_Pool& pool, std::size_t begin, std::size_t end, const Body& body)
    {
        assert(begin <= end && "Parallel_for with begin > end: end - begin would wrap around");

        const std::size_t count = end - begin;
        const std::size_t leaves = pool.Leaf_count(count);
        detail::Parallel_for_leaves(pool, begin, count, leaves, body);
    }
    namespace detail
    {
        template <typename Body>
        void Parallel_for_leaves(Thread_Pool& pool, std::size_t begin, std::size_t count, std::size_t leaves, const Body& body)
        {
            if (leaves <= 1)
            {
                for (std::size_t index = begin; index < begin + count; ++index)
                {
                    body(index);
                }
                return;
            }
            Tasks_Group group(pool);
            detail::Range_header& header = group.Start_range(begin, count, leaves, leaves - 1, body);
            detail::Run_range<Body>(header, 0, leaves);
            group.Wait();
        }
    }

}
