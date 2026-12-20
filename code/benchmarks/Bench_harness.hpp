#pragma once

// Arnés de medida de Loom_bench: opciones de la línea de órdenes, cronómetro, estadísticas,
// tabla en pantalla, resumen final y CSV.
//
// No sabe nada de pools ni de escenarios: recibe filas ya medidas (Row) y las presenta.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Bench
{
	// ---- Opciones ----

	// Ajustes del pool que se eligen en la línea de órdenes. El arnés solo los lee y los
	// muestra; cada backend los pasa a su Pool_Config.
	struct Pool_settings
	{
		std::int64_t deque_capacity = 1024;       // Pool_Config::min_deque_capacity
		std::chrono::microseconds spin_budget{};  // Pool_Config::spin_budget; sin --giro, el del pool
		unsigned leaves_per_thread = 0;           // Pool_Config::leaves_per_thread; sin --hojas, el del pool
	};

	struct Options
	{
		std::vector<unsigned> thread_counts;  // hilos que ejecutan tareas, en el orden pedido
		unsigned repetitions = 10;            // ejecuciones que cuentan
		unsigned warmup = 2;                  // ejecuciones previas que no cuentan
		Pool_settings pool;                   // se pasan a cada backend
		std::string filter;                   // solo los escenarios cuyo nombre contiene esto
		std::vector<std::string> backends;    // solo estos backends del pool; vacío: todos
		std::string csv_path;                 // si no está vacío, escribe ahí el CSV
		bool list_only = false;               // solo lista los escenarios
	};

	// Lee argc/argv. Devuelve nullopt si hay que terminar ya: se pidió la ayuda o un argumento
	// no es válido. En los dos casos ya ha escrito lo necesario; exit_code dice con qué salir.
	std::optional<Options> Parse_options(int argc, char** argv, int& exit_code);

	// ---- Cronómetro ----

	// Mide el tiempo de una ejecución. Un escenario puede pausarlo para no contar lo que no
	// forma parte del trabajo, como la espera entre frames.
	class Stopwatch
	{
	public:
		void Start() noexcept;
		void Pause() noexcept;
		void Resume() noexcept;
		void Stop() noexcept;
		[[nodiscard]] double Elapsed_ms() const noexcept;

	private:
		using Clock = std::chrono::steady_clock;
		Clock::time_point started{};
		Clock::duration accumulated{};
		bool running = false;
	};

	// ---- Filas ----

	// Lo que dicen los contadores del pool, ya dividido por tareas o por ejecución.
	struct Counter_summary
	{
		double stolen_percent = 0;          // tareas que ejecutó un hilo distinto del que las envió
		double lost_races_per_steal = 0;    // robos perdidos por cada robo conseguido
		double inline_percent = 0;          // tareas ejecutadas dentro de Submit (deque lleno)
		double worker_sleeps_per_run = 0;   // veces que un worker aparcó, por ejecución
		double worker_wakes_per_run = 0;    // veces que se despertó a un worker, por ejecución
		double waiter_sleeps_per_run = 0;   // veces que Wait se durmió, por ejecución
		double waiter_spins_per_run = 0;    // veces que Wait se quedó sin nada que ejecutar, por ejecución
	};

	struct Row
	{
		std::string scenario;
		std::string backend;
		unsigned threads = 1;
		std::size_t tasks_per_run = 0;
		bool is_reference = false;          // la ejecución secuencial: da la suma y el tiempo de referencia
		std::vector<double> run_ms;         // una entrada por repetición
		std::uint64_t checksum = 0;
		std::optional<Counter_summary> counters;
	};

	// ---- Informe ----

	class Report
	{
	public:
		explicit Report(const Options& options);

		// Cabecera con fecha, máquina, compilador y configuración: sin ella una medida no sirve
		// para comparar.
		void Print_header() const;

		// Comprueba la suma contra la referencia, imprime la fila y la guarda.
		void Add(Row row);

		// Anota un fallo: la prueba terminará con código distinto de cero.
		void Fail(const std::string& message);

		// Imprime el resumen, escribe el CSV y devuelve el código de salida.
		[[nodiscard]] int Finish();

	private:
		struct Stats
		{
			double median = 0;
			double min = 0;
			double max = 0;
		};
		static Stats Summarize(const std::vector<double>& values);
		void Print_row(const Row& row, const Stats& stats, std::optional<double> speedup) const;
		void Print_summary() const;
		bool Write_csv() const;

		const Options& options;
		std::vector<Row> rows;
		std::map<std::string, Row> references;  // fila secuencial de cada escenario
		std::vector<std::string> failures;
		bool table_header_printed = false;
	};
}
