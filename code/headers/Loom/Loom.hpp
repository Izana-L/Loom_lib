#pragma once

// Header paraguas de Loom: incluye todos los headers públicos.
// El test Loom_umbrella_complete falla si aquí falta alguno de code/headers.

#include <Loom/Version.hpp>
#include <Loom/Chase_Lev_Deque.hpp>
#include <Loom/Parker.hpp>
#include <Loom/Task.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Cache_line.hpp>
#include <Loom/detail/Spin_wait.hpp>
#include <Loom/Parallel_algorithms.hpp>
#include <Loom/detail/Range_task.hpp>
