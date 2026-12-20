#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <chrono>
#include <memory>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <optional>


namespace
{
	using Loom::Tasks_Group;
	using Worker_count = std::optional<unsigned>;
	// Empty means "the pool's default" (cores minus one).
	constexpr Worker_count default_workers = std::nullopt;

	constexpr std::int64_t default_capacity = 1024;
	// Capacidad mínima del deque: casi todo se ejecuta inline dentro de Submit.
	constexpr std::int64_t tiny_capacity = 2;

	// Presupuesto de giro: 0 duerme en cuanto no hay nada que hacer; el de por defecto gira un
	// poco antes. Las pruebas de despertar corren con los dos.
	const std::chrono::microseconds no_spin{0};
	const std::chrono::microseconds default_spin = Loom::Pool_Config{}.spin_budget;

	// Hojas por hilo de la regla automática (Pool_Config::leaves_per_thread).
	constexpr unsigned default_leaves = Loom::Pool_Config{}.leaves_per_thread;

	Loom::Pool_Config Config(Worker_count workers, std::int64_t capacity = default_capacity,
							 std::chrono::microseconds spin_budget = default_spin,
							 unsigned leaves_per_thread = default_leaves)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		config.spin_budget = spin_budget;
		config.leaves_per_thread = leaves_per_thread;
		return config;
	}

	// Sin grano (automatic), el pool decide cuántas hojas; con grano, manda quien llama.
	using Grain = std::optional<std::size_t>;
	constexpr Grain automatic = std::nullopt;

	template <typename Body>
	void Submit_range(Tasks_Group& group, std::size_t count, Grain grain, const Body& body)
	{
		if (grain) group.Submit_for_each(count, *grain, body);
		else group.Submit_for_each(count, body);
	}

	// Hojas de un rango de count índices con grano: count / grain redondeando hacia arriba.
	std::size_t Leaves_for_grain(std::size_t count, std::size_t grain)
	{
		return count == 0 ? 0 : (count - 1) / grain + 1;
	}

	// Primer índice de la hoja leaf cuando count índices se parten en leaves hojas iguales: las
	// count % leaves primeras llevan un índice más. Con leaf == leaves da count.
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

	// ---- El tipo ----

	// No se copia ni se mueve: los Task guardan la dirección de su contador.
	static_assert(!std::is_copy_constructible_v<Tasks_Group>);
	static_assert(!std::is_move_constructible_v<Tasks_Group>);
	static_assert(!std::is_copy_assignable_v<Tasks_Group>);
	static_assert(!std::is_move_assignable_v<Tasks_Group>);

	// Un Task por línea de caché.
	static_assert(alignof(Loom::Task) == 64);

	// Nada lanza: quedarse sin memoria termina el programa.
	static_assert(std::is_nothrow_constructible_v<Tasks_Group, Loom::Thread_Pool&>);
	static_assert(std::is_nothrow_default_constructible_v<Tasks_Group>);
	static_assert(std::is_nothrow_destructible_v<Tasks_Group>);
	static_assert(noexcept(std::declval<Tasks_Group&>().Wait()));
	static_assert(noexcept(std::declval<Tasks_Group&>().Submit([] {})));
	using Empty_body = decltype([](std::size_t) {});
	static_assert(noexcept(std::declval<Tasks_Group&>().Submit_for_each(std::size_t{1}, std::declval<const Empty_body&>())));
	// Un cuerpo con nombre se acepta; un temporal o un std::move no compilan.
	template <typename Body>
	concept Accepts_body = requires(Tasks_Group& group) { group.Submit_for_each(std::size_t{1}, std::declval<Body>()); };
	static_assert(Accepts_body<Empty_body&>);
	static_assert(Accepts_body<const Empty_body&>);
	static_assert(!Accepts_body<Empty_body>);
	static_assert(!Accepts_body<const Empty_body>);
	static_assert(!Accepts_body<Empty_body&&>);
	// Lo mismo con grano.
	static_assert(noexcept(std::declval<Tasks_Group&>().Submit_for_each(std::size_t{1}, std::size_t{1},
																		std::declval<const Empty_body&>())));
	template <typename Body>
	concept Accepts_body_with_grain = requires(Tasks_Group& group) {
		group.Submit_for_each(std::size_t{1}, std::size_t{1}, std::declval<Body>());
	};
	static_assert(Accepts_body_with_grain<Empty_body&>);
	static_assert(Accepts_body_with_grain<const Empty_body&>);
	static_assert(!Accepts_body_with_grain<Empty_body>);
	static_assert(!Accepts_body_with_grain<const Empty_body>);
	static_assert(!Accepts_body_with_grain<Empty_body&&>);

	// ---- Esperar ----

	// Wait sobre un Group vacío vuelve, también dos veces seguidas, y el destructor de un
	// Group que nunca se usó también. Después el Group sigue sirviendo.
	void Test_wait_on_empty_group()
	{
		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		int value = 0;
		Tasks_Group group(pool);
		group.Wait();
		group.Wait();
		{
			Tasks_Group unused(pool);
		}

		group.Submit([&value] { value = 1; });
		group.Wait();
		CHECK(value == 1);
	}

	// Cada tarea suma uno en su casilla y tras Wait todas valen exactamente 1: ninguna se
	// pierde ni se ejecuta dos veces. 1000 no es múltiplo del tamaño de bloque (64), así que
	// se cruzan varios bloques y el último queda a medias.
	void Test_every_task_runs_once(Worker_count workers)
	{
		constexpr std::size_t task_count = 1000;

		Loom::Thread_Pool pool(Config(workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(task_count, 0);
		Tasks_Group group(pool);
		for (std::size_t index = 0; index < task_count; ++index)
			group.Submit([&slots, index] { ++slots[index]; });
		group.Wait();

		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// Salir de ámbito sin llamar a Wait también espera: al salir, todas las tareas han
	// terminado.
	void Test_destructor_waits()
	{
		constexpr std::size_t task_count = 1000;

		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(task_count, 0);
		{
			Tasks_Group group(pool);
			for (std::size_t index = 0; index < task_count; ++index)
				group.Submit([&slots, index] { ++slots[index]; });
		}

		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// El mismo Group, 1000 rondas de enviar y esperar, con un número de tareas distinto en
	// cada ronda. 37 y 201 son primos entre sí, así que el número recorre todos los valores de
	// 0 a 200: rondas vacías, bloques a medias y bloques justos (64, 128, 192). Comprueba que
	// los bloques se reutilizan bien tras cada Wait.
	void Test_group_reuse(Worker_count workers)
	{
		constexpr std::size_t round_count = 1000;
		constexpr std::size_t max_tasks = 200;

		Loom::Thread_Pool pool(Config(workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(max_tasks, 0);
		Tasks_Group group(pool);
		std::size_t failed_rounds = 0;
		for (std::size_t round = 0; round < round_count; ++round)
		{
			const std::size_t task_count = (round * 37) % (max_tasks + 1);
			for (int& slot : slots) slot = 0;

			for (std::size_t index = 0; index < task_count; ++index)
				group.Submit([&slots, index] { ++slots[index]; });
			group.Wait();

			if (!All_equal(slots, 0, task_count, 1) || !All_equal(slots, task_count, max_tasks, 0))
				++failed_rounds;
		}

		CHECK(failed_rounds == 0);
	}

	// Dos Groups vivos en el mismo hilo, con envíos intercalados. Cada Wait espera a las
	// tareas de su Group; las del otro solo se leen después de su propio Wait.
	void Test_two_groups_same_thread()
	{
		constexpr std::size_t task_count = 300;

		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots_a(task_count, 0);
		std::vector<int> slots_b(task_count, 0);
		Tasks_Group group_a(pool);
		Tasks_Group group_b(pool);
		for (std::size_t index = 0; index < task_count; ++index)
		{
			group_a.Submit([&slots_a, index] { ++slots_a[index]; });
			group_b.Submit([&slots_b, index] { ++slots_b[index]; });
		}

		group_a.Wait();
		CHECK(All_equal(slots_a, 0, task_count, 1));
		group_b.Wait();
		CHECK(All_equal(slots_b, 0, task_count, 1));
	}

	// ---- El callable ----

	// Cuenta sus copias y las destrucciones de los objetos que no se han movido. Un objeto
	// movido es solo una cáscara vacía, así que su destrucción no cuenta.
	class Counted_callable
	{
	public:
		Counted_callable(std::atomic<int>& copy_counter, std::atomic<int>& destruction_counter, int& target) noexcept
			: copies(&copy_counter), destructions(&destruction_counter), slot(&target)
		{
		}
		Counted_callable(const Counted_callable& other) noexcept
			: copies(other.copies), destructions(other.destructions), slot(other.slot)
		{
			copies->fetch_add(1, std::memory_order_relaxed);
		}
		Counted_callable(Counted_callable&& other) noexcept
			: copies(other.copies), destructions(other.destructions), slot(other.slot)
		{
			other.moved_from = true;
		}
		Counted_callable& operator=(const Counted_callable&) = delete;
		Counted_callable& operator=(Counted_callable&&) = delete;
		~Counted_callable()
		{
			if (!moved_from) destructions->fetch_add(1, std::memory_order_relaxed);
		}

		void operator()() noexcept { ++*slot; }
		bool Was_moved_from() const noexcept { return moved_from; }

	private:
		std::atomic<int>* copies;
		std::atomic<int>* destructions;
		int* slot;
		bool moved_from = false;
	};

	// Un callable que solo se puede mover compila y se ejecuta.
	void Test_move_only_callable()
	{
		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		auto value = std::make_unique<int>(42);
		int result = 0;
		Tasks_Group group(pool);
		group.Submit([owned = std::move(value), &result] { result = *owned; });
		group.Wait();

		CHECK(result == 42);
	}

	// Un temporal se mueve sin copiarse, y al volver Wait cada callable ya se ha destruido
	// una vez.
	void Test_temporary_is_never_copied()
	{
		constexpr std::size_t task_count = 200;

		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		std::atomic<int> copies{0};
		std::atomic<int> destructions{0};
		std::vector<int> slots(task_count, 0);
		Tasks_Group group(pool);
		for (std::size_t index = 0; index < task_count; ++index)
			group.Submit(Counted_callable(copies, destructions, slots[index]));
		group.Wait();

		CHECK(copies.load() == 0);
		CHECK(destructions.load() == static_cast<int>(task_count));
		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// Un callable con nombre se copia una vez y el original queda intacto: Submit reenvía,
	// no mueve lo que no es suyo.
	void Test_named_callable_is_copied()
	{
		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		std::atomic<int> copies{0};
		std::atomic<int> destructions{0};
		int slot = 0;
		Counted_callable named(copies, destructions, slot);
		Tasks_Group group(pool);
		group.Submit(named);
		group.Wait();

		CHECK(copies.load() == 1);
		CHECK(!named.Was_moved_from());
		CHECK(destructions.load() == 1);
		CHECK(slot == 1);
	}

	// ---- Deque lleno ----

	// Con un solo worker ocupado y un deque de capacidad 2, casi todos los Submit encuentran
	// el deque lleno y ejecutan la tarea dentro. Todas las casillas valen 1 igualmente.
	//
	// Para que el deque se llene de verdad, la primera tarea bloquea al único worker hasta que
	// la prueba la suelta. Si el worker no despertara para robarla, la prueba se colgaría en
	// el primer bucle: sería un despertar perdido en el pool.
	void Test_full_deque_runs_inline()
	{
		constexpr std::size_t task_count = 1000;

		Loom::Thread_Pool pool(Config(1, tiny_capacity));
		Loom::Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::atomic<bool> blocker_started{false};
		std::atomic<bool> release_blocker{false};
		// Solo los escribe y los lee el hilo principal: las tareas que corren en el worker
		// no llegan a leerlos.
		bool inside_submit = false;
		int inline_count = 0;
		std::vector<int> slots(task_count, 0);
		Tasks_Group group(pool);

		group.Submit([&blocker_started, &release_blocker] {
			blocker_started.store(true);
			while (!release_blocker.load()) std::this_thread::yield();
		});
		while (!blocker_started.load()) std::this_thread::yield();

		for (std::size_t index = 0; index < task_count; ++index)
		{
			inside_submit = true;
			group.Submit([&slots, &inside_submit, &inline_count, main_thread, index] {
				++slots[index];
				if (std::this_thread::get_id() == main_thread && inside_submit) ++inline_count;
			});
			inside_submit = false;
		}
		release_blocker.store(true);
		group.Wait();

		CHECK(inline_count > 0);
		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// ---- Trabajo anidado ----

	// Cada nodo crea su propio Group con el constructor por defecto (el pool del hilo), envía
	// dos hijos y los espera. Las hojas suman uno. La raíz corre en el hilo principal y los
	// demás nodos donde caigan, así que el constructor por defecto se prueba en el hilo
	// registrado y en los workers.
	void Run_tree_node(int depth, std::atomic<int>& leaves)
	{
		if (depth == 0)
		{
			leaves.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		Tasks_Group children;
		children.Submit([depth, &leaves] { Run_tree_node(depth - 1, leaves); });
		children.Submit([depth, &leaves] { Run_tree_node(depth - 1, leaves); });
		children.Wait();
	}

	void Test_nested_tree(Worker_count workers, std::int64_t capacity)
	{
		constexpr int depth = 10;

		Loom::Thread_Pool pool(Config(workers, capacity));
		Loom::Thread_Registration registration(pool);

		std::atomic<int> leaves{0};
		Run_tree_node(depth, leaves);

		CHECK(leaves.load() == 1 << depth);
	}

	// ---- Submit_for_each ----
	//
	// Sin grano, el pool decide: min(N, leaves_per_thread × (workers + 1)) hojas. Con grano,
	// N / grain redondeando hacia arriba, sin tope. Cada hoja es una tarea, también la primera.

	// Cada índice de 0 a count − 1 se ejecuta una vez y ninguno de fuera. Con grano 1 cada índice
	// es una hoja y los tamaños rozan los bordes del reparto por mitades: 0 (no llama al cuerpo
	// ni reserva nada), 1 (una hoja, sin cortes), 2 (un corte), 3 y 5 (mitades desiguales),
	// potencias de dos y sus vecinos (4, 63, 64, 67, 68, 69) y rangos con muchos niveles de
	// cortes (200 y 1000). Con grano 7 las hojas llevan varios índices y resto; sin grano, los
	// rangos pequeños tienen una hoja por índice y los grandes, hojas de varios. El cuerpo vive
	// hasta Wait: las tareas lo usan por referencia.
	void Test_for_each_every_index_once(Worker_count workers, std::int64_t capacity)
	{
		constexpr std::size_t counts[] = {0, 1, 2, 3, 4, 5, 63, 64, 67, 68, 69, 200, 1000};
		constexpr std::size_t max_count = 1000;

		Loom::Thread_Pool pool(Config(workers, capacity));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(max_count + 1, 0);
		const auto body = [&slots](std::size_t index) { ++slots[index]; };
		std::size_t failed_counts = 0;
		for (const Grain grain : {automatic, Grain{1}, Grain{7}})
		{
			for (const std::size_t count : counts)
			{
				for (int& slot : slots) slot = 0;
				Tasks_Group group(pool);
				Submit_range(group, count, grain, body);
				group.Wait();

				if (!All_equal(slots, 0, count, 1) || !All_equal(slots, count, slots.size(), 0))
					++failed_counts;
			}
		}

		CHECK(failed_counts == 0);
	}

	// El mismo Group, rondas que mezclan Submit y Submit_for_each en cuatro tramos (Submit,
	// Submit_for_each, Submit, Submit_for_each) con tamaños que van de 0 a 200. Submit guarda sus
	// tareas en el almacén del Group y cada Submit_for_each en su propia reserva, pero todos
	// cuentan en el mismo contador de pendientes: ninguna tarea se pierde ni se ejecuta dos
	// veces, Wait espera a todas y libera las reservas, y los bloques se reutilizan bien tras
	// cada Wait.
	void Test_for_each_mixed_with_submit(Worker_count workers)
	{
		constexpr std::size_t round_count = 300;
		constexpr std::size_t max_tasks = 200;

		Loom::Thread_Pool pool(Config(workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(max_tasks, 0);
		Tasks_Group group(pool);
		std::size_t failed_rounds = 0;
		for (std::size_t round = 0; round < round_count; ++round)
		{
			const std::size_t task_count = (round * 37) % (max_tasks + 1);
			const std::size_t first_cut = task_count / 4;
			const std::size_t second_cut = task_count / 2;
			const std::size_t third_cut = task_count - task_count / 4;
			for (int& slot : slots) slot = 0;

			const auto second_body = [&slots, first_cut](std::size_t index) { ++slots[first_cut + index]; };
			const auto fourth_body = [&slots, third_cut](std::size_t index) { ++slots[third_cut + index]; };
			for (std::size_t index = 0; index < first_cut; ++index)
				group.Submit([&slots, index] { ++slots[index]; });
			group.Submit_for_each(second_cut - first_cut, second_body);
			for (std::size_t index = second_cut; index < third_cut; ++index)
				group.Submit([&slots, index] { ++slots[index]; });
			group.Submit_for_each(task_count - third_cut, fourth_body);
			group.Wait();

			if (!All_equal(slots, 0, task_count, 1) || !All_equal(slots, task_count, max_tasks, 0))
				++failed_rounds;
		}

		CHECK(failed_rounds == 0);
	}

	// Un cuerpo que no se puede copiar ni mover: las tareas lo llaman por referencia, todas al
	// mismo objeto y como const.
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

	void Test_for_each_body_is_not_copied()
	{
		constexpr std::size_t task_count = 1000;

		Loom::Thread_Pool pool(Config(default_workers));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(task_count, 0);
		const Pinned_body body(slots);
		Tasks_Group group(pool);
		group.Submit_for_each(task_count, body);
		group.Wait();

		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// Con 0 workers nadie roba: con la capacidad por defecto las mitades de la bajada y la
	// primera hoja caben en el deque, Submit_for_each no ejecuta ninguna y todas corren en Wait,
	// en el hilo que envía, que es también el que corta las mitades.
	void Test_for_each_no_workers()
	{
		constexpr std::size_t task_count = 300;

		Loom::Thread_Pool pool(Config(0u));
		Loom::Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::atomic<unsigned> on_other_thread{0};
		// Solo los escribe y los lee este hilo: si otro hilo ejecutara una tarea, la
		// comprobación del identificador lo detectaría antes de tocarlos.
		std::vector<int> slots(task_count, 0);
		std::size_t ran = 0;
		const auto body = [&slots, &ran, &on_other_thread, main_thread](std::size_t index) {
			if (std::this_thread::get_id() != main_thread)
			{
				on_other_thread.fetch_add(1);
				return;
			}
			++slots[index];
			++ran;
		};

		Tasks_Group group(pool);
		group.Submit_for_each(task_count, body);
		const std::size_t ran_before_wait = ran;
		group.Wait();

		CHECK(on_other_thread.load() == 0);
		CHECK(ran_before_wait == 0);
		CHECK(ran == task_count);
		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// Como Test_full_deque_runs_inline, pero con Submit_for_each y grano 1 (1000 hojas): el único
	// worker está ocupado y el deque tiene capacidad 2. Las dos primeras mitades de la bajada
	// caben; desde la tercera, Push_task devuelve false y esa mitad, con todo lo que corta, se
	// ejecuta dentro de Submit_for_each. Todas las casillas valen 1 igualmente.
	void Test_for_each_full_deque_runs_inline()
	{
		constexpr std::size_t task_count = 1000;

		Loom::Thread_Pool pool(Config(1u, tiny_capacity));
		Loom::Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::atomic<bool> blocker_started{false};
		std::atomic<bool> release_blocker{false};
		// Solo los escribe y los lee el hilo principal: las tareas que corren en el worker no
		// llegan a leerlos.
		bool inside_submit = false;
		int inline_count = 0;
		std::vector<int> slots(task_count, 0);
		Tasks_Group group(pool);

		group.Submit([&blocker_started, &release_blocker] {
			blocker_started.store(true);
			while (!release_blocker.load()) std::this_thread::yield();
		});
		while (!blocker_started.load()) std::this_thread::yield();

		const auto body = [&slots, &inside_submit, &inline_count, main_thread](std::size_t index) {
			++slots[index];
			if (std::this_thread::get_id() == main_thread && inside_submit) ++inline_count;
		};
		inside_submit = true;
		group.Submit_for_each(task_count, 1, body);
		inside_submit = false;
		release_blocker.store(true);
		group.Wait();

		CHECK(inline_count > 0);
		CHECK(All_equal(slots, 0, task_count, 1));
	}

	// El mismo Group, rondas con tres rangos antes de cada Wait: uno de 1 índice, otro de 2 y
	// otro que va de 0 a 200 (37 y 201 son primos entre sí, así que pasa por todos). Son los
	// bordes de la bajada: el de 1 no corta nada y el de 2 corta una vez. Cada rango tiene su
	// propia reserva y todas cuelgan del Group hasta Wait, que las libera; después el Group
	// sirve para la ronda siguiente.
	void Test_for_each_several_ranges_reuse_group(Worker_count workers, std::int64_t capacity)
	{
		constexpr std::size_t round_count = 300;
		constexpr std::size_t max_count = 200;
		// Casilla 0: el rango de 1. Casillas 1 y 2: el de 2. Desde la 3: el variable.
		constexpr std::size_t first_variable = 3;

		Loom::Thread_Pool pool(Config(workers, capacity));
		Loom::Thread_Registration registration(pool);

		std::vector<int> slots(first_variable + max_count, 0);
		const auto one = [&slots](std::size_t index) { ++slots[index]; };
		const auto two = [&slots](std::size_t index) { ++slots[1 + index]; };
		const auto variable = [&slots](std::size_t index) { ++slots[first_variable + index]; };
		Tasks_Group group(pool);
		std::size_t failed_rounds = 0;
		for (std::size_t round = 0; round < round_count; ++round)
		{
			const std::size_t count = (round * 37) % (max_count + 1);
			for (int& slot : slots) slot = 0;

			group.Submit_for_each(1, one);
			group.Submit_for_each(2, two);
			group.Submit_for_each(count, variable);
			group.Wait();

			const std::size_t used = first_variable + count;
			if (!All_equal(slots, 0, used, 1) || !All_equal(slots, used, slots.size(), 0))
				++failed_rounds;
		}

		CHECK(failed_rounds == 0);
	}

	// Con 0 workers y dos hilos, cada uno envía sus rangos y los espera. Mientras uno espera,
	// roba trozos del rango del otro, los parte y empuja las mitades a su propio deque: tiene
	// que terminarlas antes de volver de Wait, porque nadie más las espera. Los dos terminan
	// todas sus rondas y cada índice corre una vez.
	//
	// Cada ronda se registra y se da de baja: al destruir la Thread_Registration, el assert de
	// Unregister_current_thread comprueba que el deque ha quedado vacío justo después de Wait
	// (en Debug y con linux-tsan, que no definen NDEBUG). Si el hilo siguiera registrado, lo que
	// dejara en su deque lo acabaría sacando él mismo en la ronda siguiente y no se notaría.
	// Con presupuesto de giro 0, quien espera se duerme en cuanto no encuentra nada, y lo tiene
	// que despertar quien empuja una mitad de su rango.
	void Test_for_each_two_callers_no_workers(std::chrono::microseconds spin_budget)
	{
		constexpr unsigned callers = 2;
		constexpr int round_count = 2000;
		constexpr std::size_t max_count = 64;

		Loom::Thread_Pool pool(Config(0u, default_capacity, spin_budget));

		std::atomic<unsigned> ready{0};
		std::atomic<unsigned> failed_rounds{0};
		std::vector<std::thread> threads;
		for (unsigned caller = 0; caller < callers; ++caller)
		{
			threads.emplace_back([&pool, &ready, &failed_rounds, caller] {
				ready.fetch_add(1);
				while (ready.load() < callers) std::this_thread::yield();

				std::vector<int> slots(max_count, 0);
				const auto body = [&slots](std::size_t index) { ++slots[index]; };
				for (int round = 0; round < round_count; ++round)
				{
					// Tamaños de 1 a 64, distintos en cada hilo para que los rangos no vayan a la par.
					const std::size_t count = 1 + (static_cast<std::size_t>(round) * 37 + caller * 11) % max_count;
					for (int& slot : slots) slot = 0;
					{
						Loom::Thread_Registration registration(pool);
						Tasks_Group group(pool);
						group.Submit_for_each(count, body);
						group.Wait();
					}

					if (!All_equal(slots, 0, count, 1) || !All_equal(slots, count, max_count, 0))
						failed_rounds.fetch_add(1);
				}
			});
		}
		for (std::thread& thread : threads) thread.join();

		CHECK(failed_rounds.load() == 0);
	}

	// W + 1 tareas que se esperan unas a otras: cada una apunta su hilo, avisa de que ha
	// empezado y no acaba hasta que han empezado todas. Solo terminan si los W workers y el
	// hilo que espera ejecutan una cada uno a la vez, así que si Submit_for_each dejara
	// dormidos a workers con trabajo pendiente, la prueba se colgaría y ctest la daría por
	// fallida al pasar su tiempo límite. Antes de cada ronda se deja que los workers se duerman.
	//
	// Con presupuesto de giro 0 también el que espera se duerme en cuanto no tiene nada que
	// hacer: si los workers roban todo antes de su primer intento, se duerme, y la hoja que un
	// worker corta después tiene que despertarlo (o Park_waiter verla antes de dormir).
	void Test_for_each_wakes_sleeping_workers(unsigned workers, std::chrono::microseconds spin_budget)
	{
		constexpr int round_count = 20;

		Loom::Thread_Pool pool(Config(workers, default_capacity, spin_budget));
		Loom::Thread_Registration registration(pool);

		const std::size_t task_count = std::size_t{workers} + 1;
		std::vector<std::thread::id> threads(task_count);
		unsigned rounds_with_shared_thread = 0;
		for (int round = 0; round < round_count; ++round)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));

			std::atomic<std::size_t> started{0};
			const auto body = [&started, &threads, task_count](std::size_t index) {
				threads[index] = std::this_thread::get_id();
				started.fetch_add(1);
				while (started.load() < task_count) std::this_thread::yield();
			};
			Tasks_Group group(pool);
			group.Submit_for_each(task_count, body);
			group.Wait();

			if (std::set<std::thread::id>(threads.begin(), threads.end()).size() != task_count)
				++rounds_with_shared_thread;
		}

		CHECK(rounds_with_shared_thread == 0);
	}

	// ---- Grano automático ----

	// Cuántas tareas envía un rango. Sin grano, una por hoja: min(N, leaves_per_thread ×
	// (workers + 1)), con leaves_per_thread 1, 8 y uno mayor que cualquier N (una hoja por
	// índice). Con grano, N / grain redondeando hacia arriba, sin tope: con grano 1 hay N tareas
	// aunque la regla automática diera una sola hoja. Es la única carga del pool, así que tras
	// Wait Executed_tasks ha subido exactamente en las tareas del rango (S6). Leaf_count, la
	// consulta pública, da las mismas hojas. Cada índice corre una vez.
	//
	// Necesita los contadores para contar tareas; sin ellos solo comprueba los índices.
	void Test_for_each_task_count(Worker_count workers)
	{
		constexpr std::size_t counts[] = {0, 1, 10, 24, 25, 100, 1000};
		constexpr std::size_t max_count = 1000;
		const bool counters = Loom::Thread_Pool::Counters_enabled();

		std::size_t wrong_leaf_count = 0;
		std::size_t wrong_tasks = 0;
		std::size_t wrong_indices = 0;
		for (const unsigned leaves_per_thread : {1u, 8u, static_cast<unsigned>(max_count) + 1})
		{
			Loom::Thread_Pool pool(Config(workers, default_capacity, default_spin, leaves_per_thread));
			Loom::Thread_Registration registration(pool);
			const std::size_t threads = std::size_t{pool.Worker_count()} + 1;

			std::vector<int> slots(max_count, 0);
			const auto body = [&slots](std::size_t index) { ++slots[index]; };
			for (const std::size_t count : counts)
			{
				const std::size_t automatic_leaves = std::min(count, leaves_per_thread * threads);
				if (pool.Leaf_count(count) != automatic_leaves) ++wrong_leaf_count;

				for (const Grain grain : {automatic, Grain{1}, Grain{3}, Grain{7}, Grain{count}, Grain{count + 5}})
				{
					// Con count 0, el grano count sería 0, que no vale.
					if (grain && *grain == 0) continue;
					const std::size_t expected = grain ? Leaves_for_grain(count, *grain) : automatic_leaves;

					for (int& slot : slots) slot = 0;
					const Loom::Pool_counters before = pool.Counters();
					{
						Tasks_Group group(pool);
						Submit_range(group, count, grain, body);
						group.Wait();
					}
					const Loom::Pool_counters delta = pool.Counters() - before;

					if (counters && delta[Loom::Pool_counter::Executed_tasks] != expected) ++wrong_tasks;
					if (!All_equal(slots, 0, count, 1) || !All_equal(slots, count, max_count, 0)) ++wrong_indices;
				}
			}
		}

		CHECK(wrong_leaf_count == 0);
		CHECK(wrong_tasks == 0);
		CHECK(wrong_indices == 0);
	}

	// Sin grano, cada índice una vez con N menor, igual y mayor que el número de hojas, y con
	// resto. Con 0 workers y 8 hojas por hilo hay 8 hojas; con 2 workers, 24.
	void Test_for_each_automatic_every_index_once(unsigned workers)
	{
		Loom::Thread_Pool pool(Config(workers, default_capacity, default_spin, 8));
		Loom::Thread_Registration registration(pool);

		const std::size_t leaves = 8 * (std::size_t{workers} + 1);
		const std::size_t counts[] = {1, 10, leaves - 1, leaves, leaves + 1, 4 * leaves + 3, 1000};
		constexpr std::size_t max_count = 1000;

		std::vector<int> slots(max_count, 0);
		const auto body = [&slots](std::size_t index) { ++slots[index]; };
		std::size_t failed_counts = 0;
		for (const std::size_t count : counts)
		{
			for (int& slot : slots) slot = 0;
			Tasks_Group group(pool);
			group.Submit_for_each(count, body);
			group.Wait();

			if (!All_equal(slots, 0, count, 1) || !All_equal(slots, count, max_count, 0)) ++failed_counts;
		}

		CHECK(failed_counts == 0);
	}

	// Cuántos índices ha ejecutado ya este hilo: la secuencia de un índice dice en qué orden
	// corrió dentro de su hilo.
	thread_local std::size_t sequence = 0;

	// Los índices de una hoja corren seguidos, en orden y en un solo hilo. Cada índice apunta su
	// hilo y su número de secuencia en ese hilo; dentro de cada hoja, cada índice tiene que
	// tener el mismo hilo que el anterior y la secuencia siguiente. Los bordes de las hojas
	// salen de N y del número de hojas: con grano, N / grain hacia arriba; sin él, Leaf_count.
	// Cada casilla la escribe un solo hilo y se lee después de Wait.
	void Test_for_each_leaf_runs_in_order_on_one_thread(Worker_count workers)
	{
		constexpr std::size_t count = 1000;

		Loom::Thread_Pool pool(Config(workers));
		Loom::Thread_Registration registration(pool);

		std::vector<std::thread::id> thread_of(count);
		std::vector<std::size_t> sequence_of(count, 0);
		const auto body = [&thread_of, &sequence_of](std::size_t index) {
			thread_of[index] = std::this_thread::get_id();
			sequence_of[index] = sequence++;
		};
		std::size_t broken = 0;
		std::size_t single_index_leaves = 0;
		for (const Grain grain : {automatic, Grain{7}})
		{
			const std::size_t leaves = grain ? Leaves_for_grain(count, *grain) : pool.Leaf_count(count);
			Tasks_Group group(pool);
			Submit_range(group, count, grain, body);
			group.Wait();

			for (std::size_t leaf = 0; leaf < leaves; ++leaf)
			{
				const std::size_t first = Leaf_begin(count, leaves, leaf);
				const std::size_t end = Leaf_begin(count, leaves, leaf + 1);
				if (end - first < 2) ++single_index_leaves;
				for (std::size_t index = first + 1; index < end; ++index)
					if (thread_of[index] != thread_of[index - 1] || sequence_of[index] != sequence_of[index - 1] + 1)
						++broken;
			}
		}

		// Si todas las hojas fueran de un índice, la prueba no comprobaría nada.
		CHECK(single_index_leaves == 0);
		CHECK(broken == 0);
	}
}

int main()
{
	Test_wait_on_empty_group();
	Test_destructor_waits();
	Test_two_groups_same_thread();
	Test_move_only_callable();
	Test_temporary_is_never_copied();
	Test_named_callable_is_copied();
	Test_full_deque_runs_inline();
	Test_for_each_body_is_not_copied();
	Test_for_each_no_workers();
	Test_for_each_full_deque_runs_inline();

	for (const Worker_count workers : {Worker_count{0u}, Worker_count{1u}, Worker_count{2u}, default_workers})
	{
		Test_every_task_runs_once(workers);
		Test_group_reuse(workers);
		Test_for_each_mixed_with_submit(workers);
		for (const std::int64_t capacity : {default_capacity, tiny_capacity})
		{
			Test_nested_tree(workers, capacity);
			Test_for_each_every_index_once(workers, capacity);
			Test_for_each_several_ranges_reuse_group(workers, capacity);
		}
	}
	for (const std::chrono::microseconds spin_budget : {no_spin, default_spin})
	{
		Test_for_each_two_callers_no_workers(spin_budget);
		for (const unsigned workers : {1u, 2u, 3u})
			Test_for_each_wakes_sleeping_workers(workers, spin_budget);
	}
	for (const Worker_count workers : {Worker_count{0u}, Worker_count{2u}, default_workers})
	{
		Test_for_each_task_count(workers);
		Test_for_each_leaf_runs_in_order_on_one_thread(workers);
	}
	for (const unsigned workers : {0u, 2u})
		Test_for_each_automatic_every_index_once(workers);

	return Loom_test::Result("Test_tasks_group");
}
