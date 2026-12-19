#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Spin_wait.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

// Hilos, índices, consultas y tipos del pool: H1 a H6, S1, S3, S5, V2 y E2 (pool y registro).
//
// Ninguna prueba depende de en qué hilo cae cada tarea (T7) ni de qué ranura externa le toca a
// cada hilo registrado (S2): solo de los rangos y de las relaciones que promete el contrato.

namespace
{
	using Loom::Tasks_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;
	using Loom::detail::no_participant;

	Loom::Pool_Config Config(std::optional<unsigned> workers, unsigned external_threads = 4)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.max_external_threads = external_threads;
		return config;
	}

	// Lo que anota cada tarea sobre el hilo que la ejecuta. Cada tarea escribe solo su casilla,
	// y el dueño la lee tras Wait (G2): son datos normales, sin atómicos.
	struct Execution_record
	{
		std::thread::id thread;
		unsigned index = no_participant;
		const Thread_Pool* pool = nullptr;
		std::int32_t depth = -1;
	};

	void Record_this_thread(Execution_record& record, const Thread_Pool& pool) noexcept
	{
		record.thread = std::this_thread::get_id();
		record.index = pool.Thread_index();
		record.pool = Thread_Pool::Pool_of_this_thread();
		record.depth = Thread_Pool::Task_depth_of_this_thread();
	}

	// Trabajo corto para que las tareas se repartan entre hilos sin depender de cuánto duran.
	void Busy_work() noexcept
	{
		for (int i = 0; i < 200; ++i) Loom::detail::Cpu_pause();
	}

	// ---- Los tipos ----

	// V2: ni el pool ni el registro se copian ni se mueven.
	static_assert(!std::is_copy_constructible_v<Thread_Pool>);
	static_assert(!std::is_move_constructible_v<Thread_Pool>);
	static_assert(!std::is_copy_assignable_v<Thread_Pool>);
	static_assert(!std::is_move_assignable_v<Thread_Pool>);
	static_assert(!std::is_copy_constructible_v<Thread_Registration>);
	static_assert(!std::is_move_constructible_v<Thread_Registration>);
	static_assert(!std::is_copy_assignable_v<Thread_Registration>);
	static_assert(!std::is_move_assignable_v<Thread_Registration>);

	// E2: todo es noexcept salvo el constructor del pool, que puede lanzar.
	static_assert(!std::is_nothrow_constructible_v<Thread_Pool, const Loom::Pool_Config&>);
	static_assert(std::is_nothrow_destructible_v<Thread_Pool>);
	static_assert(std::is_nothrow_constructible_v<Thread_Registration, Thread_Pool&>);
	static_assert(std::is_nothrow_destructible_v<Thread_Registration>);
	static_assert(noexcept(std::declval<Thread_Pool&>().Schedule_task(std::declval<Loom::Task*>())));
	static_assert(noexcept(std::declval<Thread_Pool&>().Push_task(std::declval<Loom::Task*>())));
	static_assert(noexcept(std::declval<Thread_Pool&>().Wake_for_tasks(1u)));
	static_assert(noexcept(std::declval<Thread_Pool&>().Try_run_one()));
	static_assert(noexcept(std::declval<Thread_Pool&>().Park_waiter(std::declval<const Loom::Group_counter&>())));
	static_assert(noexcept(std::declval<const Thread_Pool&>().Thread_index()));
	static_assert(noexcept(std::declval<const Thread_Pool&>().Worker_count()));
	static_assert(noexcept(std::declval<const Thread_Pool&>().Thread_count()));
	static_assert(noexcept(std::declval<const Thread_Pool&>().Counters()));
	static_assert(noexcept(Thread_Pool::Counters_enabled()));
	static_assert(noexcept(Thread_Pool::Pool_of_this_thread()));
	static_assert(noexcept(Thread_Pool::Task_depth_of_this_thread()));

	// ---- S3: número de workers ----

	// Sin valor: núcleos − 1, como mínimo 1 y como mucho 64.
	void Test_default_worker_count()
	{
		const unsigned hardware = std::thread::hardware_concurrency(); // 0 si no se sabe
		const unsigned expected = std::clamp(hardware > 0 ? hardware - 1 : 0u, 1u, 64u);

		Thread_Pool pool;
		CHECK(pool.Worker_count() == expected);
	}

	// Con valor n: exactamente n, 0 y 64 incluidos.
	void Test_requested_worker_count()
	{
		for (const unsigned workers : {0u, 1u, 2u, 7u, 64u})
		{
			Thread_Pool pool(Config(workers));
			CHECK(pool.Worker_count() == workers);
		}
	}

	// ---- S1: consultas ----

	// Thread_count() vale Worker_count() + K, con K = 0 incluido.
	void Test_thread_count()
	{
		for (const unsigned workers : {0u, 1u, 3u})
		{
			for (const unsigned external : {0u, 1u, 4u})
			{
				if (workers + external == 0) continue; // S4: precondición, no se prueba
				Thread_Pool pool(Config(workers, external));
				CHECK(pool.Worker_count() == workers);
				CHECK(pool.Thread_count() == workers + external);
			}
		}
	}

	// Sin ranura: Thread_index() da «sin índice» y Pool_of_this_thread(), nullptr. Registrado:
	// su índice y su pool. Al darse de baja vuelve a no tener nada.
	void Test_queries_follow_registration()
	{
		Thread_Pool pool(Config(2u));
		CHECK(pool.Thread_index() == no_participant);
		CHECK(Thread_Pool::Pool_of_this_thread() == nullptr);
		CHECK(Thread_Pool::Task_depth_of_this_thread() == 0);

		{
			Thread_Registration registration(pool);
			CHECK(pool.Thread_index() != no_participant);
			CHECK(Thread_Pool::Pool_of_this_thread() == &pool);
		}

		CHECK(pool.Thread_index() == no_participant);
		CHECK(Thread_Pool::Pool_of_this_thread() == nullptr);
	}

	// Un hilo registrado en un pool no tiene índice en otro.
	void Test_index_is_per_pool()
	{
		Thread_Pool pool_a(Config(1u));
		Thread_Pool pool_b(Config(1u));
		Thread_Registration registration(pool_a);

		CHECK(pool_a.Thread_index() != no_participant);
		CHECK(pool_b.Thread_index() == no_participant);
		CHECK(Thread_Pool::Pool_of_this_thread() == &pool_a);
	}

	// ---- H2: el hilo que construye el pool no recibe ranura ----

	void Test_constructor_thread_has_no_slot()
	{
		for (const unsigned workers : {0u, 1u, 4u})
		{
			Thread_Pool pool(Config(workers));
			CHECK(pool.Thread_index() == no_participant);
			CHECK(Thread_Pool::Pool_of_this_thread() == nullptr);

			// Si quiere usar el pool, se registra como cualquiera y recibe una ranura externa.
			Thread_Registration registration(pool);
			CHECK(pool.Thread_index() >= pool.Worker_count());
			CHECK(pool.Thread_index() < pool.Thread_count());
		}
	}

	// ---- H3: registrar y liberar ranuras ----

	// Se puede registrar hasta K hilos a la vez, cada uno con una ranura distinta. Cuando uno se
	// da de baja, otro hilo ocupa su sitio.
	void Test_register_up_to_max_and_reuse()
	{
		constexpr unsigned workers = 2;
		constexpr unsigned external = 3;
		Thread_Pool pool(Config(workers, external));

		// Cada hilo se registra y espera aquí hasta que el hilo principal lo suelta, para que
		// los K registros convivan.
		std::atomic<unsigned> registered{0};
		std::atomic<bool> release{false};
		std::vector<unsigned> indices(external, no_participant);
		std::vector<std::thread> threads;
		for (unsigned thread = 0; thread < external; ++thread)
		{
			threads.emplace_back([&, thread] {
				Thread_Registration registration(pool);
				indices[thread] = pool.Thread_index();
				registered.fetch_add(1);
				while (!release.load()) std::this_thread::yield();
			});
		}
		while (registered.load() < external) std::this_thread::yield();
		release.store(true);
		for (std::thread& thread : threads) thread.join();

		const std::set<unsigned> distinct(indices.begin(), indices.end());
		CHECK(distinct.size() == external);
		for (const unsigned index : indices)
			CHECK(index >= workers && index < workers + external);

		// Todas las ranuras están libres otra vez: otros K hilos se registran sin problema.
		registered.store(0);
		release.store(false);
		threads.clear();
		for (unsigned thread = 0; thread < external; ++thread)
		{
			threads.emplace_back([&] {
				Thread_Registration registration(pool);
				registered.fetch_add(1);
				while (!release.load()) std::this_thread::yield();
			});
		}
		while (registered.load() < external) std::this_thread::yield();
		release.store(true);
		for (std::thread& thread : threads) thread.join();
		CHECK(registered.load() == external);
	}

	// Con K = 1, la única ranura externa pasa de un hilo a otro muchas veces.
	void Test_single_slot_passes_between_threads()
	{
		constexpr int rounds = 200;
		Thread_Pool pool(Config(1u, 1u));

		int ran = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::thread thread([&pool, &ran] {
				Thread_Registration registration(pool);
				Tasks_Group group(pool);
				group.Submit([&ran] { ++ran; });
				group.Wait();
			});
			thread.join();
		}
		CHECK(ran == rounds);
	}

	// ---- H1, H4 y H5: quién ejecuta y con qué índice ----

	// Varios hilos registrados envían a la vez. Cada tarea anota hilo, índice y pool.
	// - H4: los índices están en rango; los de los workers son 0 … W − 1 y los externos,
	//   W … W + K − 1; cada índice corresponde a un solo hilo, y el de un hilo registrado no
	//   cambia mientras dura su registro.
	// - H5: solo ejecutan tareas los workers y los hilos registrados en este pool.
	// - H1: como mucho W + K hilos distintos ejecutan tareas.
	void Test_who_runs_tasks(unsigned workers)
	{
		constexpr unsigned external = 3;
		constexpr std::size_t tasks_per_thread = 2000;

		Thread_Pool pool(Config(workers, external));

		std::vector<std::vector<Execution_record>> records(external, std::vector<Execution_record>(tasks_per_thread));
		std::vector<std::thread::id> submitter_ids(external);
		std::vector<unsigned> submitter_index(external, no_participant);
		std::atomic<unsigned> index_changes{0};
		std::atomic<unsigned> ready{0};

		std::vector<std::thread> submitters;
		for (unsigned thread = 0; thread < external; ++thread)
		{
			submitters.emplace_back([&, thread] {
				Thread_Registration registration(pool);
				submitter_ids[thread] = std::this_thread::get_id();
				submitter_index[thread] = pool.Thread_index();

				// Todos registrados antes de enviar, para que compitan de verdad.
				ready.fetch_add(1);
				while (ready.load() < external) std::this_thread::yield();

				Tasks_Group group(pool);
				for (std::size_t task = 0; task < tasks_per_thread; ++task)
				{
					group.Submit([&pool, &record = records[thread][task]] {
						Record_this_thread(record, pool);
						Busy_work();
					});
					if (task % 500 == 499) group.Wait();
				}
				group.Wait();

				if (pool.Thread_index() != submitter_index[thread]) index_changes.fetch_add(1);
			});
		}
		for (std::thread& thread : submitters) thread.join();

		CHECK(index_changes.load() == 0);

		const std::set<std::thread::id> registered_ids(submitter_ids.begin(), submitter_ids.end());
		std::vector<std::thread::id> owner_of_index(pool.Thread_count());
		std::set<std::thread::id> executors;
		std::set<std::thread::id> worker_executors;
		unsigned out_of_range = 0;
		unsigned wrong_pool = 0;
		unsigned index_shared = 0;
		unsigned worker_index_on_registered = 0;
		unsigned external_index_on_other_thread = 0;

		for (unsigned thread = 0; thread < external; ++thread)
		{
			for (const Execution_record& record : records[thread])
			{
				executors.insert(record.thread);
				if (record.pool != &pool) ++wrong_pool;
				if (record.index >= pool.Thread_count())
				{
					++out_of_range;
					continue;
				}

				std::thread::id& owner = owner_of_index[record.index];
				if (owner == std::thread::id{}) owner = record.thread;
				else if (owner != record.thread) ++index_shared;

				if (record.index < workers)
				{
					worker_executors.insert(record.thread);
					if (registered_ids.count(record.thread) != 0) ++worker_index_on_registered;
				}
				else
				{
					// Una ranura externa solo la usa el hilo registrado que la tiene.
					const auto position = std::find(submitter_index.begin(), submitter_index.end(), record.index);
					if (position == submitter_index.end()
						|| submitter_ids[static_cast<std::size_t>(position - submitter_index.begin())] != record.thread)
						++external_index_on_other_thread;
				}
			}
		}

		// H4
		for (const unsigned index : submitter_index)
			CHECK(index >= workers && index < workers + external);
		CHECK(std::set<unsigned>(submitter_index.begin(), submitter_index.end()).size() == external);
		CHECK(out_of_range == 0);
		CHECK(index_shared == 0);
		CHECK(worker_index_on_registered == 0);
		CHECK(external_index_on_other_thread == 0);

		// H5
		CHECK(wrong_pool == 0);
		CHECK(worker_executors.size() <= workers);
		for (const std::thread::id id : executors)
			CHECK(registered_ids.count(id) != 0 || worker_executors.count(id) != 0);

		// H1
		CHECK(executors.size() <= workers + external);
	}

	// H1 con 0 workers: las tareas solo corren en el hilo registrado, y solo dentro de Submit o
	// de Wait. Entre una llamada y otra no se ejecuta nada.
	void Test_no_workers_runs_only_inside_calls()
	{
		constexpr std::size_t task_count = 300;
		Thread_Pool pool(Config(0u, 1u));
		Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		// Solo lo escribe y lo lee este hilo: si otro hilo ejecutara una tarea, la comprobación
		// del identificador lo detectaría antes de leerlo.
		bool inside_pool_call = false;
		std::atomic<unsigned> on_other_thread{0};
		unsigned outside_calls = 0;
		unsigned ran = 0;

		Tasks_Group group(pool);
		for (std::size_t task = 0; task < task_count; ++task)
		{
			inside_pool_call = true;
			group.Submit([&] {
				if (std::this_thread::get_id() != main_thread)
				{
					on_other_thread.fetch_add(1);
					return;
				}
				if (!inside_pool_call) ++outside_calls;
				++ran;
			});
			inside_pool_call = false;
		}
		const unsigned ran_before_wait = ran;
		inside_pool_call = true;
		group.Wait();
		inside_pool_call = false;

		CHECK(on_other_thread.load() == 0);
		CHECK(outside_calls == 0);
		CHECK(ran == task_count);
		// Con la capacidad por defecto, 300 tareas caben en el deque: nadie las ejecuta hasta Wait.
		CHECK(ran_before_wait == 0);
	}

	// ---- H6: pools independientes ----

	// Dos pools vivos a la vez, cada uno con su hilo registrado enviando. Las tareas de cada
	// pool solo corren en hilos de ese pool, y ningún hilo ejecuta tareas de los dos.
	void Test_two_pools_are_independent()
	{
		constexpr std::size_t task_count = 3000;
		Thread_Pool pool_a(Config(2u, 1u));
		Thread_Pool pool_b(Config(2u, 1u));

		std::vector<Execution_record> records_a(task_count);
		std::vector<Execution_record> records_b(task_count);
		std::atomic<unsigned> ready{0};

		auto submit_all = [&ready](Thread_Pool& pool, std::vector<Execution_record>& records) {
			Thread_Registration registration(pool);
			ready.fetch_add(1);
			while (ready.load() < 2) std::this_thread::yield();
			Tasks_Group group(pool);
			for (Execution_record& record : records)
			{
				group.Submit([&pool, &record] {
					Record_this_thread(record, pool);
					Busy_work();
				});
			}
			group.Wait();
		};
		std::thread thread_a(submit_all, std::ref(pool_a), std::ref(records_a));
		std::thread thread_b(submit_all, std::ref(pool_b), std::ref(records_b));
		thread_a.join();
		thread_b.join();

		std::set<std::thread::id> threads_a;
		std::set<std::thread::id> threads_b;
		unsigned wrong_pool = 0;
		for (const Execution_record& record : records_a)
		{
			threads_a.insert(record.thread);
			if (record.pool != &pool_a || record.index == no_participant) ++wrong_pool;
		}
		for (const Execution_record& record : records_b)
		{
			threads_b.insert(record.thread);
			if (record.pool != &pool_b || record.index == no_participant) ++wrong_pool;
		}
		unsigned shared_threads = 0;
		for (const std::thread::id id : threads_a)
			if (threads_b.count(id) != 0) ++shared_threads;

		CHECK(wrong_pool == 0);
		CHECK(shared_threads == 0);
	}

	// ---- S5: profundidad ----

	// Tareas que no envían ni esperan: ningún hilo puede estar dentro de otra tarea cuando
	// coge una de estas, así que todas ven profundidad 1, corran donde corran: en un worker,
	// dentro de Submit (deque lleno) o al ayudar en Wait. Fuera de las tareas, 0.
	void Test_depth_of_leaf_tasks(unsigned workers, std::int64_t capacity)
	{
		constexpr std::size_t task_count = 1000;
		Loom::Pool_Config config = Config(workers);
		config.min_deque_capacity = capacity;
		Thread_Pool pool(config);
		Thread_Registration registration(pool);

		CHECK(Thread_Pool::Task_depth_of_this_thread() == 0);
		std::vector<Execution_record> records(task_count);
		Tasks_Group group(pool);
		for (Execution_record& record : records)
			group.Submit([&pool, &record] { Record_this_thread(record, pool); });
		group.Wait();

		unsigned wrong_depth = 0;
		for (const Execution_record& record : records)
			if (record.depth != 1) ++wrong_depth;
		CHECK(wrong_depth == 0);
		CHECK(Thread_Pool::Task_depth_of_this_thread() == 0);
	}

	// Una cadena: cada tarea envía una sola hija y la espera. Dentro de una tarea la
	// profundidad es al menos 1, y tras su Wait vuelve a ser la que era antes de esperar.
	// Con 0 workers y un solo hilo registrado solo existe una tarea ejecutable en cada momento,
	// así que la profundidad es exacta: la tarea del nivel n ve n.
	void Run_depth_chain(int level, int max_level, bool exact, std::atomic<unsigned>& wrong_depth)
	{
		const std::int32_t depth = Thread_Pool::Task_depth_of_this_thread();
		if (depth < 1 || (exact && depth != level)) wrong_depth.fetch_add(1);
		if (level == max_level) return;

		Tasks_Group child;
		child.Submit([level, max_level, exact, &wrong_depth] { Run_depth_chain(level + 1, max_level, exact, wrong_depth); });
		child.Wait();
		if (Thread_Pool::Task_depth_of_this_thread() != depth) wrong_depth.fetch_add(1);
	}

	void Test_depth_of_nested_chain(unsigned workers)
	{
		constexpr int max_level = 12;
		Thread_Pool pool(Config(workers, 1u));
		Thread_Registration registration(pool);

		std::atomic<unsigned> wrong_depth{0};
		{
			Tasks_Group root(pool);
			root.Submit([&wrong_depth, workers] { Run_depth_chain(1, max_level, workers == 0, wrong_depth); });
		}
		CHECK(wrong_depth.load() == 0);
		CHECK(Thread_Pool::Task_depth_of_this_thread() == 0);
	}
}

int main()
{
	Test_default_worker_count();
	Test_requested_worker_count();
	Test_thread_count();
	Test_queries_follow_registration();
	Test_index_is_per_pool();
	Test_constructor_thread_has_no_slot();
	Test_register_up_to_max_and_reuse();
	Test_single_slot_passes_between_threads();
	for (const unsigned workers : {0u, 1u, 2u, 4u})
		Test_who_runs_tasks(workers);
	Test_no_workers_runs_only_inside_calls();
	Test_two_pools_are_independent();
	for (const unsigned workers : {0u, 1u, 3u})
	{
		Test_depth_of_leaf_tasks(workers, 1024);
		Test_depth_of_leaf_tasks(workers, 2);
		Test_depth_of_nested_chain(workers);
	}

	return Loom_test::Result("Test_pool_threads");
}
