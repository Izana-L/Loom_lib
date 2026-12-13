#pragma once

// Los seis escenarios de Loom_bench, escritos una sola vez para cualquier backend.
//
// Cada escenario devuelve una suma de comprobación. El arnés la compara con la del backend
// secuencial: si no coincide, el pool ha perdido o repetido trabajo y la medida no vale. La
// suma también impide que el compilador elimine el trabajo.
//
// Los tamaños están elegidos para que una ejecución secuencial dure entre 5 y 50 ms en una CPU
// de escritorio. El trabajo sintético es una función de mezcla de enteros: unos 3,5 ns por
// iteración encadenada y 0,75 ns por elemento independiente en una CPU de 2,3 GHz.
//
// Si tu documento de la fase 0 define los escenarios de otra forma, cambia los tamaños o los
// cuerpos aquí: el arnés y los backends no dependen de ellos.

#include "Bench_harness.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace Bench
{
	// ---- Trabajo sintético ----

	// fmix64 de MurmurHash3: barato, sin memoria y sin que el compilador pueda saltárselo.
	inline std::uint64_t Mix(std::uint64_t value) noexcept
	{
		value ^= value >> 33;
		value *= 0xff51afd7ed558ccdULL;
		value ^= value >> 33;
		value *= 0xc4ceb9fe1a85ec53ULL;
		value ^= value >> 33;
		return value;
	}

	// Trabajo de duración controlada: cada iteración depende de la anterior.
	inline std::uint64_t Chained_work(std::uint64_t seed, std::uint32_t iterations) noexcept
	{
		std::uint64_t value = seed;
		for (std::uint32_t iteration = 0; iteration < iterations; ++iteration) value = Mix(value + iteration);
		return value;
	}

	// Trabajo por elemento: elementos independientes, como un bucle de datos.
	inline std::uint64_t Sum_of_mix(std::size_t begin, std::size_t end) noexcept
	{
		std::uint64_t sum = 0;
		for (std::size_t element = begin; element < end; ++element) sum += Mix(element);
		return sum;
	}

	// Un resultado por tarea, cada uno en su línea de caché: así dos tareas vecinas que corren
	// en hilos distintos no se estorban, y lo que se mide es el pool.
	struct alignas(64) Padded_result
	{
		std::uint64_t value = 0;
	};

	inline std::uint64_t Sum(const std::vector<Padded_result>& results) noexcept
	{
		std::uint64_t sum = 0;
		for (const Padded_result& result : results) sum += result.value;
		return sum;
	}

	// ---- Tamaños ----

	// 1. vacias
	inline constexpr std::size_t empty_batch = 1000;
	inline constexpr std::size_t empty_batches = 100;

	// 2. trozos_* y 5. recursivo: la misma suma sobre los mismos elementos.
	inline constexpr std::size_t element_count = std::size_t{1} << 24;

	// 3. grandes
	inline constexpr std::size_t big_task_count = 64;
	inline constexpr std::uint32_t big_task_iterations = 30000;   // unos 100 µs

	// 4. desiguales
	inline constexpr std::size_t uneven_task_count = 512;
	inline constexpr std::uint32_t light_iterations = 1500;       // unos 5 µs
	inline constexpr std::uint32_t heavy_iterations = 60000;      // unos 200 µs, 1 de cada 16

	// 5. recursivo
	inline constexpr std::size_t recursive_cutoff = std::size_t{1} << 14;  // 1024 hojas
	inline constexpr std::size_t recursive_tasks = 2 * (element_count / recursive_cutoff - 1);

	// 6. frames
	inline constexpr std::size_t frame_count = 30;
	inline constexpr std::size_t systems_per_frame = 4;
	inline constexpr std::size_t chunks_per_system = 32;
	inline constexpr std::uint32_t frame_chunk_iterations = 3000;  // unos 10 µs
	inline constexpr std::chrono::milliseconds pause_between_frames{1};

	// ---- 1. Tareas vacías ----

	// Rondas de 1000 tareas que solo escriben un número. Casi todo el tiempo es del pool:
	// enviar, robar, ejecutar, bajar el contador y esperar. Da el coste por tarea.
	template <typename Backend>
	std::uint64_t Empty_tasks(Backend& backend, Stopwatch&)
	{
		std::vector<Padded_result> results(empty_batch);
		std::uint64_t checksum = 0;
		for (std::size_t batch = 0; batch < empty_batches; ++batch)
		{
			backend.Fork_join(empty_batch, [&results, batch](std::size_t index) { results[index].value = batch + index; });
			checksum += Sum(results);
		}
		return checksum;
	}

	// ---- 2. Recorrer un array por trozos ----

	// Los mismos 16 M elementos partidos en trozos de distinto tamaño. Con trozos pequeños
	// domina el coste por tarea; con trozos grandes, el reparto. Es el ajuste de la decisión 1.
	template <std::size_t chunk, typename Backend>
	std::uint64_t Chunked_sum(Backend& backend, Stopwatch&)
	{
		static_assert(element_count % chunk == 0, "El tamaño de trozo tiene que dividir el número de elementos");
		constexpr std::size_t chunk_count = element_count / chunk;
		std::vector<Padded_result> partial(chunk_count);
		backend.Fork_join(chunk_count, [&partial](std::size_t index) {
			const std::size_t begin = index * chunk;
			partial[index].value = Sum_of_mix(begin, begin + chunk);
		});
		return Sum(partial);
	}

	// ---- 3. Tareas grandes e iguales ----

	// 64 tareas de unos 100 µs. El trabajo domina: el pool debería escalar casi lineal hasta
	// los núcleos físicos.
	template <typename Backend>
	std::uint64_t Big_tasks(Backend& backend, Stopwatch&)
	{
		std::vector<Padded_result> results(big_task_count);
		backend.Fork_join(big_task_count, [&results](std::size_t index) {
			results[index].value = Chained_work(index, big_task_iterations);
		});
		return Sum(results);
	}

	// ---- 4. Tareas desiguales ----

	// Qué tareas son pesadas: siempre las mismas, elegidas con una semilla fija.
	inline const std::vector<std::uint32_t>& Uneven_costs()
	{
		static const std::vector<std::uint32_t> costs = [] {
			std::vector<std::uint32_t> table(uneven_task_count);
			std::uint32_t state = 20261212;
			for (std::uint32_t& cost : table)
			{
				state ^= state << 13;
				state ^= state >> 17;
				state ^= state << 5;
				cost = state % 16 == 0 ? heavy_iterations : light_iterations;
			}
			return table;
		}();
		return costs;
	}

	// 512 tareas, casi todas de unos 5 µs y una de cada 16 de unos 200 µs, repartidas al azar.
	// Mide si el robo equilibra la carga cuando unas pocas tareas largas caen en el mismo hilo.
	template <typename Backend>
	std::uint64_t Uneven_tasks(Backend& backend, Stopwatch&)
	{
		const std::vector<std::uint32_t>& costs = Uneven_costs();
		std::vector<Padded_result> results(uneven_task_count);
		backend.Fork_join(uneven_task_count, [&results, &costs](std::size_t index) {
			results[index].value = Chained_work(index, costs[index]);
		});
		return Sum(results);
	}

	// ---- 5. Recursivo ----

	// Divide el rango en dos, lanza las dos mitades y las espera, hasta trozos de 16 K
	// elementos. Prueba los grupos anidados y la ayuda en Wait.
	template <typename Backend>
	std::uint64_t Recursive_sum(Backend& backend, std::size_t begin, std::size_t end)
	{
		if (end - begin <= recursive_cutoff) return Sum_of_mix(begin, end);
		const std::size_t middle = begin + (end - begin) / 2;
		std::uint64_t halves[2] = {};
		backend.Fork_join(2, [&backend, &halves, begin, middle, end](std::size_t side) {
			halves[side] = side == 0 ? Recursive_sum(backend, begin, middle) : Recursive_sum(backend, middle, end);
		});
		return halves[0] + halves[1];
	}

	template <typename Backend>
	std::uint64_t Recursive(Backend& backend, Stopwatch&)
	{
		return Recursive_sum(backend, 0, element_count);
	}

	// ---- 6. Frames ----

	// 30 frames con 4 sistemas cada uno; cada sistema lanza 32 trozos de unos 10 µs y los
	// espera antes de pasar al siguiente. Entre frames hay una pausa de 1 ms que no se cuenta:
	// da tiempo a que los workers aparquen, así que cada frame empieza despertándolos. Es el
	// patrón del motor: ráfagas cortas separadas por huecos.
	template <typename Backend>
	std::uint64_t Frames(Backend& backend, Stopwatch& watch)
	{
		std::vector<Padded_result> results(chunks_per_system);
		std::uint64_t checksum = 0;
		for (std::size_t frame = 0; frame < frame_count; ++frame)
		{
			watch.Pause();
			std::this_thread::sleep_for(pause_between_frames);
			watch.Resume();

			for (std::size_t system = 0; system < systems_per_frame; ++system)
			{
				const std::size_t seed = (frame * systems_per_frame + system) * chunks_per_system;
				backend.Fork_join(chunks_per_system, [&results, seed](std::size_t index) {
					results[index].value = Chained_work(seed + index, frame_chunk_iterations);
				});
				checksum += Sum(results);
			}
		}
		return checksum;
	}

	// ---- La lista ----

	// Llama a measure(nombre, descripción, tareas por ejecución, ejecutar) para cada escenario.
	// ejecutar(Stopwatch&) hace una ejecución completa y devuelve su suma de comprobación.
	template <typename Backend, typename Measure>
	void Run_all_scenarios(Backend& backend, Measure& measure)
	{
		measure("vacias", "100 rondas de 1000 tareas que casi no hacen nada: coste por tarea del pool",
				empty_batch * empty_batches,
				[&backend](Stopwatch& watch) { return Empty_tasks(backend, watch); });

		measure("trozos_128", "16 M elementos en trozos de 128 (131072 tareas de ~0,1 µs)",
				element_count / 128,
				[&backend](Stopwatch& watch) { return Chunked_sum<128>(backend, watch); });
		measure("trozos_1024", "16 M elementos en trozos de 1024 (16384 tareas de ~0,8 µs)",
				element_count / 1024,
				[&backend](Stopwatch& watch) { return Chunked_sum<1024>(backend, watch); });
		measure("trozos_8192", "16 M elementos en trozos de 8192 (2048 tareas de ~6 µs)",
				element_count / 8192,
				[&backend](Stopwatch& watch) { return Chunked_sum<8192>(backend, watch); });

		measure("grandes", "64 tareas iguales de ~100 µs: el trabajo domina",
				big_task_count,
				[&backend](Stopwatch& watch) { return Big_tasks(backend, watch); });

		measure("desiguales", "512 tareas de ~5 µs, 1 de cada 16 de ~200 µs: reparto de carga",
				uneven_task_count,
				[&backend](Stopwatch& watch) { return Uneven_tasks(backend, watch); });

		measure("recursivo", "árbol de grupos anidados sobre 16 M elementos, hojas de 16 K",
				recursive_tasks,
				[&backend](Stopwatch& watch) { return Recursive(backend, watch); });

		measure("frames", "30 frames x 4 sistemas x 32 trozos de ~10 µs, 1 ms de pausa sin contar",
				frame_count * systems_per_frame * chunks_per_system,
				[&backend](Stopwatch& watch) { return Frames(backend, watch); });
	}
}
