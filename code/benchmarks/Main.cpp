#include "Bench_backends.hpp"
#include "Bench_harness.hpp"
#include "Bench_scenarios.hpp"

#include <Loom/Thread_Pool.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// Punto de entrada de Loom_bench (paso 10 del plan de la fase 2).
//
// Mide los seis escenarios de Bench_scenarios.hpp: primero con el backend secuencial, que da
// el resultado correcto y el tiempo de referencia; después con Loom, una vez por cada número
// de hilos pedido. Para añadir el ThreadDispatcher, lee Bench_backends.hpp.
//
// Medir siempre en Release:
//   cmake --preset linux-release
//   cmake --build projects/out/build/linux-release --target Loom_bench_run
// Con opciones, ejecutando el binario directamente:
//   projects/out/build/linux-release/Loom_bench --hilos 1,2,4,8 --csv medidas.csv
//
// LOOM_BENCH_COMPILER y LOOM_BENCH_BUILD_TYPE los define CMakeLists.txt.

namespace
{
	template <typename Backend>
	concept Has_counters = requires(const Backend& backend) {
		{ backend.Counters() } -> std::same_as<Loom::Pool_counters>;
	};

	// Proporciones de los contadores durante las repeticiones medidas.
	Bench::Counter_summary Summarize_counters(const Loom::Pool_counters& delta, unsigned repetitions)
	{
		using Loom::Pool_counter;
		const auto value = [&delta](Pool_counter counter) { return static_cast<double>(delta[counter]); };
		const double executed = value(Pool_counter::Executed_tasks);
		const double steals = value(Pool_counter::Steal_successes);
		const double runs = static_cast<double>(repetitions);

		Bench::Counter_summary summary;
		summary.stolen_percent = executed > 0 ? 100.0 * steals / executed : 0.0;
		summary.lost_races_per_steal = steals > 0 ? value(Pool_counter::Steal_lost_races) / steals : 0.0;
		summary.inline_percent = executed > 0 ? 100.0 * value(Pool_counter::Executed_on_full_deque) / executed : 0.0;
		summary.worker_sleeps_per_run = value(Pool_counter::Worker_sleeps) / runs;
		summary.worker_wakes_per_run = value(Pool_counter::Worker_wakes) / runs;
		summary.waiter_sleeps_per_run = value(Pool_counter::Waiter_sleeps) / runs;
		summary.waiter_spins_per_run = value(Pool_counter::Waiter_spins) / runs;
		return summary;
	}

	// Mide un escenario con un backend: calentamiento, repeticiones, suma y contadores.
	template <typename Backend>
	class Measurer
	{
	public:
		Measurer(Backend& _backend, unsigned _threads, bool _is_reference, const Bench::Options& _options,
				 Bench::Report& _report)
			: backend(_backend), threads(_threads), is_reference(_is_reference), options(_options), report(_report)
		{
		}

		template <typename Run>
		void operator()(const char* name, const char* /*description*/, std::size_t tasks_per_run, Run&& run)
		{
			if (!options.filter.empty() && std::string_view(name).find(options.filter) == std::string_view::npos)
				return;

			Bench::Stopwatch watch;
			for (unsigned warmup = 0; warmup < options.warmup; ++warmup)
			{
				watch.Start();
				static_cast<void>(run(watch));
				watch.Stop();
			}

			Bench::Row row;
			row.scenario = name;
			row.backend = Backend::Name();
			row.threads = threads;
			row.tasks_per_run = tasks_per_run;
			row.is_reference = is_reference;

			Loom::Pool_counters before{};
			if constexpr (Has_counters<Backend>) before = backend.Counters();

			for (unsigned repetition = 0; repetition < options.repetitions; ++repetition)
			{
				watch.Start();
				const std::uint64_t checksum = run(watch);
				watch.Stop();
				row.run_ms.push_back(watch.Elapsed_ms());
				if (repetition == 0) row.checksum = checksum;
				else if (checksum != row.checksum)
					report.Fail(row.scenario + " con " + row.backend + ": el resultado cambia entre repeticiones");
			}

			if constexpr (Has_counters<Backend>)
			{
				if (Loom::Thread_Pool::Counters_enabled())
					row.counters = Summarize_counters(backend.Counters() - before, options.repetitions);
			}
			report.Add(std::move(row));
		}

	private:
		Backend& backend;
		const unsigned threads;
		const bool is_reference;
		const Bench::Options& options;
		Bench::Report& report;
	};

	template <typename Backend>
	void Run_backend(unsigned threads, bool is_reference, const Bench::Options& options, Bench::Report& report)
	{
		Backend backend(threads, options.pool);
		Measurer<Backend> measure(backend, threads, is_reference, options, report);
		Bench::Run_all_scenarios(backend, measure);
	}

	// Backends del pool que se pueden pedir con --backend, en el orden en que se miden. La
	// referencia secuencial no está: se mide siempre, porque da el resultado correcto y el
	// tiempo con el que se calcula la aceleración. Al añadir un backend, añádelo aquí y en main.
	std::array<std::string_view, 2> Pool_backends()
	{
		return {Bench::Loom_backend::Name(), Bench::Loom_grain1_backend::Name()};
	}

	bool Is_pool_backend(std::string_view name)
	{
		const auto names = Pool_backends();
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	// Sin --backend se miden todos.
	bool Wants_backend(const Bench::Options& options, std::string_view name)
	{
		return options.backends.empty()
			|| std::find(options.backends.begin(), options.backends.end(), name) != options.backends.end();
	}

	// Para --lista: recorre los escenarios sin ejecutarlos.
	struct Lister
	{
		template <typename Run>
		void operator()(const char* name, const char* description, std::size_t tasks_per_run, Run&&) const
		{
			std::printf("  %-14s %8zu tareas  %s\n", name, tasks_per_run, description);
		}
	};
}

int main(int argc, char** argv)
{
	int exit_code = 0;
	const std::optional<Bench::Options> options = Bench::Parse_options(argc, argv, exit_code);
	if (!options) return exit_code;

	if (options->list_only)
	{
		Bench::Sequential_backend backend(1, options->pool);
		Lister lister;
		std::printf("Escenarios:\n");
		Bench::Run_all_scenarios(backend, lister);
		std::printf("Backends del pool (--backend):\n");
		for (const std::string_view name : Pool_backends())
			std::printf("  %.*s\n", static_cast<int>(name.size()), name.data());
		return 0;
	}

	for (const std::string& name : options->backends)
	{
		if (!Is_pool_backend(name))
		{
			std::fprintf(stderr, "Backend desconocido: %s. Los que hay:", name.c_str());
			for (const std::string_view known : Pool_backends())
				std::fprintf(stderr, " %.*s", static_cast<int>(known.size()), known.data());
			std::fprintf(stderr, "\n");
			return 2;
		}
	}

	Bench::Report report(*options);
	report.Print_header();

	// Con varios backends se alternan para cada número de hilos: así los dos se miden en las
	// mismas condiciones (temperatura, frecuencia) y la comparación entre ellos es justa.
	Run_backend<Bench::Sequential_backend>(1, true, *options, report);
	for (const unsigned threads : options->thread_counts)
	{
		if (Wants_backend(*options, Bench::Loom_backend::Name()))
			Run_backend<Bench::Loom_backend>(threads, false, *options, report);
		if (Wants_backend(*options, Bench::Loom_grain1_backend::Name()))
			Run_backend<Bench::Loom_grain1_backend>(threads, false, *options, report);
	}

	return report.Finish();
}
