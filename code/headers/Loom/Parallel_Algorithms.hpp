#pragma once

#include "Loom/detail/Range_Task.hpp"
#include <Loom/Task_Group.hpp>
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

        const std::size_t index_count = end - begin;
        const std::size_t leaf_count = index_count == 0 ? 0 : (index_count - 1) / grain + 1;
        detail::Parallel_for_leaves(pool, begin, index_count, leaf_count, body);
    }
    template <typename Body>
    void Parallel_for(Thread_Pool& pool, std::size_t begin, std::size_t end, const Body& body)
    {
        assert(begin <= end && "Parallel_for with begin > end: end - begin would wrap around");

        const std::size_t index_count = end - begin;
        const std::size_t leaf_count = pool.Default_leaf_count(index_count);
        detail::Parallel_for_leaves(pool, begin, index_count, leaf_count, body);
    }
    namespace detail
    {
        template <typename Body>
        void Parallel_for_leaves(Thread_Pool& pool, std::size_t index_begin, std::size_t index_count, std::size_t leaf_count, const Body& body)
        {
            if (leaf_count <= 1)
            {
                for (std::size_t index = index_begin; index < index_begin + index_count; ++index)
                {
                    body(index);
                }
                return;
            }
            Task_Group group(pool);
            detail::Range_Header& header = group.Add_range(index_begin, index_count, leaf_count, leaf_count - 1, body);
            detail::Run_leaves<Body>(header, 0, leaf_count);
            group.Wait();
        }
    }

}
