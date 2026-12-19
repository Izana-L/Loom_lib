#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Spin_wait.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

// Vida de los objetos y del pool: V1 (en qué hilo se destruye cada callable), V3 (el dueño
// destruye las tareas cuando todas han terminado), A2 (el destructor une a todos los workers)
// y E2 (qué lanza el constructor).

namespace
{
	using namespace std::chrono_literals;
	using Loom::Tasks_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;
	using Worker_count = std::optional<unsigned>;
	constexpr Worker_count default_workers = std::nullopt;

	Loom::Pool_Config Config(Worker_count workers, std::int64_t capacity = 1024)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		return config;
	}

	// ---- V1: cada callable se destruye una vez, en el hilo que lo ejecutó ----

	// Lo que anota cada callable. Lo escribe el hilo que ejecuta la tarea y lo lee el dueño tras
	// Wait: si la destrucción no fuera visible al volver Wait (G2), ThreadSanitizer avisaría.
	struct Callable_trace
	{
		std::thread::id run_thread;
		std::thread::id destroy_thread;
		int runs = 0;
		int destructions = 0;
	};

	// Solo se puede mover. El objeto movido queda vacío y su destrucción no cuenta.
	class Traced_callable
	{
	public:
		explicit Traced_callable(Callable_trace& target) noexcept : trace(&target) {}
		Traced_callable(Traced_callable&& other) noexcept : trace(other.trace) { other.trace = nullptr; }
		Traced_callable(const Traced_callable&) = delete;
		Traced_callable& operator=(const Traced_callable&) = delete;
		Traced_callable& operator=(Traced_callable&&) = delete;
		~Traced_callable()
		{
			if (trace == nullptr) return;
			trace->destroy_thread = std::this_thread::get_id();
			++trace->destructions;
		}

		void operator()() noexcept
		{
			trace->run_thread = std::this_thread::get_id();
			++trace->runs;
		}

	private:
		Callable_trace* trace;
	};

	void Test_callable_destroyed_once_on_running_thread(Worker_count workers, std::int64_t capacity)
	{
		constexpr std::size_t task_count = 2000;
		Thread_Pool pool(Config(workers, capacity));
		Thread_Registration registration(pool);

		std::vector<Callable_trace> traces(task_count);
		Tasks_Group group(pool);
		for (Callable_trace& trace : traces)
			group.Submit(Traced_callable(trace));
		group.Wait();

		unsigned wrong_runs = 0;
		unsigned wrong_destructions = 0;
		unsigned destroyed_elsewhere = 0;
		for (const Callable_trace& trace : traces)
		{
			if (trace.runs != 1) ++wrong_runs;
			if (trace.destructions != 1) ++wrong_destructions;
			if (trace.destroy_thread != trace.run_thread) ++destroyed_elsewhere;
		}
		CHECK(wrong_runs == 0);
		CHECK(wrong_destructions == 0);
		CHECK(destroyed_elsewhere == 0);
	}

	// ---- V3: el dueño destruye las tareas cuando todas han terminado ----

	// Grupos de vida corta en el montón, con tareas que cruzan bloques y que ejecutan sobre
	// todo los workers. Se destruyen justo al volver Wait, mientras los workers siguen girando
	// o vuelven a buscar. Si algún hilo tocara una tarea o el contador del grupo después de
	// terminarla, AddressSanitizer lo vería como uso de memoria liberada; si Wait destruyera
	// una tarea sin ejecutar, el assert de ~Task saltaría en Debug.
	void Test_tasks_destroyed_after_all_finished(Worker_count workers)
	{
		constexpr std::size_t rounds = 400;
		constexpr std::size_t max_tasks = 150;
		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		std::atomic<std::size_t> ran{0};
		std::size_t expected = 0;
		for (std::size_t round = 0; round < rounds; ++round)
		{
			const std::size_t task_count = 1 + (round * 53) % max_tasks;
			auto group = std::make_unique<Tasks_Group>(pool);
			for (std::size_t task = 0; task < task_count; ++task)
				group->Submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
			group->Wait();
			group.reset();
			expected += task_count;
		}
		CHECK(ran.load() == expected);
	}

	// ---- A2: el destructor despierta a todos los workers y los une ----

	// Cada worker que ejecuta una tarea crea su marca thread_local. El destructor de la marca
	// corre cuando el hilo termina, y join sincroniza con ese final: al volver el destructor
	// del pool, todas las marcas tienen que estar destruidas.
	std::atomic<int> live_worker_marks{0};
	std::atomic<int> created_worker_marks{0};

	struct Worker_mark
	{
		Worker_mark() noexcept
		{
			live_worker_marks.fetch_add(1);
			created_worker_marks.fetch_add(1);
		}
		~Worker_mark() { live_worker_marks.fetch_sub(1); }
		Worker_mark(const Worker_mark&) = delete;
		Worker_mark& operator=(const Worker_mark&) = delete;
	};

	void Mark_worker(const Thread_Pool& pool) noexcept
	{
		if (pool.Thread_index() >= pool.Worker_count()) return; // solo los workers
		thread_local Worker_mark mark;
		static_cast<void>(mark);
	}

	enum class Before_destroy
	{
		Nothing,     // destruir nada más construir: puede que los workers ni hayan empezado
		Work,        // destruir justo al volver Wait: los workers suelen estar girando
		Work_pause,  // dejar que los workers aparquen antes de destruir
	};

	void Test_destructor_joins_every_worker()
	{
		constexpr int rounds_per_case = 40;
		constexpr std::size_t task_count = 64;
		unsigned alive_after_destruction = 0;
		int rounds = 0;

		for (const Worker_count workers : {Worker_count{0u}, Worker_count{1u}, Worker_count{2u}, Worker_count{4u}, default_workers})
		{
			for (const Before_destroy before : {Before_destroy::Nothing, Before_destroy::Work, Before_destroy::Work_pause})
			{
				for (int round = 0; round < rounds_per_case; ++round)
				{
					{
						Thread_Pool pool(Config(workers));
						if (before != Before_destroy::Nothing)
						{
							Thread_Registration registration(pool);
							Tasks_Group group(pool);
							for (std::size_t task = 0; task < task_count; ++task)
							{
								group.Submit([&pool] {
									Mark_worker(pool);
									for (int i = 0; i < 100; ++i) Loom::detail::Cpu_pause();
								});
							}
							group.Wait();
						}
						if (before == Before_destroy::Work_pause) std::this_thread::sleep_for(1ms);
					}
					if (live_worker_marks.load() != 0) ++alive_after_destruction;
					++rounds;
				}
			}
		}

		CHECK(alive_after_destruction == 0);
		CHECK(rounds == 5 * 3 * rounds_per_case);
		// Si ningún worker hubiera ejecutado nada, la comprobación no habría probado nada.
		CHECK(created_worker_marks.load() > 0);
	}

	// ---- E2: lo que lanza el constructor ----

	// Una capacidad negativa o demasiado grande lanza std::length_error. Se detecta antes de
	// reservar el deque, así que no hay reservas gigantes que los sanitizers rechacen.
	void Test_constructor_rejects_bad_capacity()
	{
		for (const std::int64_t capacity : {std::int64_t{-1}, std::numeric_limits<std::int64_t>::min(),
											std::numeric_limits<std::int64_t>::max()})
		{
			bool threw_length_error = false;
			try
			{
				Thread_Pool pool(Config(2u, capacity));
			}
			catch (const std::length_error&)
			{
				threw_length_error = true;
			}
			CHECK(threw_length_error);
		}

		// Tras un constructor que lanza, se puede crear otro pool con normalidad.
		Thread_Pool pool(Config(2u));
		Thread_Registration registration(pool);
		int value = 0;
		Tasks_Group group(pool);
		group.Submit([&value] { value = 1; });
		group.Wait();
		CHECK(value == 1);
	}
}

int main()
{
	for (const Worker_count workers : {Worker_count{0u}, Worker_count{1u}, Worker_count{3u}, default_workers})
	{
		Test_callable_destroyed_once_on_running_thread(workers, 1024);
		Test_callable_destroyed_once_on_running_thread(workers, 2);
		Test_tasks_destroyed_after_all_finished(workers);
	}
	Test_destructor_joins_every_worker();
	Test_constructor_rejects_bad_capacity();

	return Loom_test::Result("Test_pool_lifetime");
}
