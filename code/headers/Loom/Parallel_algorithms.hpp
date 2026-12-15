#pragma once

#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <algorithm>
#include <cassert>
#include <cstddef>

namespace Loom
{
    namespace detail
    {

        template <typename Body>
        void Split_range(Thread_Pool& pool, std::size_t begin, std::size_t end, std::size_t grain, const Body& body, unsigned wake_count)
        {
            if (end - begin <= grain)
            {
                pool.Wake_for_tasks(wake_count);
                for (std::size_t i = begin; i < end; ++i)
                {
                    body(i);
                }
                return;
            }
            const std::size_t middle = begin + (end - begin) / 2;
            Tasks_Group group(pool);
            const auto right_half = [&pool, &body, middle, end, grain] { Split_range(pool, middle, end, grain, body, 0); };
            if (wake_count == 0)
            {
                group.Submit(right_half);
            }
            else if (!group.Submit_without_waking(right_half))
            {

                pool.Wake_for_tasks(wake_count);
                wake_count = 0;
            }
            Split_range(pool, begin, middle, grain, body, wake_count);
            group.Wait();
        }
    }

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

        const std::size_t leaves = (end - begin - 1) / grain + 1;
        const auto wake_count = static_cast<unsigned>(std::min<std::size_t>(leaves - 1, pool.Worker_count()));
        detail::Split_range(pool, begin, end, grain, body, wake_count);
    }
}
