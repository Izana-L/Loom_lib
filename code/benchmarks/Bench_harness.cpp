#include "Bench_harness.hpp"

#include <Loom/Thread_Pool.hpp>
#include <Loom/Version.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#endif

namespace Bench
{
	namespace
	{
		// Loom admite 64 workers; con el hilo del banco registrado, 65 hilos ejecutan tareas.
		constexpr unsigned max_threads = 65;

		void Print_usage()
		{
			std::printf(
				"Uso: Loom_bench [opciones]\n"
				"  --hilos 1,2,4        hilos que ejecutan tareas (por defecto, de 1 a los hilos de la CPU)\n"
				"  --repeticiones N     ejecuciones que cuentan (por defecto 10)\n"
				"  --calentamiento N    ejecuciones previas que no cuentan (por defecto 2)\n"
				"  --capacidad N        capacidad mínima de cada deque del pool (por defecto 1024)\n"
				"  --giro N             µs que gira un hilo sin trabajo antes de dormir; 0 duerme enseguida\n"
				"                       (por defecto %lld, el del pool)\n"
				"  --hojas N            hojas por hilo cuando no se pasa grano: un rango de n índices se\n"
				"                       parte en min(n, N × hilos) hojas (por defecto %u, el del pool)\n"
				"  --escenario texto    solo los escenarios cuyo nombre contiene el texto\n"
				"  --backend a,b        solo esos backends del pool (por defecto, todos; los nombres\n"
				"                       salen con --lista). La referencia secuencial se mide siempre\n"
				"  --csv ruta           escribe también los resultados en un CSV\n"
				"  --lista              lista los escenarios y los backends, y termina\n"
				"  --ayuda              muestra esta ayuda\n",
				static_cast<long long>(Loom::Pool_Config{}.spin_budget.count()), Loom::Pool_Config{}.leaves_per_thread);
		}

		template <typename Number>
		bool Parse_number(std::string_view text, Number& value)
		{
			const char* const end = text.data() + text.size();
			const auto [stop, error] = std::from_chars(text.data(), end, value);
			return error == std::errc{} && stop == end;
		}

		bool Parse_thread_list(std::string_view text, std::vector<unsigned>& thread_counts)
		{
			thread_counts.clear();
			while (!text.empty())
			{
				const std::size_t comma = text.find(',');
				const std::string_view item = text.substr(0, comma);
				unsigned threads = 0;
				if (!Parse_number(item, threads) || threads == 0 || threads > max_threads) return false;
				thread_counts.push_back(threads);
				if (comma == std::string_view::npos) break;
				text.remove_prefix(comma + 1);
			}
			return !thread_counts.empty();
		}

		// "a,b" -> {"a", "b"}. Sin nombres vacíos.
		bool Parse_name_list(std::string_view text, std::vector<std::string>& names)
		{
			names.clear();
			while (true)
			{
				const std::size_t comma = text.find(',');
				const std::string_view item = text.substr(0, comma);
				if (item.empty()) return false;
				names.emplace_back(item);
				if (comma == std::string_view::npos) return true;
				text.remove_prefix(comma + 1);
			}
		}

		std::string Current_date()
		{
			const std::time_t now = std::time(nullptr);
			std::tm local{};
#if defined(_WIN32)
			localtime_s(&local, &now);
#else
			localtime_r(&now, &local);
#endif
			char buffer[32] = {};
			std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M", &local);
			return buffer;
		}

		std::string Cpu_name()
		{
			char brand[49] = {};
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			int registers[4] = {};
			__cpuid(registers, static_cast<int>(0x80000000u));
			if (static_cast<unsigned>(registers[0]) >= 0x80000004u)
			{
				for (unsigned leaf = 0; leaf < 3; ++leaf)
				{
					__cpuid(registers, static_cast<int>(0x80000002u + leaf));
					std::memcpy(brand + 16 * leaf, registers, 16);
				}
			}
#elif (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
			unsigned registers[4] = {};
			if (__get_cpuid(0x80000000u, &registers[0], &registers[1], &registers[2], &registers[3])
				&& registers[0] >= 0x80000004u)
			{
				for (unsigned leaf = 0; leaf < 3; ++leaf)
				{
					__get_cpuid(0x80000002u + leaf, &registers[0], &registers[1], &registers[2], &registers[3]);
					std::memcpy(brand + 16 * leaf, registers, 16);
				}
			}
#endif
			std::string name(brand);
			const std::size_t first = name.find_first_not_of(' ');
			if (first == std::string::npos) return "desconocida (anótala a mano)";
			return name.substr(first);
		}

		// Núcleos físicos por zócalo. Solo se sabe leerlos en Linux.
		std::string Physical_cores()
		{
#if defined(__linux__)
			std::ifstream cpuinfo("/proc/cpuinfo");
			std::string line;
			while (std::getline(cpuinfo, line))
			{
				if (line.rfind("cpu cores", 0) == 0)
				{
					const std::size_t colon = line.find(':');
					if (colon != std::string::npos) return line.substr(colon + 2) + " por zócalo";
				}
			}
#endif
			return "desconocidos (anótalos a mano)";
		}

		const char* Operating_system()
		{
#if defined(_WIN32)
			return "Windows";
#elif defined(__linux__)
			return "Linux";
#elif defined(__APPLE__)
			return "macOS";
#else
			return "desconocido";
#endif
		}

		double Percent(double part, double whole)
		{
			return whole > 0 ? 100.0 * part / whole : 0.0;
		}
	}

	// ---- Opciones ----

	std::optional<Options> Parse_options(int argc, char** argv, int& exit_code)
	{
		Options options;
		options.pool.spin_budget = Loom::Pool_Config{}.spin_budget;
		options.pool.leaves_per_thread = Loom::Pool_Config{}.leaves_per_thread;
		exit_code = 0;

		const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
		for (unsigned threads = 1; threads <= std::min(hardware, max_threads); ++threads)
			options.thread_counts.push_back(threads);

		for (int index = 1; index < argc; ++index)
		{
			const std::string_view argument = argv[index];
			const bool has_value = index + 1 < argc;
			const std::string_view value = has_value ? std::string_view(argv[index + 1]) : std::string_view();
			bool valid = true;

			if (argument == "--ayuda" || argument == "-h" || argument == "--help")
			{
				Print_usage();
				return std::nullopt;
			}
			else if (argument == "--lista")
			{
				options.list_only = true;
				continue;
			}
			else if (!has_value)
			{
				valid = false;
			}
			else if (argument == "--hilos")
			{
				valid = Parse_thread_list(value, options.thread_counts);
			}
			else if (argument == "--repeticiones")
			{
				valid = Parse_number(value, options.repetitions) && options.repetitions > 0;
			}
			else if (argument == "--calentamiento")
			{
				valid = Parse_number(value, options.warmup);
			}
			else if (argument == "--capacidad")
			{
				valid = Parse_number(value, options.pool.deque_capacity) && options.pool.deque_capacity > 0;
			}
			else if (argument == "--giro")
			{
				std::int64_t microseconds = 0;
				valid = Parse_number(value, microseconds) && microseconds >= 0;
				if (valid) options.pool.spin_budget = std::chrono::microseconds(microseconds);
			}
			else if (argument == "--hojas")
			{
				valid = Parse_number(value, options.pool.leaves_per_thread) && options.pool.leaves_per_thread > 0;
			}
			else if (argument == "--escenario")
			{
				options.filter = value;
			}
			else if (argument == "--backend")
			{
				valid = Parse_name_list(value, options.backends);
			}
			else if (argument == "--csv")
			{
				options.csv_path = value;
			}
			else
			{
				valid = false;
			}

			if (!valid)
			{
				std::fprintf(stderr, "Argumento no válido: %s%s%s\n\n", argv[index], has_value ? " " : "",
							 has_value ? argv[index + 1] : "");
				Print_usage();
				exit_code = 2;
				return std::nullopt;
			}
			++index;  // se ha consumido el valor
		}
		return options;
	}

	// ---- Cronómetro ----

	void Stopwatch::Start() noexcept
	{
		accumulated = Clock::duration::zero();
		started = Clock::now();
		running = true;
	}

	void Stopwatch::Pause() noexcept
	{
		if (!running) return;
		accumulated += Clock::now() - started;
		running = false;
	}

	void Stopwatch::Resume() noexcept
	{
		if (running) return;
		started = Clock::now();
		running = true;
	}

	void Stopwatch::Stop() noexcept { Pause(); }

	double Stopwatch::Elapsed_ms() const noexcept
	{
		return std::chrono::duration<double, std::milli>(accumulated).count();
	}

	// ---- Informe ----

	Report::Report(const Options& _options) : options(_options) {}

	void Report::Print_header() const
	{
		const bool counters = Loom::Thread_Pool::Counters_enabled();
		const std::string build_type = LOOM_BENCH_BUILD_TYPE;

		std::printf("Loom_bench · Loom %s\n", Loom::Version());
		std::printf("Fecha:             %s\n", Current_date().c_str());
		std::printf("CPU:               %s\n", Cpu_name().c_str());
		std::printf("Hilos lógicos:     %u\n", std::thread::hardware_concurrency());
		std::printf("Núcleos físicos:   %s\n", Physical_cores().c_str());
		std::printf("Sistema:           %s\n", Operating_system());
		std::printf("Compilador:        %s\n", LOOM_BENCH_COMPILER);
		std::printf("Configuración:     %s\n", build_type.c_str());
		std::printf("Contadores:        %s\n", counters ? "activos" : "desactivados");
		std::printf("Repeticiones:      %u (+%u de calentamiento)\n", options.repetitions, options.warmup);
		std::printf("Capacidad deque:   %lld\n", static_cast<long long>(options.pool.deque_capacity));
		std::printf("Giro:              %lld µs\n", static_cast<long long>(options.pool.spin_budget.count()));
		std::printf("Hojas por hilo:    %u\n", options.pool.leaves_per_thread);
		std::printf("Hilos medidos:    ");
		for (const unsigned threads : options.thread_counts) std::printf(" %u", threads);
		std::printf("\n");
		std::printf("Backends:         ");
		if (options.backends.empty()) std::printf(" todos");
		for (const std::string& backend : options.backends) std::printf(" %s", backend.c_str());
		std::printf("\n");
		std::printf("Anota también el commit y si el equipo estaba enchufado.\n");

		if (build_type != "Release")
			std::printf("\nAVISO: no es Release. Estos tiempos no sirven como línea base.\n");
		if (counters)
			std::printf("\nAVISO: los contadores están activos y cuestan tiempo. Usa esta ejecución para\n"
						"diagnosticar; la línea base, con una compilación sin contadores.\n");
		std::printf("\n");
		std::fflush(stdout);
	}

	Report::Stats Report::Summarize(const std::vector<double>& values)
	{
		Stats stats;
		if (values.empty()) return stats;
		std::vector<double> sorted = values;
		std::sort(sorted.begin(), sorted.end());
		const std::size_t middle = sorted.size() / 2;
		stats.median = sorted.size() % 2 == 1 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2;
		stats.min = sorted.front();
		stats.max = sorted.back();
		return stats;
	}

	void Report::Print_row(const Row& row, const Stats& stats, std::optional<double> speedup) const
	{
		const double ns_per_task = row.tasks_per_run > 0
			? stats.median * 1e6 / static_cast<double>(row.tasks_per_run) : 0.0;
		const double spread = Percent(stats.max - stats.min, stats.median);

		std::printf("%-14s %-10s %5u %11.3f %9.3f %9.3f %6.1f %10.1f",
					row.scenario.c_str(), row.backend.c_str(), row.threads,
					stats.median, stats.min, stats.max, spread, ns_per_task);
		if (speedup) std::printf(" %7.2f\n", *speedup);
		else std::printf(" %7s\n", "-");

		if (row.counters)
		{
			const Counter_summary& c = *row.counters;
			std::printf("%31s contadores: %.1f%% robadas · %.2f robos perdidos por robo · %.1f%% dentro de Submit\n"
						"%31s             %.1f aparcados y %.1f despertados por ejecución · %.1f Wait girando"
						" · %.1f Wait dormidos\n",
						"", c.stolen_percent, c.lost_races_per_steal, c.inline_percent,
						"", c.worker_sleeps_per_run, c.worker_wakes_per_run, c.waiter_spins_per_run,
						c.waiter_sleeps_per_run);
		}
		std::fflush(stdout);
	}

	void Report::Add(Row row)
	{
		if (!table_header_printed)
		{
			std::printf("%-14s %-10s %5s %11s %9s %9s %6s %10s %7s\n",
						"escenario", "backend", "hilos", "mediana ms", "mín ms", "máx ms", "disp%", "ns/tarea", "acel.");
			table_header_printed = true;
		}

		const Stats stats = Summarize(row.run_ms);
		std::optional<double> speedup;
		if (row.is_reference)
		{
			references[row.scenario] = row;
			speedup = 1.0;
		}
		else if (const auto reference = references.find(row.scenario); reference != references.end())
		{
			if (reference->second.checksum != row.checksum)
				Fail(row.scenario + " con " + row.backend + " y " + std::to_string(row.threads)
					 + " hilos: el resultado no coincide con el secuencial");
			const double reference_median = Summarize(reference->second.run_ms).median;
			if (stats.median > 0) speedup = reference_median / stats.median;
		}

		Print_row(row, stats, speedup);
		rows.push_back(std::move(row));
	}

	void Report::Fail(const std::string& message)
	{
		std::fprintf(stderr, "FALLO: %s\n", message.c_str());
		failures.push_back(message);
	}

	void Report::Print_summary() const
	{
		// Una tabla por backend medido (no la referencia): aceleración frente al secuencial.
		std::vector<std::string> backends;
		std::vector<std::string> scenarios;
		std::vector<unsigned> thread_counts;
		for (const Row& row : rows)
		{
			if (row.is_reference) continue;
			if (std::find(backends.begin(), backends.end(), row.backend) == backends.end()) backends.push_back(row.backend);
			if (std::find(scenarios.begin(), scenarios.end(), row.scenario) == scenarios.end()) scenarios.push_back(row.scenario);
			if (std::find(thread_counts.begin(), thread_counts.end(), row.threads) == thread_counts.end())
				thread_counts.push_back(row.threads);
		}

		for (const std::string& backend : backends)
		{
			std::printf("\nAceleración de %s frente al secuencial (mediana / mediana)\n", backend.c_str());
			std::printf("%-14s", "hilos");
			for (const unsigned threads : thread_counts) std::printf(" %7u", threads);
			std::printf("\n");
			for (const std::string& scenario : scenarios)
			{
				std::printf("%-14s", scenario.c_str());
				const auto reference = references.find(scenario);
				for (const unsigned threads : thread_counts)
				{
					const auto row = std::find_if(rows.begin(), rows.end(), [&](const Row& candidate) {
						return candidate.backend == backend && candidate.scenario == scenario && candidate.threads == threads;
					});
					if (row == rows.end() || reference == references.end())
					{
						std::printf(" %7s", "-");
						continue;
					}
					const double median = Summarize(row->run_ms).median;
					const double reference_median = Summarize(reference->second.run_ms).median;
					std::printf(" %7.2f", median > 0 ? reference_median / median : 0.0);
				}
				std::printf("\n");
			}
		}
	}

	bool Report::Write_csv() const
	{
		std::ofstream file(options.csv_path);
		if (!file) return false;

		file << "fecha,escenario,backend,hilos,tareas_por_ejecucion,repeticiones,mediana_ms,min_ms,max_ms,"
				"ns_por_tarea,aceleracion,robadas_pct,robos_perdidos_por_robo,dentro_de_submit_pct,"
				"workers_aparcados_por_ejecucion,workers_despertados_por_ejecucion,wait_dormidos_por_ejecucion,"
				"wait_girando_por_ejecucion\n";
		const std::string date = Current_date();
		for (const Row& row : rows)
		{
			const Stats stats = Summarize(row.run_ms);
			const double ns_per_task = row.tasks_per_run > 0
				? stats.median * 1e6 / static_cast<double>(row.tasks_per_run) : 0.0;
			std::string speedup;
			if (const auto reference = references.find(row.scenario); reference != references.end() && stats.median > 0)
				speedup = std::to_string(Summarize(reference->second.run_ms).median / stats.median);

			file << date << ',' << row.scenario << ',' << row.backend << ',' << row.threads << ','
				 << row.tasks_per_run << ',' << row.run_ms.size() << ',' << stats.median << ','
				 << stats.min << ',' << stats.max << ',' << ns_per_task << ',' << speedup;
			if (row.counters)
			{
				const Counter_summary& c = *row.counters;
				file << ',' << c.stolen_percent << ',' << c.lost_races_per_steal << ',' << c.inline_percent << ','
					 << c.worker_sleeps_per_run << ',' << c.worker_wakes_per_run << ',' << c.waiter_sleeps_per_run << ','
					 << c.waiter_spins_per_run;
			}
			else
			{
				file << ",,,,,,,";
			}
			file << '\n';
		}
		return static_cast<bool>(file);
	}

	int Report::Finish()
	{
		Print_summary();

		if (!options.csv_path.empty())
		{
			if (Write_csv()) std::printf("\nCSV escrito en %s\n", options.csv_path.c_str());
			else Fail("no se pudo escribir el CSV en " + options.csv_path);
		}

		if (!failures.empty())
		{
			std::fprintf(stderr, "\n%zu fallos: los resultados no son válidos.\n", failures.size());
			return 1;
		}
		return 0;
	}
}
