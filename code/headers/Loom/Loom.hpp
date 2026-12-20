#pragma once

// Header paraguas de Loom: incluye todos los headers públicos.
// El test Loom_umbrella_complete falla si aquí falta alguno de code/headers.

#include <Loom/Version.hpp>
#include <Loom/Chase_Lev_Deque.hpp>
#include <Loom/Parker.hpp>
#include <Loom/Task.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Task_Group.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Cache_Line.hpp>
#include <Loom/detail/Spin_Wait.hpp>
#include <Loom/Parallel_Algorithms.hpp>
#include <Loom/detail/Range_Task.hpp>
