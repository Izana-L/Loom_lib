#include "Check.hpp"
#include <Loom/Parallel_algorithms.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <thread>
#include <type_traits>
#include <vector>

// Parallel_for: parte [begin, end) en hojas iguales, las reparte por mitades y llama a body(i)
// una vez por índice. Vuelve cuando han terminado todos. Con grain, las hojas son de grain
// índices o menos (tantas como end − begin entre grain, redondeando hacia arriba, sin tope); sin
// grain decide el pool: min(end − begin, leaves_per_thread × (workers + 1)) hojas. Los índices
// de una hoja corren seguidos, en orden y en un solo hilo.
//
// Como en el resto de pruebas, ninguna depende de en qué hilo cae cada índice (T7): solo de
// que cada uno corre una vez, de que ninguno se sale del rango y de que la llamada no se cuelga.

namespace
{
	using Loom::Pool_counter;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;
	using Worker_count = std::optional<unsigned>;
	// Empty means "the pool's default" (cores minus one).
	constexpr Worker_count default_workers = std::nullopt;

	constexpr std::int64_t default_capacity = 1024;
	// Capacidad mínima del deque: en cuanto la bajada empuja más de dos mitades, la que no cabe
	// se ejecuta dentro.
	constexpr std::int64_t tiny_capacity = 2;

	// Presupuesto de giro: 0 duerme en cuanto no hay nada que hacer; el de por defecto gira un
	// poco antes. La prueba de progreso corre con los dos.
	const std::chrono::microseconds no_spin{0};
	const std::chrono::microseconds default_spin = Loom::Pool_Config{}.spin_budget;

	// Hojas por hilo de la regla automática (Pool_Config::leaves_per_thread).
	constexpr unsigned default_leaves = Loom::Pool_Config{}.leaves_per_thread;

	Loom::Pool_Config Config(Worker_count workers, std::int64_t capacity = default_capacity, unsigned external_threads = 4,
							 std::chrono::microseconds spin_budget = default_spin,
							 unsigned leaves_per_thread = default_leaves)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		config.max_external_threads = external_threads;
		config.spin_budget = spin_budget;
		config.leaves_per_thread = leaves_per_thread;
		return config;
	}

	// Sin grano (automatic), el pool decide cuántas hojas; con grano, manda quien llama.
	using Grain = std::optional<std::size_t>;
	constexpr Grain automatic = std::nullopt;

	template <typename Body>
	void Parallel_for_with(Thread_Pool& pool, std::size_t begin, std::size_t end, Grain grain, const Body& body)
	{
		if (grain) Loom::Parallel_for(pool, begin, end, *grain, body);
		else Loom::Parallel_for(pool, begin, end, body);
	}

	// Hojas de un rango de count índices con grano: count / grain redondeando hacia arriba.
	std::size_t Leaves_for_grain(std::size_t count, std::size_t grain)
	{
		return count == 0 ? 0 : (count - 1) / grain + 1;
	}

	// Primer índice, contado desde begin, de la hoja leaf cuando count índices se parten en
	// leaves hojas iguales: las count % leaves primeras llevan un índice más.
	std::size_t Leaf_begin(std::size_t count, std::size_t leaves, std::size_t leaf)
	{
		return leaf * (count / leaves) + std::min(leaf, count % leaves);
	}

	bool All_equal(const std::vector<int>& slots, std::size_t first, std::size_t last, int expected)
	{
		for (std::size_t index = first; index < last; ++index)
			if (slots[index] != expected) return false;
		return true;
	}

	// ---- Cada índice, una vez ----

	struct Range
	{
		std::size_t begin;
		std::size_t end;
		std::size_t grain;
	};

	// Rangos vacíos, de un índice, menores que grain, iguales, algo mayores, de tamaño impar y
	// que no empiezan en 0. Cada índice de [begin, end) vale 1 y los de fuera siguen a 0. Un
	// índice fuera del vector no se escribe: se cuenta aparte.
	void Test_every_index_once(Worker_count workers, std::int64_t capacity)
	{
		constexpr std::size_t slot_count = 1100;
		constexpr Range ranges[] = {
			{0, 0, 1},       {5, 5, 1},      {0, 1, 1},       {0, 2, 1},       {0, 3, 1},
			{7, 8, 1},       {0, 1000, 1},   {0, 1000, 7},    {0, 1000, 64},   {0, 1000, 999},
			{0, 1000, 1000}, {0, 1000, 5000}, {17, 1017, 3},  {1, 1024, 2},    {100, 1099, 10},
		};

		Thread_Pool pool(Config(workers, capacity));
		Thread_Registration registration(pool);

		std::vector<int> slots(slot_count, 0);
		std::atomic<unsigned> out_of_range{0};
		unsigned failed_ranges = 0;
		for (const Range& range : ranges)
		{
			for (int& slot : slots) slot = 0;
			Loom::Parallel_for(pool, range.begin, range.end, range.grain, [&slots, &out_of_range](std::size_t index) {
				if (index >= slot_count) out_of_range.fetch_add(1);
				else ++slots[index];
			});

			if (!All_equal(slots, 0, range.begin, 0) || !All_equal(slots, range.begin, range.end, 1)
				|| !All_equal(slots, range.end, slot_count, 0))
				++failed_ranges;
		}

		CHECK(out_of_range.load() == 0);
		CHECK(failed_ranges == 0);
	}

	// Índices al final de size_t: el principio de cada hoja se calcula sin desbordar y end no se
	// visita. Con grain 1 cada hoja es un índice; con grain 7, 1000 / 7 no es exacto y las
	// primeras hojas llevan un índice más, también la última, que acaba justo en end. Sin grain,
	// las hojas que decida el pool, con varios índices cada una.
	void Test_indices_near_size_max()
	{
		constexpr std::size_t count = 1000;
		constexpr std::size_t end = std::numeric_limits<std::size_t>::max();
		constexpr std::size_t begin = end - count;

		Thread_Pool pool(Config(default_workers));
		Thread_Registration registration(pool);

		std::vector<int> slots(count, 0);
		std::atomic<unsigned> out_of_range{0};
		unsigned failed_grains = 0;
		for (const Grain grain : {Grain{1}, Grain{7}, automatic})
		{
			for (int& slot : slots) slot = 0;
			Parallel_for_with(pool, begin, end, grain, [&slots, &out_of_range](std::size_t index) {
				if (index < begin || index >= end) out_of_range.fetch_add(1);
				else ++slots[index - begin];
			});
			if (!All_equal(slots, 0, count, 1)) ++failed_grains;
		}

		CHECK(out_of_range.load() == 0);
		CHECK(failed_grains == 0);
	}

	// ---- Trozos que no se parten ----

	// Si el rango no pasa de grain, Parallel_for es un bucle normal: todos los índices en el
	// hilo que llama, en orden, y sin enviar ninguna tarea al pool.
	void Test_small_range_is_a_plain_loop()
	{
		constexpr std::size_t begin = 10;
		constexpr std::size_t end = 74;

		Thread_Pool pool(Config(2u));
		Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::atomic<unsigned> on_other_thread{0};
		// Solo lo toca este hilo: si otro hilo ejecutara un índice, la comprobación del
		// identificador lo detectaría antes de tocarlo.
		std::vector<std::size_t> order;
		unsigned wrong_order = 0;
		for (const std::size_t grain : {end - begin, end - begin + 1, std::numeric_limits<std::size_t>::max()})
		{
			order.clear();
			const Loom::Pool_counters before = pool.Counters();
			Loom::Parallel_for(pool, begin, end, grain, [&order, &on_other_thread, main_thread](std::size_t index) {
				if (std::this_thread::get_id() != main_thread)
				{
					on_other_thread.fetch_add(1);
					return;
				}
				order.push_back(index);
			});
			const Loom::Pool_counters delta = pool.Counters() - before;

			if (order.size() != end - begin) ++wrong_order;
			for (std::size_t position = 0; position < order.size(); ++position)
				if (order[position] != begin + position) ++wrong_order;
			// Es la única carga del pool: si se hubiera enviado algo, se habría ejecutado aquí.
			if (Thread_Pool::Counters_enabled()) CHECK(delta[Pool_counter::Executed_tasks] == 0);
		}

		CHECK(on_other_thread.load() == 0);
		CHECK(wrong_order == 0);
	}

	// ---- Sin workers ----

	// Con 0 workers todo corre en el hilo que llama, también con el deque lleno.
	void Test_no_workers_runs_on_caller(std::int64_t capacity)
	{
		constexpr std::size_t count = 1000;

		Thread_Pool pool(Config(0u, capacity, 1));
		Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::atomic<unsigned> on_other_thread{0};
		std::vector<int> slots(count, 0);
		Loom::Parallel_for(pool, 0, count, 1, [&slots, &on_other_thread, main_thread](std::size_t index) {
			if (std::this_thread::get_id() != main_thread)
			{
				on_other_thread.fetch_add(1);
				return;
			}
			++slots[index];
		});

		CHECK(on_other_thread.load() == 0);
		CHECK(All_equal(slots, 0, count, 1));
	}

	// ---- El cuerpo ----

	// Un cuerpo que no se puede copiar ni mover: Parallel_for lo pasa por referencia hasta las
	// hojas y lo llama como const.
	class Pinned_body
	{
	public:
		explicit Pinned_body(std::vector<int>& target) noexcept : slots(&target) {}
		Pinned_body(const Pinned_body&) = delete;
		Pinned_body& operator=(const Pinned_body&) = delete;

		void operator()(std::size_t index) const noexcept { ++(*slots)[index]; }

	private:
		std::vector<int>* slots;
	};
	static_assert(!std::is_copy_constructible_v<Pinned_body>);
	static_assert(!std::is_move_constructible_v<Pinned_body>);

	void Test_body_is_not_copied(Worker_count workers)
	{
		constexpr std::size_t count = 1000;

		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		std::vector<int> slots(count, 0);
		const Pinned_body body(slots);
		Loom::Parallel_for(pool, 0, count, 3, body);

		CHECK(All_equal(slots, 0, count, 1));
	}

	// ---- Anidado y concurrente ----

	// Parallel_for dentro de Parallel_for: el cuerpo de fuera, que corre en un worker o en el
	// hilo que llama, recorre las columnas de su fila con otro Parallel_for. Cada casilla, una vez.
	void Test_nested(Worker_count workers, std::int64_t capacity)
	{
		constexpr std::size_t rows = 64;
		constexpr std::size_t columns = 64;

		Thread_Pool pool(Config(workers, capacity));
		Thread_Registration registration(pool);

		std::vector<int> cells(rows * columns, 0);
		Loom::Parallel_for(pool, 0, rows, 1, [&pool, &cells](std::size_t row) {
			Loom::Parallel_for(pool, 0, columns, 4, [&cells, row](std::size_t column) { ++cells[row * columns + column]; });
		});

		CHECK(All_equal(cells, 0, rows * columns, 1));
	}

	// Varios hilos registrados llaman a Parallel_for a la vez sobre el mismo pool, cada uno con
	// su vector. Los workers roban de todos y ninguno pierde ni repite índices.
	void Test_concurrent_callers()
	{
		constexpr unsigned callers = 3;
		constexpr std::size_t count = 5000;
		constexpr int rounds = 20;

		Thread_Pool pool(Config(2u, default_capacity, callers));

		std::vector<std::vector<int>> slots(callers, std::vector<int>(count, 0));
		std::atomic<unsigned> ready{0};
		std::vector<std::thread> threads;
		for (unsigned caller = 0; caller < callers; ++caller)
		{
			threads.emplace_back([&pool, &slots, &ready, caller] {
				Thread_Registration registration(pool);
				ready.fetch_add(1);
				while (ready.load() < callers) std::this_thread::yield();

				std::vector<int>& own = slots[caller];
				for (int round = 0; round < rounds; ++round)
					Loom::Parallel_for(pool, 0, count, 8, [&own](std::size_t index) { ++own[index]; });
			});
		}
		for (std::thread& thread : threads) thread.join();

		for (const std::vector<int>& own : slots)
			CHECK(All_equal(own, 0, count, rounds));
	}

	// ---- Progreso ----

	// W workers y el hilo que llama, W + 1 índices con grain 1, y cada índice apunta su hilo,
	// avisa de que ha empezado y no acaba hasta que han empezado todos. Solo termina si el
	// reparto por mitades llega a los W workers y estos despiertan: si alguno se quedara
	// dormido con trabajo pendiente, la prueba se colgaría y ctest la daría por fallida al pasar
	// su tiempo límite. Antes de cada ronda se deja que los workers se duerman.
	//
	// Con presupuesto de giro 0, un worker que no encuentra nada se duerme enseguida: las
	// mitades que otro worker corta después tienen que despertar a quien haga falta.
	void Test_every_thread_takes_part(unsigned workers, std::chrono::microseconds spin_budget)
	{
		constexpr int round_count = 20;

		Thread_Pool pool(Config(workers, default_capacity, 4, spin_budget));
		Thread_Registration registration(pool);

		const std::size_t count = std::size_t{workers} + 1;
		std::vector<std::thread::id> threads(count);
		unsigned rounds_with_shared_thread = 0;
		for (int round = 0; round < round_count; ++round)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));

			std::atomic<std::size_t> started{0};
			Loom::Parallel_for(pool, 0, count, 1, [&started, &threads, count](std::size_t index) {
				threads[index] = std::this_thread::get_id();
				started.fetch_add(1);
				while (started.load() < count) std::this_thread::yield();
			});

			if (std::set<std::thread::id>(threads.begin(), threads.end()).size() != count)
				++rounds_with_shared_thread;
		}

		CHECK(rounds_with_shared_thread == 0);
	}
	// ---- Despertar ----

	// La llamada de arriba despierta de golpe a los workers dormidos que va a necesitar,
	// min(hojas - 1, workers), antes de que el hilo que llama ejecute su primer índice. Las
	// hojas se estiman como el redondeo hacia arriba de (end - begin) / grain.
	//
	// Cada caso usa un pool nuevo y espera, sin plazos, a que se hayan dormido todos sus
	// workers. Hasta entonces nadie ha enviado nada, así que cada worker se duerme una sola vez
	// y nadie lo ha despertado. begin lo ejecuta siempre el hilo que llama: es la hoja en la que
	// acaba su bajada por la izquierda. Los workers también pueden despertar a otros por su
	// cuenta, así que se comprueba que hay al menos los esperados.
	//
	// Necesita los contadores: sin ellos no comprueba nada.
	void Test_wakes_sleepers_before_first_index()
	{
		if (!Thread_Pool::Counters_enabled()) return;

		constexpr unsigned workers = 3;
		struct Wake_case
		{
			std::size_t count;
			std::size_t grain;
			std::uint64_t expected_wakes;
		};
		constexpr Wake_case cases[] = {
			{64, 1, 3},  // 64 hojas: los 3 workers
			{3, 1, 2},   // 3 hojas: 2
			{10, 4, 2},  // 10 / 4 hacia arriba, 3 hojas: 2
			{2, 1, 1},   // 2 hojas: 1
		};

		unsigned not_on_caller = 0;
		unsigned too_few_wakes = 0;
		for (const Wake_case& wake_case : cases)
		{
			Thread_Pool pool(Config(workers));
			Thread_Registration registration(pool);
			while (pool.Counters()[Pool_counter::Worker_sleeps] < workers) std::this_thread::yield();

			const Loom::Pool_counters before = pool.Counters();
			const std::thread::id main_thread = std::this_thread::get_id();
			bool first_index_on_caller = false;
			std::uint64_t wakes_at_first_index = 0;
			Loom::Parallel_for(pool, 0, wake_case.count, wake_case.grain,
				[&pool, &before, &first_index_on_caller, &wakes_at_first_index, main_thread](std::size_t index) {
					if (index != 0) return;
					first_index_on_caller = std::this_thread::get_id() == main_thread;
					wakes_at_first_index = (pool.Counters() - before)[Pool_counter::Worker_wakes];
				});

			if (!first_index_on_caller) ++not_on_caller;
			if (wakes_at_first_index < wake_case.expected_wakes) ++too_few_wakes;
		}

		CHECK(not_on_caller == 0);
		CHECK(too_few_wakes == 0);
	}

	// ---- Grano automático ----

	// Sin grano, cada índice una vez con N menor, igual y mayor que el número de hojas, con
	// resto, y con rangos que no empiezan en 0. Con 0 workers y 8 hojas por hilo hay 8 hojas;
	// con 2 workers, 24.
	void Test_automatic_every_index_once(unsigned workers, std::int64_t capacity)
	{
		constexpr std::size_t slot_count = 1100;
		constexpr std::size_t offset = 37;

		Thread_Pool pool(Config(workers, capacity, 4, default_spin, 8));
		Thread_Registration registration(pool);

		const std::size_t leaves = 8 * (std::size_t{workers} + 1);
		const std::size_t counts[] = {0, 1, 10, leaves - 1, leaves, leaves + 1, 4 * leaves + 3, 1000};

		std::vector<int> slots(slot_count, 0);
		std::atomic<unsigned> out_of_range{0};
		unsigned failed_ranges = 0;
		for (const std::size_t begin : {std::size_t{0}, offset})
		{
			for (const std::size_t count : counts)
			{
				const std::size_t end = begin + count;
				for (int& slot : slots) slot = 0;
				Loom::Parallel_for(pool, begin, end, [&slots, &out_of_range](std::size_t index) {
					if (index >= slot_count) out_of_range.fetch_add(1);
					else ++slots[index];
				});

				if (!All_equal(slots, 0, begin, 0) || !All_equal(slots, begin, end, 1) || !All_equal(slots, end, slot_count, 0))
					++failed_ranges;
			}
		}

		CHECK(out_of_range.load() == 0);
		CHECK(failed_ranges == 0);
	}

	// Cuántas tareas envía Parallel_for: una por hoja menos la primera, que ejecuta quien llama
	// sin pasar por el pool, y ninguna si todo cabe en una hoja. Sin grano, las hojas son
	// min(N, leaves_per_thread × (workers + 1)), con leaves_per_thread 1, 8 y uno mayor que
	// cualquier N; con 0 workers y 1 hoja por hilo es un bucle normal. Con grano, N / grain
	// hacia arriba, sin tope. Es la única carga del pool, así que tras la llamada Executed_tasks
	// ha subido exactamente en las tareas del rango (S6). Cada índice corre una vez.
	//
	// Necesita los contadores para contar tareas; sin ellos solo comprueba los índices.
	void Test_task_count(Worker_count workers)
	{
		constexpr std::size_t counts[] = {0, 1, 2, 10, 24, 25, 100, 1000};
		constexpr std::size_t max_count = 1000;
		const bool counters = Thread_Pool::Counters_enabled();

		std::size_t wrong_tasks = 0;
		std::size_t wrong_indices = 0;
		for (const unsigned leaves_per_thread : {1u, 8u, static_cast<unsigned>(max_count) + 1})
		{
			Thread_Pool pool(Config(workers, default_capacity, 4, default_spin, leaves_per_thread));
			Thread_Registration registration(pool);
			const std::size_t threads = std::size_t{pool.Worker_count()} + 1;

			std::vector<int> slots(max_count, 0);
			const auto body = [&slots](std::size_t index) { ++slots[index]; };
			for (const std::size_t count : counts)
			{
				for (const Grain grain : {automatic, Grain{1}, Grain{3}, Grain{7}, Grain{count + 5}})
				{
					const std::size_t leaves = grain ? Leaves_for_grain(count, *grain)
													 : std::min(count, leaves_per_thread * threads);
					const std::size_t expected = leaves > 1 ? leaves - 1 : 0;

					for (int& slot : slots) slot = 0;
					const Loom::Pool_counters before = pool.Counters();
					Parallel_for_with(pool, 0, count, grain, body);
					const Loom::Pool_counters delta = pool.Counters() - before;

					if (counters && delta[Pool_counter::Executed_tasks] != expected) ++wrong_tasks;
					if (!All_equal(slots, 0, count, 1) || !All_equal(slots, count, max_count, 0)) ++wrong_indices;
				}
			}
		}

		CHECK(wrong_tasks == 0);
		CHECK(wrong_indices == 0);
	}

	// Cuántos índices ha ejecutado ya este hilo: la secuencia de un índice dice en qué orden
	// corrió dentro de su hilo.
	thread_local std::size_t sequence = 0;

	// Los índices de una hoja corren seguidos, en orden y en un solo hilo, y la primera hoja, en
	// el que llama. Cada índice apunta su hilo y su número de secuencia en ese hilo; dentro de
	// cada hoja, cada índice tiene que tener el mismo hilo que el anterior y la secuencia
	// siguiente. Los bordes de las hojas salen de N y del número de hojas: con grano, N / grain
	// hacia arriba; sin él, Leaf_count. El rango no empieza en 0. Cada casilla la escribe un
	// solo hilo y se lee después de que vuelva Parallel_for.
	void Test_leaf_runs_in_order_on_one_thread(Worker_count workers)
	{
		constexpr std::size_t begin = 100;
		constexpr std::size_t count = 1000;

		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::vector<std::thread::id> thread_of(count);
		std::vector<std::size_t> sequence_of(count, 0);
		const auto body = [&thread_of, &sequence_of](std::size_t index) {
			thread_of[index - begin] = std::this_thread::get_id();
			sequence_of[index - begin] = sequence++;
		};
		std::size_t broken = 0;
		std::size_t single_index_leaves = 0;
		unsigned first_leaf_elsewhere = 0;
		for (const Grain grain : {automatic, Grain{7}})
		{
			const std::size_t leaves = grain ? Leaves_for_grain(count, *grain) : pool.Leaf_count(count);
			Parallel_for_with(pool, begin, begin + count, grain, body);

			for (std::size_t leaf = 0; leaf < leaves; ++leaf)
			{
				const std::size_t first = Leaf_begin(count, leaves, leaf);
				const std::size_t end = Leaf_begin(count, leaves, leaf + 1);
				if (end - first < 2) ++single_index_leaves;
				for (std::size_t index = first + 1; index < end; ++index)
					if (thread_of[index] != thread_of[index - 1] || sequence_of[index] != sequence_of[index - 1] + 1)
						++broken;
			}
			if (thread_of[0] != main_thread) ++first_leaf_elsewhere;
		}

		// Si todas las hojas fueran de un índice, la prueba no comprobaría nada.
		CHECK(single_index_leaves == 0);
		CHECK(broken == 0);
		CHECK(first_leaf_elsewhere == 0);
	}
}

int main()
{
	Test_indices_near_size_max();
	Test_small_range_is_a_plain_loop();
	Test_concurrent_callers();
	for (const std::int64_t capacity : {default_capacity, tiny_capacity})
		Test_no_workers_runs_on_caller(capacity);

	for (const Worker_count workers : {Worker_count{0u}, Worker_count{1u}, Worker_count{2u}, default_workers})
	{
		Test_body_is_not_copied(workers);
		for (const std::int64_t capacity : {default_capacity, tiny_capacity})
		{
			Test_every_index_once(workers, capacity);
			Test_nested(workers, capacity);
		}
	}
	for (const std::chrono::microseconds spin_budget : {no_spin, default_spin})
		for (const unsigned workers : {1u, 2u, 3u})
			Test_every_thread_takes_part(workers, spin_budget);
	Test_wakes_sleepers_before_first_index();
	for (const Worker_count workers : {Worker_count{0u}, Worker_count{2u}, default_workers})
	{
		Test_task_count(workers);
		Test_leaf_runs_in_order_on_one_thread(workers);
	}
	for (const unsigned workers : {0u, 2u})
		for (const std::int64_t capacity : {default_capacity, tiny_capacity})
			Test_automatic_every_index_once(workers, capacity);

	return Loom_test::Result("Test_parallel_for");
}
