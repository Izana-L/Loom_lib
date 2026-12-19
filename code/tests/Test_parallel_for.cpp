#include "Check.hpp"
#include <Loom/Parallel_algorithms.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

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

// Parallel_for: parte [begin, end) en hojas iguales de grain índices o menos (tantas como
// end − begin entre grain, redondeando hacia arriba), las reparte por mitades y llama a body(i)
// una vez por índice. Vuelve cuando han terminado todos.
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

	Loom::Pool_Config Config(Worker_count workers, std::int64_t capacity = default_capacity, unsigned external_threads = 4,
							 std::chrono::microseconds spin_budget = default_spin)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		config.max_external_threads = external_threads;
		config.spin_budget = spin_budget;
		return config;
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
	// primeras hojas llevan un índice más, también la última, que acaba justo en end.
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
		for (const std::size_t grain : {std::size_t{1}, std::size_t{7}})
		{
			for (int& slot : slots) slot = 0;
			Loom::Parallel_for(pool, begin, end, grain, [&slots, &out_of_range](std::size_t index) {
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

	return Loom_test::Result("Test_parallel_for");
}
