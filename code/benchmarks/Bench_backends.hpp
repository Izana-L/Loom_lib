#pragma once

// Backends de Loom_bench: lo único que los escenarios saben de un pool.
//
// Un backend es una clase con:
//
//   Backend(unsigned threads, const Pool_settings& settings);
//   static const char* Name();
//   template <typename Body> void Fork_join(std::size_t count, const Body& body);
//
// Fork_join ejecuta body(0) … body(count − 1) y vuelve cuando han terminado todas. En el banco
// cada body(i) es una «tarea» (la columna ns/tarea divide entre ellas); cuántas tareas del pool
// hacen falta para ejecutarlas lo decide cada backend. Tiene que poder llamarse desde dentro de
// una tarea (escenario «recursivo»).
// threads es el número de hilos que ejecutan tareas, contando el que llama a Fork_join.
// settings son los ajustes del pool pedidos en la línea de órdenes (Bench_harness.hpp); un
// backend que no es Loom puede ignorarlos.
//
// Si además tiene Counters(), que devuelve Loom::Pool_counters, el arnés calcula las
// proporciones de los contadores.
//
// Para medir el ThreadDispatcher, escribe aquí una clase así con su API, añade una línea en
// Main.cpp (Run_backend<Tu_backend>) y nada más: los escenarios son los mismos. Si no admite
// esperar desde dentro de una tarea, sáltale el escenario «recursivo» con --escenario o
// con una comprobación en Run_all_scenarios.

#include "Bench_harness.hpp"

#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>
#include <Loom/Parallel_algorithms.hpp>
#include <cstddef>

namespace Bench
{
	// Referencia: todo en el hilo que llama, sin pool. Da el resultado correcto de cada
	// escenario y el tiempo con el que se calcula la aceleración.
	class Sequential_backend
	{
	public:
		Sequential_backend(unsigned /*threads*/, const Pool_settings& /*settings*/) noexcept {}
		static const char* Name() noexcept { return "secuencial"; }

		template <typename Body>
		void Fork_join(std::size_t count, const Body& body)
		{
			for (std::size_t index = 0; index < count; ++index) body(index);
		}
	};

	// Loom con n hilos: n − 1 workers y el hilo del banco registrado en la única ranura externa.
	// Con n = 1 no hay workers: todas las tareas se ejecutan en Wait (o dentro de Submit).
	class Loom_backend
	{
	public:
		Loom_backend(unsigned threads, const Pool_settings& settings)
			: pool(Config(threads, settings)), registration(pool)
		{
		}
		static const char* Name() noexcept { return "loom"; }

		// Un grupo por llamada, como lo usaría un sistema del motor: enviar y esperar, sin grano.
		// El pool decide cuántas hojas: como mucho leaves_per_thread × hilos tareas (y casillas
		// de 64 bytes) por llamada, cada una con varios índices seguidos si count es mayor.
		template <typename Body>
		void Fork_join(std::size_t count, const Body& body)
		{
			Loom::Tasks_Group group(pool);
			group.Submit_for_each(count, body);
			group.Wait();
		}

		[[nodiscard]] Loom::Pool_counters Counters() const noexcept { return pool.Counters(); }

	protected:
		static Loom::Pool_Config Config(unsigned threads, const Pool_settings& settings)
		{
			Loom::Pool_Config config;
			config.requested_worker_count = threads > 0 ? threads - 1 : 0;
			config.max_external_threads = 1;
			config.min_deque_capacity = settings.deque_capacity;
			config.spin_budget = settings.spin_budget;
			config.leaves_per_thread = settings.leaves_per_thread;
			return config;
		}

		// El orden importa: el registro se destruye antes que el pool (H9).
		Loom::Thread_Pool pool;
		Loom::Thread_Registration registration;
	};

	// Loom con grano 1: una tarea por índice, repartidas por mitades con Parallel_for. Mantiene
	// el coste por tarea del pool en «vacias» y sirve de referencia para ver lo que cuesta
	// agrupar índices en «desiguales» y «grandes». Antes de la etapa 3 se llamaba loom_mitades.
	class Loom_grain1_backend : public Loom_backend
	{
	public:
		using Loom_backend::Loom_backend;
		static const char* Name() noexcept { return "loom_grano1"; }

		template <typename Body>
		void Fork_join(std::size_t count, const Body& body)
		{
			Loom::Parallel_for(pool, 0, count, 1, body);
		}
	};
}
