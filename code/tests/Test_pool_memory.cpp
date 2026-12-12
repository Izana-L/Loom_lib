#include "Check.hpp"
#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

// Capacidad y memoria: C1 (deque de capacidad fija) y C4 (memoria de las tareas).
//
// Este ejecutable sustituye el operator new global para contar cuántas reservas y
// liberaciones hace cada hilo. Los contadores son thread_local: solo se mira lo que hace el
// dueño del grupo, que es quien reserva y libera la memoria de sus tareas, y no lo que hagan
// los workers o el arnés en otros hilos.

namespace
{
	thread_local std::size_t allocations = 0;
	thread_local std::size_t deallocations = 0;

	void* Allocate(std::size_t size)
	{
		++allocations;
		if (void* memory = std::malloc(size == 0 ? 1 : size)) return memory;
		throw std::bad_alloc();
	}

	void* Allocate_aligned(std::size_t size, std::align_val_t alignment)
	{
		++allocations;
		const std::size_t align = static_cast<std::size_t>(alignment);
		const std::size_t rounded = (std::max<std::size_t>(size, 1) + align - 1) / align * align;
#if defined(_WIN32)
		if (void* memory = _aligned_malloc(rounded, align)) return memory;
#else
		if (void* memory = std::aligned_alloc(align, rounded)) return memory;
#endif
		throw std::bad_alloc();
	}

	void Deallocate(void* memory) noexcept
	{
		if (memory == nullptr) return;
		++deallocations;
		std::free(memory);
	}

	void Deallocate_aligned(void* memory) noexcept
	{
		if (memory == nullptr) return;
		++deallocations;
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}
}

// Las versiones de array y nothrow de la biblioteca estándar llaman a estas.
void* operator new(std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) { return Allocate_aligned(size, alignment); }
void operator delete(void* memory) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::size_t) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { Deallocate_aligned(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { Deallocate_aligned(memory); }

namespace
{
	using Loom::Tasks_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;

	Loom::Pool_Config Config(unsigned workers, std::int64_t capacity = 1024)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.min_deque_capacity = capacity;
		return config;
	}

	// Reservas y liberaciones hechas por este hilo desde que se creó.
	class Allocation_meter
	{
	public:
		std::size_t Allocations() const noexcept { return allocations - allocations_at_start; }
		std::size_t Deallocations() const noexcept { return deallocations - deallocations_at_start; }

	private:
		std::size_t allocations_at_start = allocations;
		std::size_t deallocations_at_start = deallocations;
	};

	// ---- C4: memoria de las tareas ----

	constexpr std::size_t inline_tasks = 4;
	constexpr std::size_t tasks_per_block = 64;

	// Las 4 primeras tareas van dentro del grupo; las demás, en bloques de 64 que se reservan
	// la primera vez que hacen falta. No se reserva por tarea: dentro de un bloque ya reservado,
	// enviar no reserva nada. Las reservas totales están acotadas por bloque, no por tarea.
	void Test_task_memory_is_per_block(unsigned workers)
	{
		constexpr std::size_t block_count = 5;
		constexpr std::size_t task_count = inline_tasks + block_count * tasks_per_block;
		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		int ran = 0;
		std::vector<int> slots(task_count, 0);
		const Allocation_meter group_life;
		{
			Tasks_Group group(pool);
			CHECK(group_life.Allocations() == 0);

			std::size_t allocations_inside_blocks = 0;
			for (std::size_t task = 0; task < task_count; ++task)
			{
				const Allocation_meter submit;
				group.Submit([&slots, task] { ++slots[task]; });
				const bool starts_block = task >= inline_tasks && (task - inline_tasks) % tasks_per_block == 0;
				if (!starts_block) allocations_inside_blocks += submit.Allocations();
			}
			// Las 4 primeras y todas las que caen en un bloque ya reservado: ninguna reserva.
			CHECK(allocations_inside_blocks == 0);
			// Como mucho, el bloque y el crecimiento de su índice.
			CHECK(group_life.Allocations() <= 2 * block_count);

			const Allocation_meter wait;
			group.Wait();
			CHECK(wait.Allocations() == 0);
			CHECK(wait.Deallocations() == 0);
			for (const int slot : slots) ran += slot;
		}
		CHECK(ran == static_cast<int>(task_count));
		// Al destruir el grupo se libera todo lo que reservó, y nada antes.
		CHECK(group_life.Deallocations() == group_life.Allocations());
	}

	// G5 y C4: tras Wait, el grupo conserva sus bloques y los reutiliza. Reenviar el mismo
	// número de tareas, o menos, no reserva nada.
	void Test_group_reuses_its_blocks(unsigned workers)
	{
		constexpr std::size_t rounds = 50;
		constexpr std::size_t max_tasks = inline_tasks + 3 * tasks_per_block;
		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		std::vector<int> slots(max_tasks, 0);
		Tasks_Group group(pool);
		for (std::size_t task = 0; task < max_tasks; ++task)
			group.Submit([&slots, task] { ++slots[task]; });
		group.Wait();

		const Allocation_meter reuse;
		for (std::size_t round = 0; round < rounds; ++round)
		{
			const std::size_t task_count = max_tasks - (round * 7) % max_tasks;
			for (std::size_t task = 0; task < task_count; ++task)
				group.Submit([&slots, task] { ++slots[task]; });
			group.Wait();
		}
		CHECK(reuse.Allocations() == 0);
		CHECK(reuse.Deallocations() == 0);
	}

	// Un grupo que nunca pasa de 4 tareas no reserva nada en toda su vida.
	void Test_small_group_never_allocates(unsigned workers)
	{
		Thread_Pool pool(Config(workers));
		Thread_Registration registration(pool);

		std::atomic<int> ran{0};
		const Allocation_meter meter;
		{
			Tasks_Group group(pool);
			for (int round = 0; round < 100; ++round)
			{
				for (std::size_t task = 0; task < inline_tasks; ++task)
					group.Submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
				group.Wait();
			}
		}
		CHECK(meter.Allocations() == 0);
		CHECK(meter.Deallocations() == 0);
		CHECK(ran.load() == 100 * static_cast<int>(inline_tasks));
	}

	// ---- C1: deque de capacidad fija ----

	// Con 0 workers solo el dueño saca tareas de su deque, así que sabemos qué tareas se
	// ejecutan dentro de Submit. El deque tiene al menos la capacidad pedida, y como mínimo 2:
	// hasta ahí nada se ejecuta dentro. Y como no crece, enviar sin parar acaba ejecutando
	// dentro de Submit (C2). El tope es holgado a propósito: la capacidad exacta no está
	// especificada (C3), solo que no crece.
	void Test_deque_has_fixed_capacity()
	{
		for (const std::int64_t requested : {std::int64_t{0}, std::int64_t{1}, std::int64_t{2}, std::int64_t{100}, std::int64_t{1024}})
		{
			const std::size_t minimum = static_cast<std::size_t>(std::max<std::int64_t>(requested, 2));
			const std::size_t limit = 16 * minimum + 64;
			Thread_Pool pool(Config(0, requested));
			Thread_Registration registration(pool);

			bool inside_submit = false;
			std::size_t ran_inside = 0;
			std::size_t first_inline = limit;
			std::size_t submitted = 0;
			Tasks_Group group(pool);
			for (std::size_t task = 0; task < limit && first_inline == limit; ++task)
			{
				inside_submit = true;
				group.Submit([&inside_submit, &ran_inside] {
					if (inside_submit) ++ran_inside;
				});
				inside_submit = false;
				++submitted;
				if (ran_inside > 0) first_inline = task;
			}
			group.Wait();

			CHECK(first_inline >= minimum);
			CHECK(first_inline < limit);
			CHECK(submitted <= limit);
		}
	}
}

int main()
{
	for (const unsigned workers : {0u, 1u, 3u})
	{
		Test_task_memory_is_per_block(workers);
		Test_group_reuses_its_blocks(workers);
		Test_small_group_never_allocates(workers);
	}
	Test_deque_has_fixed_capacity();

	return Loom_test::Result("Test_pool_memory");
}
