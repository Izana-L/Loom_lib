#include "Check.hpp"
#include <Loom/Parallel_algorithms.hpp>
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/detail/Spin_wait.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

// Pruebas de estrés del pool. Buscan los fallos que solo aparecen con un entrelazado concreto:
//
// 1. Despertar perdido (B2, B3): un worker o un Wait se duerme justo cuando llega su trabajo.
//    Se ve como un cuelgue: ctest corta la prueba al pasar su tiempo límite.
// 2. Índice compartido (H4): un hilo se da de baja, otro recibe su ranura y durante un instante
//    la tienen los dos.
// 3. Apagado (A2): destruir el pool justo cuando los workers están girando o aparcando.
// 4. Muchos hilos registrados enviando a la vez, con trabajo anidado (T3, G8).
// 5. Rangos repartidos por mitades: las tareas de un rango las crean, en la reserva del grupo
//    que lo envió, los hilos que lo van cortando, y quien trae a su deque un trozo de un rango
//    ajeno lo tiene que terminar. Cada rango usa la regla automática de hojas o un grano al
//    azar. Un fallo se ve como un índice perdido o repetido, como un cuelgue o, con linux-tsan,
//    como una carrera en las casillas de la reserva.
//
// La semilla es fija; lo que cambia de una ejecución a otra es el entrelazado de los hilos.

namespace
{
	using namespace std::chrono_literals;
	using Loom::Tasks_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;
	using Loom::detail::no_participant;

	constexpr unsigned seed = 20261211;

	// xorshift32: suficiente para variar los retardos y los tamaños, y sin conversiones.
	class Random
	{
	public:
		explicit Random(std::uint32_t initial) noexcept : state(initial != 0 ? initial : 1u) {}
		unsigned operator()() noexcept
		{
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
			return state;
		}

	private:
		std::uint32_t state;
	};

	unsigned Default_workers() noexcept
	{
		const unsigned hardware = std::thread::hardware_concurrency();
		return std::clamp(hardware > 0 ? hardware - 1 : 0u, 2u, 8u);
	}

	Loom::Pool_Config Config(unsigned workers, unsigned external_threads = 4, std::int64_t capacity = 1024)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.max_external_threads = external_threads;
		config.min_deque_capacity = capacity;
		return config;
	}

	// Una espera de duración variable: a veces nada, a veces unas pausas, a veces lo bastante
	// para que los workers aparquen. Así cada ronda pilla al pool en un estado distinto.
	void Random_delay(Random& random)
	{
		const unsigned choice = random() % 16;
		if (choice < 6) return;
		if (choice < 14)
		{
			const unsigned pauses = 1u << (random() % 10);
			for (unsigned i = 0; i < pauses; ++i) Loom::detail::Cpu_pause();
			return;
		}
		std::this_thread::sleep_for(200us);
	}

	template <typename Condition>
	void Spin_until(Condition condition)
	{
		while (!condition()) std::this_thread::yield();
	}

	// ---- 1. Despertares ----

	// Las pruebas de este grupo corren con presupuesto de giro 0 y con el de por defecto. Con 0,
	// los workers y Wait duermen en cuanto no tienen nada que hacer, así que casi cada ronda
	// pasa por dormir y despertar. Con el de por defecto suelen girar y dormir muy poco.
	Loom::Pool_Config Config_with_spin(unsigned workers, std::chrono::microseconds spin_budget)
	{
		Loom::Pool_Config config = Config(workers);
		config.spin_budget = spin_budget;
		return config;
	}

	// Enviar y esperar con Wait, una y otra vez. Con 1 worker, Wait a menudo no encuentra nada
	// (el worker ya robó la tarea); si se le acaba el giro, aparca y lo tiene que despertar el
	// worker al terminar.
	void Stress_submit_and_wait(unsigned workers, std::chrono::microseconds spin_budget, int rounds)
	{
		Thread_Pool pool(Config_with_spin(workers, spin_budget));
		Thread_Registration registration(pool);
		Random random(seed + workers);
		const Loom::Pool_counters before = pool.Counters();

		std::atomic<int> ran{0};
		Tasks_Group group(pool);
		for (int round = 0; round < rounds; ++round)
		{
			const unsigned task_count = 1 + random() % 3;
			for (unsigned task = 0; task < task_count; ++task)
				group.Submit([&ran] {
					for (int i = 0; i < 64; ++i) Loom::detail::Cpu_pause();
					ran.fetch_add(1, std::memory_order_relaxed);
				});
			Random_delay(random);
			group.Wait();
		}
		CHECK(ran.load() > 0);

		// No es una garantía, pero con presupuesto 0 y miles de rondas Wait tiene que haberse
		// dormido alguna vez; si no, la prueba no ha ejercitado el despertar de quien espera.
		const Loom::Pool_counters delta = pool.Counters() - before;
		if (Thread_Pool::Counters_enabled() && spin_budget == 0us && delta[Loom::Pool_counter::Waiter_sleeps] == 0)
			std::printf("Aviso: con presupuesto 0 y %u workers, Wait no ha llegado a dormirse\n", workers);
	}

	// B2: enviar y esperar sin ayudar. Solo los workers pueden ejecutar la tarea, así que cada
	// ronda necesita que alguno esté despierto o que lo despierten.
	void Stress_submit_without_helping(unsigned workers, std::chrono::microseconds spin_budget, int rounds)
	{
		Thread_Pool pool(Config_with_spin(workers, spin_budget));
		Thread_Registration registration(pool);
		Random random(seed + 100 + workers);

		int completed = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::atomic<bool> done{false};
			Tasks_Group group(pool);
			Random_delay(random);
			group.Submit([&done] { done.store(true); });
			Spin_until([&done] { return done.load(); });
			group.Wait();
			++completed;
		}
		CHECK(completed == rounds);
	}

	// ---- 2. Índices al registrarse y darse de baja ----

	// Cada hilo tiene una marca distinta de cero. owner[i] guarda la marca del hilo que tiene
	// ahora el índice i, o 0 si nadie lo ha reclamado.
	std::atomic<unsigned> next_token{0};

	unsigned This_thread_token() noexcept
	{
		thread_local const unsigned token = next_token.fetch_add(1) + 1;
		return token;
	}

	struct Index_table
	{
		explicit Index_table(const Thread_Pool& observed) : pool(&observed), owner(observed.Thread_count()) {}

		// Lo llama cada tarea: su índice tiene que ser de su hilo, y solo de su hilo.
		void Check_from_task() noexcept
		{
			const unsigned index = pool->Thread_index();
			if (index >= pool->Thread_count())
			{
				problems.fetch_add(1);
				return;
			}
			const unsigned token = This_thread_token();
			if (index < pool->Worker_count())
			{
				// Un worker tiene su índice toda la vida: el primero que lo usa se lo queda.
				unsigned expected = 0;
				if (!owner[index].compare_exchange_strong(expected, token) && expected != token)
					problems.fetch_add(1);
			}
			else if (owner[index].load() != token)
			{
				problems.fetch_add(1);
			}
		}

		const Thread_Pool* pool;
		std::vector<std::atomic<unsigned>> owner;
		std::atomic<unsigned> problems{0};
	};

	// Tantos hilos como ranuras externas se registran y se dan de baja sin parar; en cada
	// registro reclaman su índice, envían tareas que lo comprueban y lo sueltan antes de darse
	// de baja. Si el pool diera el mismo índice a dos hilos a la vez, el segundo encontraría la
	// marca del primero.
	void Stress_registration_churn(int registrations_per_thread)
	{
		constexpr unsigned workers = 2;
		constexpr unsigned external = 3;
		Thread_Pool pool(Config(workers, external));
		Index_table table(pool);

		std::vector<std::thread> threads;
		for (unsigned thread = 0; thread < external; ++thread)
		{
			threads.emplace_back([&table, &pool, thread, registrations_per_thread] {
				Random random(seed + 200 + thread);
				const unsigned token = This_thread_token();
				for (int round = 0; round < registrations_per_thread; ++round)
				{
					Thread_Registration registration(pool);
					const unsigned index = pool.Thread_index();
					if (index < workers || index >= workers + external)
					{
						table.problems.fetch_add(1);
						continue;
					}
					if (table.owner[index].exchange(token) != 0) table.problems.fetch_add(1);
					{
						Tasks_Group group(pool);
						const unsigned task_count = random() % 8;
						for (unsigned task = 0; task < task_count; ++task)
							group.Submit([&table] { table.Check_from_task(); });
						Random_delay(random);
						group.Wait();
					}
					if (pool.Thread_index() != index) table.problems.fetch_add(1);
					// Se suelta antes de darse de baja: después, otro hilo puede recibir el índice.
					table.owner[index].store(0);
				}
				if (pool.Thread_index() != no_participant) table.problems.fetch_add(1);
			});
		}
		for (std::thread& thread : threads) thread.join();

		CHECK(table.problems.load() == 0);
	}

	// ---- 3. Crear y destruir el pool ----

	// Destruir el pool en cuanto vuelve Wait, con los workers aún girando o a punto de
	// aparcar, y a veces sin haberle dado trabajo. Si el destructor no despertara a alguno,
	// join no volvería.
	void Stress_create_and_destroy(int rounds)
	{
		Random random(seed + 300);
		std::atomic<int> ran{0};
		int expected = 0;
		for (int round = 0; round < rounds; ++round)
		{
			const unsigned workers = random() % 5;
			Thread_Pool pool(Config(workers, 1));
			if (random() % 4 == 0) continue;

			Thread_Registration registration(pool);
			Tasks_Group group(pool);
			const int task_count = 1 + static_cast<int>(random() % 40);
			for (int task = 0; task < task_count; ++task)
				group.Submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
			group.Wait();
			expected += task_count;
			Random_delay(random);
		}
		CHECK(ran.load() == expected);
	}

	// ---- 4. Muchos hilos registrados a la vez ----

	void Run_tree(int depth, std::atomic<int>& leaves)
	{
		if (depth == 0)
		{
			leaves.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		Tasks_Group children;
		children.Submit([depth, &leaves] { Run_tree(depth - 1, leaves); });
		children.Submit([depth, &leaves] { Run_tree(depth - 1, leaves); });
		children.Wait();
	}

	// Cuatro hilos registrados alternan grupos planos (cada tarea suma uno en su casilla) y
	// árboles anidados. Cada casilla vale exactamente 1 y cada árbol tiene todas sus hojas.
	void Stress_concurrent_submitters(unsigned workers, std::int64_t capacity, int rounds)
	{
		constexpr unsigned submitters = 4;
		constexpr std::size_t flat_tasks = 300;
		constexpr int tree_depth = 7;
		Thread_Pool pool(Config(workers, submitters, capacity));

		std::atomic<unsigned> bad_rounds{0};
		std::atomic<unsigned> ready{0};
		std::vector<std::thread> threads;
		for (unsigned thread = 0; thread < submitters; ++thread)
		{
			threads.emplace_back([&, thread] {
				Thread_Registration registration(pool);
				ready.fetch_add(1);
				Spin_until([&ready] { return ready.load() == submitters; });

				Random random(seed + 400 + thread);
				std::vector<int> slots(flat_tasks, 0);
				for (int round = 0; round < rounds; ++round)
				{
					if (random() % 2 == 0)
					{
						std::fill(slots.begin(), slots.end(), 0);
						Tasks_Group group(pool);
						for (std::size_t task = 0; task < flat_tasks; ++task)
							group.Submit([&slots, task] { ++slots[task]; });
						group.Wait();
						if (std::any_of(slots.begin(), slots.end(), [](int slot) { return slot != 1; }))
							bad_rounds.fetch_add(1);
					}
					else
					{
						std::atomic<int> leaves{0};
						Run_tree(tree_depth, leaves);
						if (leaves.load() != 1 << tree_depth) bad_rounds.fetch_add(1);
					}
				}
			});
		}
		for (std::thread& thread : threads) thread.join();

		CHECK(bad_rounds.load() == 0);
	}

	// ---- 5. Rangos repartidos por mitades ----

	constexpr std::size_t max_flat_range = 300;
	// Lado máximo de los rangos anidados: filas y columnas.
	constexpr std::size_t max_nested_side = 24;
	constexpr std::size_t range_cells = std::max(max_flat_range, max_nested_side * max_nested_side);

	// Cada rango elige al azar entre la regla automática del pool (grano 0 aquí) y un grano de
	// 1 a max_grain, para que las dos entradas de Submit_for_each y de Parallel_for pasen por
	// todos los caminos. Con 0 workers la regla automática da 8 hojas como mucho; con varios
	// workers, más.
	std::size_t Random_grain(Random& random, std::size_t max_grain)
	{
		return random() % 2 == 0 ? 0 : 1 + random() % max_grain;
	}

	template <typename Body>
	void Submit_range(Tasks_Group& group, std::size_t count, std::size_t grain, const Body& body)
	{
		if (grain == 0) group.Submit_for_each(count, body);
		else group.Submit_for_each(count, grain, body);
	}

	template <typename Body>
	void Parallel_for_range(Thread_Pool& pool, std::size_t count, std::size_t grain, const Body& body)
	{
		if (grain == 0) Loom::Parallel_for(pool, 0, count, body);
		else Loom::Parallel_for(pool, 0, count, grain, body);
	}

	// Una ronda de un tipo elegido al azar; cada tipo recorre un camino distinto:
	//  0. Submit_for_each y Wait: quien envía solo hace la bajada; el resto lo cortan los que
	//     roban y el propio dueño en Wait.
	//  1. Parallel_for: quien llama corta y ejecuta la primera hoja antes de esperar, y las
	//     hojas tienen varios índices y resto.
	//  2. Dos rangos y tareas sueltas en el mismo grupo antes de un Wait: las reservas y el
	//     almacén del grupo conviven y se liberan juntos.
	//  3. Anidados: cada fila del rango de fuera lanza y espera el rango de sus columnas, con
	//     Submit_for_each o con Parallel_for, en el hilo donde caiga.
	// Cada rango usa la regla automática o un grano al azar (Random_grain). Cada casilla tocada
	// vale exactamente 1 al final y las demás siguen a 0. Devuelve si fue así.
	bool Run_range_round(Thread_Pool& pool, Random& random, std::vector<int>& cells)
	{
		std::fill(cells.begin(), cells.end(), 0);
		std::size_t used = 0;
		switch (random() % 4)
		{
		case 0:
		{
			used = 1 + random() % max_flat_range;
			const std::size_t grain = Random_grain(random, 8);
			const auto body = [&cells](std::size_t index) { ++cells[index]; };
			Tasks_Group group(pool);
			Submit_range(group, used, grain, body);
			Random_delay(random);
			group.Wait();
			break;
		}
		case 1:
		{
			used = 1 + random() % max_flat_range;
			const std::size_t grain = Random_grain(random, 8);
			Parallel_for_range(pool, used, grain, [&cells](std::size_t index) { ++cells[index]; });
			break;
		}
		case 2:
		{
			used = random() % (max_flat_range + 1);
			const std::size_t first_cut = used / 3;
			const std::size_t second_cut = used - used / 3;
			const std::size_t head_grain = Random_grain(random, 8);
			const std::size_t tail_grain = Random_grain(random, 8);
			const auto head = [&cells](std::size_t index) { ++cells[index]; };
			const auto tail = [&cells, second_cut](std::size_t index) { ++cells[second_cut + index]; };
			Tasks_Group group(pool);
			Submit_range(group, first_cut, head_grain, head);
			for (std::size_t index = first_cut; index < second_cut; ++index)
				group.Submit([&cells, index] { ++cells[index]; });
			Submit_range(group, used - second_cut, tail_grain, tail);
			Random_delay(random);
			group.Wait();
			break;
		}
		default:
		{
			const std::size_t rows = 1 + random() % max_nested_side;
			const std::size_t columns = 1 + random() % max_nested_side;
			// El hilo que ejecuta una fila no puede usar random: se elige todo aquí.
			const std::size_t row_grain = Random_grain(random, 4);
			const std::size_t column_grain = Random_grain(random, 4);
			used = rows * columns;
			const auto row_body = [&pool, &cells, columns, column_grain](std::size_t row) {
				const auto cell_body = [&cells, row, columns](std::size_t column) { ++cells[row * columns + column]; };
				if (row % 2 == 0)
				{
					Tasks_Group inner(pool);
					Submit_range(inner, columns, column_grain, cell_body);
					inner.Wait();
				}
				else
				{
					Parallel_for_range(pool, columns, column_grain, cell_body);
				}
			};
			Tasks_Group group(pool);
			Submit_range(group, rows, row_grain, row_body);
			group.Wait();
			break;
		}
		}

		std::size_t wrong_cells = 0;
		for (std::size_t index = 0; index < cells.size(); ++index)
			if (cells[index] != (index < used ? 1 : 0)) ++wrong_cells;
		return wrong_cells == 0;
	}

	// Tres hilos registrados encadenan rondas de rango sobre el mismo pool. Los que esperan y
	// los workers roban de todos, así que las mitades de un rango las cortan, y escriben sus
	// casillas, hilos que no son su dueño. Con 0 workers solo avanzan los que esperan, robándose
	// entre ellos; con capacidad 2 casi cada corte se ejecuta dentro de quien lo hace.
	void Stress_ranges(unsigned workers, std::chrono::microseconds spin_budget, std::int64_t capacity, int rounds)
	{
		constexpr unsigned submitters = 3;
		Loom::Pool_Config config = Config(workers, submitters, capacity);
		config.spin_budget = spin_budget;
		Thread_Pool pool(config);

		std::atomic<unsigned> bad_rounds{0};
		std::atomic<unsigned> ready{0};
		std::vector<std::thread> threads;
		for (unsigned thread = 0; thread < submitters; ++thread)
		{
			threads.emplace_back([&, thread] {
				Thread_Registration registration(pool);
				ready.fetch_add(1);
				Spin_until([&ready] { return ready.load() == submitters; });

				Random random(seed + 500 + 10 * workers + thread);
				std::vector<int> cells(range_cells, 0);
				for (int round = 0; round < rounds; ++round)
					if (!Run_range_round(pool, random, cells)) bad_rounds.fetch_add(1);
			});
		}
		for (std::thread& thread : threads) thread.join();

		CHECK(bad_rounds.load() == 0);
	}

	void Report(const char* scenario, std::chrono::steady_clock::time_point start)
	{
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
		std::printf("  %-40s %6lld ms\n", scenario, static_cast<long long>(elapsed.count()));
		std::fflush(stdout);
	}
}

int main()
{
	const unsigned many = Default_workers();
	// El grupo 1 corre con presupuesto 0 y con el de por defecto (ver Config_with_spin).
	const std::chrono::microseconds spin_budgets[] = {std::chrono::microseconds{0}, Loom::Pool_Config{}.spin_budget};

	auto start = std::chrono::steady_clock::now();
	for (const std::chrono::microseconds spin_budget : spin_budgets)
	{
		Stress_submit_and_wait(1, spin_budget, 50000);
		Stress_submit_and_wait(many, spin_budget, 50000);
	}
	Report("enviar y esperar", start);

	start = std::chrono::steady_clock::now();
	for (const std::chrono::microseconds spin_budget : spin_budgets)
	{
		Stress_submit_without_helping(1, spin_budget, 20000);
		Stress_submit_without_helping(many, spin_budget, 20000);
	}
	Report("enviar sin ayudar (B2)", start);

	start = std::chrono::steady_clock::now();
	Stress_registration_churn(30000);
	Report("registrarse y darse de baja (H4)", start);

	start = std::chrono::steady_clock::now();
	Stress_create_and_destroy(2000);
	Report("crear y destruir el pool (A2)", start);

	start = std::chrono::steady_clock::now();
	for (const unsigned workers : {0u, 1u, many})
		for (const std::int64_t capacity : {std::int64_t{1024}, std::int64_t{2}})
			Stress_concurrent_submitters(workers, capacity, 400);
	Report("varios hilos registrados (T3, G8)", start);

	start = std::chrono::steady_clock::now();
	for (const unsigned workers : {0u, 1u, many})
		for (const std::chrono::microseconds spin_budget : spin_budgets)
			for (const std::int64_t capacity : {std::int64_t{1024}, std::int64_t{2}})
				Stress_ranges(workers, spin_budget, capacity, 2000);
	Report("rangos por mitades", start);

	return Loom_test::Result("Stress_pool");
}
