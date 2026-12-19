#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Spin_wait.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

// S6: contadores de depuración.
//
// Solo se comprueba lo que promete el contrato: cuándo están activos, que sin activar valen
// cero, que nunca retroceden, y que tras Wait Executed_tasks y Executed_on_full_deque ya
// incluyen todas las tareas del grupo. El resto de contadores pueden ir por detrás, y sus
// nombres pueden cambiar, así que no se mira su valor.

namespace
{
	using Loom::Pool_counter;
	using Loom::Pool_counters;
	using Loom::Tasks_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;

	Loom::Pool_Config Config(unsigned workers, unsigned external_threads = 4, std::int64_t capacity = 1024)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.max_external_threads = external_threads;
		config.min_deque_capacity = capacity;
		return config;
	}

	bool All_zero(const Pool_counters& counters)
	{
		for (const std::uint64_t value : counters.values)
			if (value != 0) return false;
		return true;
	}

	bool None_went_back(const Pool_counters& before, const Pool_counters& after)
	{
		for (std::size_t index = 0; index < Loom::pool_counter_count; ++index)
			if (after.values[index] < before.values[index]) return false;
		return true;
	}

	// Sin NDEBUG están activos siempre. Con NDEBUG dependen de LOOM_FORCE_POOL_COUNTERS, que
	// es una definición privada de la biblioteca: la prueba no la ve, así que en ese caso solo
	// comprueba que el resultado es coherente con lo que dice Counters_enabled().
	void Test_enabled_without_ndebug()
	{
#ifndef NDEBUG
		CHECK(Thread_Pool::Counters_enabled());
#endif
	}

	// Desactivados, Counters() devuelve ceros aunque el pool trabaje. (Activados, un pool
	// recién creado no tiene por qué estar a cero: sus workers ya buscan trabajo y aparcan.)
	void Test_disabled_counters_are_zero()
	{
		Thread_Pool pool(Config(2));
		{
			Thread_Registration registration(pool);
			Tasks_Group group(pool);
			for (int task = 0; task < 100; ++task)
				group.Submit([] {});
			group.Wait();
		}
		if (!Thread_Pool::Counters_enabled())
			CHECK(All_zero(pool.Counters()));
	}

	// Con 0 workers y un solo hilo, cada tarea sabe si se ejecuta dentro de Submit. Tras Wait,
	// Executed_tasks cuenta todas y Executed_on_full_deque exactamente las de dentro de Submit.
	void Test_executed_counts_after_wait()
	{
		if (!Thread_Pool::Counters_enabled()) return;

		constexpr std::size_t task_count = 500;
		Thread_Pool pool(Config(0, 1, 2));
		Thread_Registration registration(pool);

		bool inside_submit = false;
		std::uint64_t ran_inside = 0;
		const Pool_counters before = pool.Counters();
		Tasks_Group group(pool);
		for (std::size_t task = 0; task < task_count; ++task)
		{
			inside_submit = true;
			group.Submit([&inside_submit, &ran_inside] {
				if (inside_submit) ++ran_inside;
			});
			inside_submit = false;
		}
		group.Wait();
		const Pool_counters after = pool.Counters();
		const Pool_counters delta = after - before;

		CHECK(None_went_back(before, after));
		CHECK(delta[Pool_counter::Executed_tasks] == task_count);
		CHECK(delta[Pool_counter::Executed_on_full_deque] == ran_inside);
		CHECK(ran_inside > 0);
	}

	// Con workers, las tareas corren en varias ranuras y Counters() las suma todas. Es la
	// única carga del pool, así que tras Wait Executed_tasks es exacto.
	void Test_counters_sum_every_slot()
	{
		if (!Thread_Pool::Counters_enabled()) return;

		constexpr std::size_t rounds = 20;
		constexpr std::size_t task_count = 500;
		Thread_Pool pool(Config(3));
		Thread_Registration registration(pool);

		Pool_counters previous = pool.Counters();
		unsigned wrong_rounds = 0;
		unsigned went_back = 0;
		for (std::size_t round = 0; round < rounds; ++round)
		{
			Tasks_Group group(pool);
			for (std::size_t task = 0; task < task_count; ++task)
				group.Submit([] {
					for (int i = 0; i < 50; ++i) Loom::detail::Cpu_pause();
				});
			group.Wait();

			const Pool_counters current = pool.Counters();
			if (!None_went_back(previous, current))
			{
				++went_back;
			}
			else
			{
				const Pool_counters delta = current - previous;
				// Capacidad 1024 y 500 tareas: el deque nunca se llena.
				if (delta[Pool_counter::Executed_tasks] != task_count) ++wrong_rounds;
				if (delta[Pool_counter::Executed_on_full_deque] != 0) ++wrong_rounds;
			}
			previous = current;
		}
		CHECK(went_back == 0);
		CHECK(wrong_rounds == 0);
	}

	// Varios hilos registrados envían a la vez. Tras su Wait, cada uno ve al menos sus propias
	// tareas en Executed_tasks; al final, el total es exacto.
	void Test_counters_with_several_submitters()
	{
		if (!Thread_Pool::Counters_enabled()) return;

		constexpr unsigned thread_count = 3;
		constexpr std::size_t task_count = 2000;
		Thread_Pool pool(Config(2));
		const Pool_counters before = pool.Counters();

		std::atomic<unsigned> too_low{0};
		std::vector<std::thread> threads;
		for (unsigned thread = 0; thread < thread_count; ++thread)
		{
			threads.emplace_back([&] {
				Thread_Registration registration(pool);
				Tasks_Group group(pool);
				for (std::size_t task = 0; task < task_count; ++task)
					group.Submit([] {});
				group.Wait();
				const Pool_counters delta = pool.Counters() - before;
				if (delta[Pool_counter::Executed_tasks] < task_count) too_low.fetch_add(1);
			});
		}
		for (std::thread& thread : threads) thread.join();

		const Pool_counters delta = pool.Counters() - before;
		CHECK(too_low.load() == 0);
		CHECK(delta[Pool_counter::Executed_tasks] == thread_count * task_count);
	}
}

int main()
{
	Test_enabled_without_ndebug();
	Test_disabled_counters_are_zero();
	Test_executed_counts_after_wait();
	Test_counters_sum_every_slot();
	Test_counters_with_several_submitters();

	if (!Thread_Pool::Counters_enabled())
		std::printf("Aviso: contadores desactivados; solo se ha comprobado que valen cero\n");
	return Loom_test::Result("Test_pool_counters");
}
