#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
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

	Loom::Pool_Config Config(Worker_count workers, std::int64_t capacity = default_capacity)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		return config;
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

	for (const Worker_count workers : {Worker_count{0u}, Worker_count{1u}, Worker_count{2u}, default_workers})
	{
		Test_every_task_runs_once(workers);
		Test_group_reuse(workers);
		for (const std::int64_t capacity : {default_capacity, tiny_capacity})
			Test_nested_tree(workers, capacity);
	}

	return Loom_test::Result("Test_tasks_group");
}
