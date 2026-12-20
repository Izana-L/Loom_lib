#include "Check.hpp"
#include <Loom/Task_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

// Bloqueo y progreso (B1, B2, B3), el giro de Wait antes de dormir y la interfaz de bajo nivel
// (L1, L2, L3).
//
// Aquí un despertar perdido no se ve como falta de paralelismo sino como un cuelgue: en estas
// pruebas nadie ayuda mientras espera, así que si el pool no despierta a quien toca, la prueba
// no termina y ctest la da por fallida al pasar su tiempo límite.

namespace
{
	using namespace std::chrono_literals;
	using Loom::Group_State;
	using Loom::Pool_Event;
	using Loom::Task;
	using Loom::Task_Group;
	using Loom::Thread_Pool;
	using Loom::Thread_Registration;

	Loom::Pool_Config Config(unsigned workers, unsigned external_threads = 2, std::int64_t capacity = 1024)
	{
		Loom::Pool_Config config;
		config.requested_worker_count = workers;
		config.max_external_threads = external_threads;
		config.min_deque_capacity = capacity;
		return config;
	}

	// Espera sin ayudar: no llama a nada del pool, solo mira el atómico.
	template <typename Condition>
	void Spin_until(Condition condition)
	{
		while (!condition()) std::this_thread::yield();
	}

	// Como Spin_until, pero se rinde tras un tiempo. Devuelve si la condición se cumplió.
	template <typename Condition>
	bool Spin_until_or_timeout(Condition condition, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline) return false;
			std::this_thread::yield();
		}
		return true;
	}

	// ---- B1: una tarea bloqueada solo ocupa su hilo ----

	// Con 3 workers, una tarea duerme en una variable de condición y otra espera un mutex que
	// tiene el hilo principal. Mientras tanto, el resto de tareas terminan en el worker libre.
	// El hilo principal no ayuda: espera mirando un contador.
	void Test_blocked_tasks_do_not_stop_others()
	{
		constexpr int other_tasks = 200;
		Thread_Pool pool(Config(3));
		Thread_Registration registration(pool);

		std::mutex held_mutex;
		std::mutex condition_mutex;
		std::condition_variable condition;
		bool release_sleeper = false;
		std::atomic<int> blockers_started{0};
		std::atomic<int> blockers_finished{0};
		std::atomic<int> others_done{0};

		Task_Group group(pool);
		held_mutex.lock();
		group.Submit([&] {
			blockers_started.fetch_add(1);
			std::unique_lock<std::mutex> lock(condition_mutex);
			condition.wait(lock, [&release_sleeper] { return release_sleeper; });
			blockers_finished.fetch_add(1);
		});
		group.Submit([&] {
			blockers_started.fetch_add(1);
			const std::lock_guard<std::mutex> lock(held_mutex);
			blockers_finished.fetch_add(1);
		});
		// Las dos bloqueadas ocupan dos workers antes de enviar el resto.
		Spin_until([&] { return blockers_started.load() == 2; });

		for (int task = 0; task < other_tasks; ++task)
			group.Submit([&others_done] { others_done.fetch_add(1); });
		Spin_until([&] { return others_done.load() == other_tasks; });
		CHECK(blockers_finished.load() == 0);

		held_mutex.unlock();
		{
			const std::lock_guard<std::mutex> lock(condition_mutex);
			release_sleeper = true;
		}
		condition.notify_one();
		group.Wait();

		CHECK(blockers_finished.load() == 2);
		CHECK(others_done.load() == other_tasks);
	}

	// Una tarea envía una hija a su propio grupo y, sin ayudar, espera a que la hija termine.
	// Hay otro worker libre, así que la hija se ejecuta allí.
	void Test_task_waiting_for_queued_task_with_free_worker()
	{
		constexpr int rounds = 50;
		Thread_Pool pool(Config(2));
		Thread_Registration registration(pool);

		int completed = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::atomic<bool> parent_done{false};
			Task_Group group(pool);
			group.Submit([&parent_done] {
				std::atomic<bool> child_done{false};
				Task_Group child(*Thread_Pool::Current());
				child.Submit([&child_done] { child_done.store(true); });
				Spin_until([&child_done] { return child_done.load(); });
				child.Wait();
				parent_done.store(true);
			});
			Spin_until([&parent_done] { return parent_done.load(); });
			group.Wait();
			++completed;
		}
		CHECK(completed == rounds);
	}

	// ---- B2: el pool no pierde despertares ----

	// Con 1 worker, enviar una tarea y esperar sin ayudar. La pausa antes de cada envío da al
	// worker tiempo para aparcar, así que en casi todas las rondas hay que despertarlo. Si el
	// despertar se pierde, la prueba se cuelga en Spin_until.
	void Test_single_worker_always_wakes()
	{
		constexpr int rounds = 200;
		Thread_Pool pool(Config(1));
		Thread_Registration registration(pool);
		const Loom::Pool_Counters before = pool.Counters();

		int ran = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::this_thread::sleep_for(round % 2 == 0 ? 2ms : 0ms);
			std::atomic<bool> done{false};
			Task_Group group(pool);
			group.Submit([&done, &ran] {
				++ran;
				done.store(true);
			});
			Spin_until([&done] { return done.load(); });
			group.Wait();
		}
		CHECK(ran == rounds);

		// No es una garantía (cuánto gira un worker no está especificado), pero si el worker no
		// ha aparcado nunca, la prueba no ha probado lo que quería.
		const Loom::Pool_Counters delta = pool.Counters() - before;
		if (Thread_Pool::Counters_enabled() && delta[Pool_Event::Worker_sleeps] == 0)
			std::printf("Aviso: el worker no ha llegado a aparcar; la prueba de despertares no ha ejercitado nada\n");
	}

	// Ráfagas de varias tareas lentas con varios workers aparcados: la cadena de despertares
	// (cada worker que encuentra trabajo despierta a otro) llega a ejecutarlas todas sin que el
	// hilo que envía ayude.
	void Test_bursts_wake_enough_workers()
	{
		constexpr int rounds = 30;
		constexpr int burst = 12;
		Thread_Pool pool(Config(4));
		Thread_Registration registration(pool);

		std::atomic<int> done{0};
		for (int round = 0; round < rounds; ++round)
		{
			std::this_thread::sleep_for(2ms);
			done.store(0);
			Task_Group group(pool);
			for (int task = 0; task < burst; ++task)
			{
				group.Submit([&done] {
					std::this_thread::sleep_for(100us);
					done.fetch_add(1);
				});
			}
			Spin_until([&done] { return done.load() == burst; });
			group.Wait();
		}
		CHECK(done.load() == burst);
	}

	// ---- B3: Wait duerme y lo despierta quien termina la última tarea ----

	// Con 1 worker, el dueño envía una tarea larga, espera (sin ayudar) a que el worker la coja
	// y llama a Wait. Wait no tiene nada que ejecutar: gira y duerme. La tarea larga no termina
	// hasta que ve en los contadores que el dueño se ha dormido. Mientras el dueño duerme, otro
	// hilo registrado envía trabajo a su propio grupo: el dueño no debe ejecutar nada de eso.
	// Al terminar la tarea larga, el worker despierta al dueño; si no lo hiciera, la prueba se
	// colgaría en Wait.
	//
	// Sin contadores (Release sin LOOM_FORCE_POOL_COUNTERS) no se puede saber cuándo duerme el
	// dueño: la tarea larga dura un tiempo fijo y solo se comprueba que Wait vuelve.
	struct Sleep_test_state
	{
		Thread_Pool* pool = nullptr;
		bool can_see_sleep = false;
		std::uint64_t sleeps_before = 0;
		std::thread::id owner_thread;
		std::atomic<bool> long_started{false};
		std::atomic<bool> owner_asleep{false};
		std::atomic<bool> others_submitted{false};
		std::atomic<bool> long_finished{false};
		std::atomic<int> others_on_owner{0};
		std::atomic<int> others_done{0};
		// Lo escribe la tarea larga y el dueño lo lee tras Wait (G2).
		bool saw_owner_asleep = false;
	};

	void Run_long_task(Sleep_test_state& state)
	{
		state.long_started.store(true);
		if (state.can_see_sleep)
		{
			state.saw_owner_asleep = Spin_until_or_timeout(
				[&state] { return state.pool->Counters()[Pool_Event::Waiter_sleeps] > state.sleeps_before; },
				5000ms);
		}
		else
		{
			std::this_thread::sleep_for(50ms);
		}
		state.owner_asleep.store(true);
		Spin_until([&state] { return state.others_submitted.load(); });
		// Margen para que, si el dueño ayudara mientras duerme, llegara a coger algo.
		std::this_thread::sleep_for(20ms);
		state.long_finished.store(true);
	}

	void Run_other_thread(Sleep_test_state& state, int other_tasks)
	{
		Thread_Registration registration(*state.pool);
		Spin_until([&state] { return state.owner_asleep.load(); });
		Task_Group other_group(*state.pool);
		if (state.can_see_sleep)
		{
			for (int task = 0; task < other_tasks; ++task)
			{
				other_group.Submit([&state] {
					if (std::this_thread::get_id() == state.owner_thread) state.others_on_owner.fetch_add(1);
					state.others_done.fetch_add(1);
				});
			}
		}
		state.others_submitted.store(true);
		// No ayuda hasta que el dueño ya no está en Wait por culpa de la tarea larga.
		Spin_until([&state] { return state.long_finished.load(); });
		other_group.Wait();
	}

	void Test_wait_sleeps_and_is_woken_by_last_task()
	{
		constexpr int other_tasks = 64;
		Thread_Pool pool(Config(1));
		Thread_Registration registration(pool);

		Sleep_test_state state;
		state.pool = &pool;
		state.can_see_sleep = Thread_Pool::Counters_enabled();
		state.sleeps_before = pool.Counters()[Pool_Event::Waiter_sleeps];
		state.owner_thread = std::this_thread::get_id();

		std::thread other(Run_other_thread, std::ref(state), other_tasks);
		{
			Task_Group group(pool);
			group.Submit([&state] { Run_long_task(state); });
			Spin_until([&state] { return state.long_started.load(); });
			group.Wait();
		}
		other.join();

		if (state.can_see_sleep)
		{
			CHECK(state.saw_owner_asleep);
			CHECK(state.others_on_owner.load() == 0);
			CHECK(state.others_done.load() == other_tasks);
		}
		else
		{
			std::printf("Aviso: contadores desactivados; B3 solo comprueba que Wait vuelve\n");
		}
		CHECK(state.long_finished.load());
	}

	// ---- Wait gira antes de dormir (Pool_Config::spin_budget) ----

	// Con 1 worker y el presupuesto de giro dado, el dueño envía una tarea, espera (sin ayudar)
	// a que el worker la coja y llama a Wait: Wait no tiene nada que ejecutar. La tarea no
	// termina hasta que sube event_to_see (o pasan 5 s) y, después, espera hold más.
	// Devuelve cuánto han subido los contadores; saw dice si event_to_see llegó a subir.
	Loom::Pool_Counters Wait_for_running_task(std::chrono::microseconds spin_budget, Pool_Event event_to_see,
											  std::chrono::milliseconds hold, bool& saw)
	{
		Loom::Pool_Config config = Config(1);
		config.spin_budget = spin_budget;
		Thread_Pool pool(config);
		Thread_Registration registration(pool);
		const Loom::Pool_Counters before = pool.Counters();

		std::atomic<bool> started{false};
		{
			Task_Group group(pool);
			group.Submit([&] {
				started.store(true);
				saw = Spin_until_or_timeout(
					[&] { return pool.Counters()[event_to_see] > before[event_to_see]; }, 5000ms);
				std::this_thread::sleep_for(hold);
			});
			Spin_until([&started] { return started.load(); });
			group.Wait();
		}
		return pool.Counters() - before;
	}

	// Con presupuesto 0, Wait no gira: el primer intento fallido ya lo manda a dormir, y lo
	// despierta el worker al terminar la tarea. Un solo episodio sin trabajo, que acaba durmiendo.
	void Test_wait_with_zero_budget_sleeps()
	{
		if (!Thread_Pool::Counters_enabled())
		{
			std::printf("Aviso: contadores desactivados; no se comprueba que Wait duerma con presupuesto 0\n");
			return;
		}
		bool saw_sleep = false;
		const Loom::Pool_Counters delta = Wait_for_running_task(0us, Pool_Event::Waiter_sleeps, 0ms, saw_sleep);
		CHECK(saw_sleep);
		CHECK(delta[Pool_Event::Waiter_spins] == 1);
		CHECK(delta[Pool_Event::Waiter_sleeps] == 1);
		CHECK(delta[Pool_Event::Waiter_wakes] == 1);
	}

	// Con un presupuesto mucho mayor que lo que dura la tarea, Wait gira hasta que termina y
	// vuelve sin dormirse: nadie tiene que despertarlo. La tarea sigue 5 ms después de ver que
	// Wait gira, muy por encima del presupuesto por defecto: con él, Wait ya se habría dormido.
	void Test_wait_with_large_budget_returns_without_sleeping()
	{
		if (!Thread_Pool::Counters_enabled())
		{
			std::printf("Aviso: contadores desactivados; no se comprueba que Wait gire sin dormirse\n");
			return;
		}
		bool saw_spin = false;
		const Loom::Pool_Counters delta = Wait_for_running_task(1min, Pool_Event::Waiter_spins, 5ms, saw_spin);
		CHECK(saw_spin);
		CHECK(delta[Pool_Event::Waiter_spins] == 1);
		CHECK(delta[Pool_Event::Waiter_sleeps] == 0);
		CHECK(delta[Pool_Event::Waiter_wakes] == 0);
	}

	// ---- L1: Schedule ----

	// Con 0 workers, Schedule deja la tarea en el deque de quien llama: no se ejecuta
	// hasta que alguien la saca.
	void Test_schedule_pushes_to_own_deque()
	{
		Thread_Pool pool(Config(0, 1));
		Thread_Registration registration(pool);

		Group_State group_state(pool.Current_slot_index());
		int ran = 0;
		Task task([&ran] { ++ran; }, group_state);
		group_state.pending_count.fetch_add(1);
		pool.Schedule(&task);
		CHECK(ran == 0);
		CHECK(group_state.pending_count.load() == 1);

		CHECK(pool.Try_run_task());
		CHECK(ran == 1);
		CHECK(group_state.pending_count.load() == 0);
	}

	// Con el deque lleno, Schedule ejecuta la tarea dentro: al volver, ya ha terminado y
	// el contador ha bajado. Cuándo se llena el deque no está especificado (C3), así que se
	// envía hasta que ocurra, con un tope holgado.
	void Test_schedule_runs_inline_when_full()
	{
		constexpr std::size_t max_tasks = 256;
		Thread_Pool pool(Config(0, 1, 2));
		Thread_Registration registration(pool);

		Group_State group_state(pool.Current_slot_index());
		std::vector<int> ran(max_tasks, 0);
		std::vector<std::unique_ptr<Task>> tasks;
		bool ran_inline = false;
		for (std::size_t index = 0; index < max_tasks && !ran_inline; ++index)
		{
			tasks.push_back(std::make_unique<Task>([&ran, index] { ++ran[index]; }, group_state));
			const int pending_before = group_state.pending_count.fetch_add(1) + 1;
			pool.Schedule(tasks.back().get());
			if (ran[index] == 1)
			{
				ran_inline = true;
				CHECK(group_state.pending_count.load() == pending_before - 1);
			}
		}
		CHECK(ran_inline);

		while (pool.Try_run_task()) {}
		CHECK(group_state.pending_count.load() == 0);
		unsigned wrong = 0;
		for (std::size_t index = 0; index < tasks.size(); ++index)
			if (ran[index] != 1) ++wrong;
		CHECK(wrong == 0);
	}

	// Tras Schedule, si ningún worker busca trabajo, se despierta uno: con 1 worker y sin
	// ayudar, cada tarea acaba ejecutándose.
	void Test_schedule_wakes_a_worker()
	{
		constexpr int rounds = 100;
		Thread_Pool pool(Config(1, 1));
		Thread_Registration registration(pool);

		Group_State group_state(pool.Current_slot_index());
		int ran = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::this_thread::sleep_for(round % 2 == 0 ? 1ms : 0ms);
			Task task([&ran] { ++ran; }, group_state);
			group_state.pending_count.fetch_add(1);
			pool.Schedule(&task);
			Spin_until([&group_state] { return group_state.pending_count.load(std::memory_order_acquire) == 0; });
		}
		CHECK(ran == rounds);
	}

	// ---- L2: Try_run_task ----

	// Dos hilos registrados y 0 workers. El principal deja tres tareas en su deque. El otro
	// deja una en el suyo: su primer Try_run_task ejecuta la propia, el segundo roba una del
	// principal y el tercero otra. Cada llamada ejecuta como mucho una tarea.
	void Test_try_run_task_prefers_own_slot_then_steals()
	{
		Thread_Pool pool(Config(0, 2));
		Thread_Registration registration(pool);

		Group_State main_group_state(pool.Current_slot_index());
		std::atomic<int> main_ran{0};
		Task main_task_1([&main_ran] { main_ran.fetch_add(1); }, main_group_state);
		Task main_task_2([&main_ran] { main_ran.fetch_add(1); }, main_group_state);
		Task main_task_3([&main_ran] { main_ran.fetch_add(1); }, main_group_state);
		for (Task* task : {&main_task_1, &main_task_2, &main_task_3})
		{
			main_group_state.pending_count.fetch_add(1);
			pool.Schedule(task);
		}

		bool first_ran_own = false;
		int main_ran_after_first = -1;
		bool second_stole = false;
		int main_ran_after_second = -1;
		bool third_stole = false;
		int main_ran_after_third = -1;
		std::thread other([&] {
			Thread_Registration other_registration(pool);
			Group_State own_group_state(pool.Current_slot_index());
			int own_ran = 0;
			Task own_task([&own_ran] { ++own_ran; }, own_group_state);
			own_group_state.pending_count.fetch_add(1);
			pool.Schedule(&own_task);

			first_ran_own = pool.Try_run_task() && own_ran == 1;
			main_ran_after_first = main_ran.load();
			second_stole = pool.Try_run_task();
			main_ran_after_second = main_ran.load();
			third_stole = pool.Try_run_task();
			main_ran_after_third = main_ran.load();
		});
		other.join();

		CHECK(first_ran_own);
		CHECK(main_ran_after_first == 0);
		CHECK(second_stole);
		CHECK(main_ran_after_second == 1);
		CHECK(third_stole);
		CHECK(main_ran_after_third == 2);

		// Al principal le queda una; después, nada.
		CHECK(pool.Try_run_task());
		CHECK(main_ran.load() == 3);
		CHECK(main_group_state.pending_count.load() == 0);
		CHECK(!pool.Try_run_task());
	}

	// Quien trae trabajo a su deque lo termina. Dos hilos registrados y 0 workers. El otro hilo
	// envía un rango de 8 índices con grano 1 (una hoja por índice: lo que se prueba es la
	// bajada, no la regla de hojas) y no hace nada más hasta que se le avisa: en su deque quedan,
	// de lo más antiguo a lo más nuevo, [4,8), [2,4), [1,2) y [0,1). El principal, con su deque
	// vacío, llama una vez a Try_run_task: roba [4,8), la más antigua, empuja a su propio deque
	// [6,8) y [5,6) y ejecuta el índice 4. Antes de volver tiene que sacar y ejecutar lo que ha
	// empujado: al volver han corrido los índices 4 a 7, todos en el principal, y ninguno de 0 a
	// 3. Si dejara [6,8) o [5,6) en su deque, nadie que espere los vería suyos y el principal se
	// daría de baja con tareas pendientes.
	void Test_try_run_task_finishes_stolen_range()
	{
		constexpr std::size_t count = 8;
		constexpr std::size_t stolen_first = 4;
		Thread_Pool pool(Config(0, 2));
		Thread_Registration registration(pool);

		const std::thread::id main_thread = std::this_thread::get_id();
		std::array<std::atomic<int>, count> runs{};
		std::array<std::atomic<bool>, count> ran_on_main{};
		std::atomic<bool> submitted{false};
		std::atomic<bool> may_wait{false};
		std::thread other([&] {
			Thread_Registration other_registration(pool);
			const auto body = [&runs, &ran_on_main, main_thread](std::size_t index) {
				ran_on_main[index].store(std::this_thread::get_id() == main_thread);
				runs[index].fetch_add(1);
			};
			Task_Group group(pool);
			group.Submit_for_each(count, 1, body);
			submitted.store(true);
			Spin_until([&may_wait] { return may_wait.load(); });
			group.Wait();
		});
		Spin_until([&submitted] { return submitted.load(); });

		const bool ran_one = pool.Try_run_task();
		unsigned wrong_after_try = 0;
		for (std::size_t index = 0; index < count; ++index)
		{
			const bool stolen = index >= stolen_first;
			if (runs[index].load() != (stolen ? 1 : 0)) ++wrong_after_try;
			if (stolen && !ran_on_main[index].load()) ++wrong_after_try;
		}
		may_wait.store(true);
		other.join();

		CHECK(ran_one);
		CHECK(wrong_after_try == 0);
		// El resto lo ejecuta el otro hilo en su Wait.
		unsigned wrong_at_end = 0;
		for (std::size_t index = 0; index < count; ++index)
		{
			if (runs[index].load() != 1) ++wrong_at_end;
			if (index < stolen_first && ran_on_main[index].load()) ++wrong_at_end;
		}
		CHECK(wrong_at_end == 0);
	}

	// Lo que ya había en el deque antes de la marca no se toca. Con 0 workers, el principal
	// deja en su deque una tarea suelta y después un rango de 4 índices con grano 1 (una hoja
	// por índice): de lo más antiguo a lo más nuevo quedan la suelta, [2,4), [1,2) y [0,1). Cada Try_run_task saca lo más nuevo y
	// termina lo que eso empuja, y nada más: el primero ejecuta el índice 0, el segundo el 1, el
	// tercero [2,4), que empuja [3,4) y lo ejecuta antes de volver, y solo el cuarto la suelta.
	void Test_try_run_task_leaves_older_tasks()
	{
		Thread_Pool pool(Config(0, 1));
		Thread_Registration registration(pool);

		std::array<int, 4> runs{};
		int loose_runs = 0;
		const auto body = [&runs](std::size_t index) { ++runs[index]; };
		Task_Group group(pool);
		group.Submit([&loose_runs] { ++loose_runs; });
		group.Submit_for_each(runs.size(), 1, body);

		CHECK(pool.Try_run_task());
		CHECK(runs == std::array<int, 4>{1, 0, 0, 0});
		CHECK(pool.Try_run_task());
		CHECK(runs == std::array<int, 4>{1, 1, 0, 0});
		CHECK(pool.Try_run_task());
		CHECK(runs == std::array<int, 4>{1, 1, 1, 1});
		CHECK(loose_runs == 0);
		CHECK(pool.Try_run_task());
		CHECK(loose_runs == 1);
		CHECK(!pool.Try_run_task());
		group.Wait();
	}

	// Sin tareas en ninguna ranura, Try_run_task devuelve false.
	void Test_try_run_task_with_nothing_to_do()
	{
		for (const unsigned workers : {0u, 2u})
		{
			Thread_Pool pool(Config(workers, 1));
			Thread_Registration registration(pool);
			CHECK(!pool.Try_run_task());
		}
	}

	// ---- L3: Park_owner ----

	// Con el contador a cero, Park_owner vuelve enseguida, también varias veces seguidas.
	void Test_park_owner_returns_on_zero()
	{
		Thread_Pool pool(Config(1, 1));
		Thread_Registration registration(pool);
		Group_State group_state(pool.Current_slot_index());
		for (int call = 0; call < 5; ++call)
			pool.Park_owner(group_state);
		CHECK(group_state.pending_count.load() == 0);
	}

	// Park_owner vuelve a mirar los deques antes de dormir: con tareas pendientes y algo que
	// robar en otro deque, vuelve sin dormir, para que quien espera lo robe. Es la mitad del
	// protocolo que impide que el dueño de un rango se duerma justo cuando otro hilo empuja una
	// mitad de ese rango (la otra mitad es el aviso de quien empuja).
	//
	// Con 0 workers, el otro hilo deja una tarea en su deque y espera. El principal tiene una
	// tarea pendiente que no está en ningún deque y llama a Park_owner. Si durmiera, nadie lo
	// despertaría: la prueba se colgaría y ctest la daría por fallida al pasar su tiempo límite.
	void Test_park_owner_does_not_sleep_with_queued_task()
	{
		Thread_Pool pool(Config(0, 2));
		Thread_Registration registration(pool);

		// Pendiente, pero en ningún deque hasta el final.
		Group_State group_state(pool.Current_slot_index());
		int held_runs = 0;
		Task held([&held_runs] { ++held_runs; }, group_state);
		group_state.pending_count.fetch_add(1);

		std::atomic<bool> queued{false};
		std::atomic<bool> owner_returned{false};
		std::atomic<int> other_runs{0};
		bool other_ran_own = false;
		std::thread other([&] {
			Thread_Registration other_registration(pool);
			Group_State other_group_state(pool.Current_slot_index());
			Task queued_task([&other_runs] { other_runs.fetch_add(1); }, other_group_state);
			other_group_state.pending_count.fetch_add(1);
			pool.Schedule(&queued_task);
			queued.store(true);
			Spin_until([&owner_returned] { return owner_returned.load(); });
			// Park_owner no ejecuta nada: su tarea sigue en su deque.
			other_ran_own = pool.Try_run_task() && other_group_state.pending_count.load() == 0;
		});
		Spin_until([&queued] { return queued.load(); });

		const Loom::Pool_Counters before = pool.Counters();
		pool.Park_owner(group_state);
		const Loom::Pool_Counters delta = pool.Counters() - before;
		const int other_runs_while_parking = other_runs.load();
		owner_returned.store(true);
		other.join();

		CHECK(group_state.pending_count.load() == 1);
		CHECK(other_runs_while_parking == 0);
		CHECK(other_ran_own);
		if (Thread_Pool::Counters_enabled()) CHECK(delta[Pool_Event::Waiter_sleeps] == 0);

		// La tarea retenida se ejecuta para dejar el contador a 0.
		pool.Schedule(&held);
		CHECK(pool.Try_run_task());
		CHECK(held_runs == 1);
		CHECK(group_state.pending_count.load() == 0);
	}

	// Con tareas pendientes, Park_owner duerme hasta que el hilo que deja el contador en cero
	// lo despierta. Puede volver antes de tiempo, así que se llama en bucle, como hace Wait.
	void Test_park_owner_is_woken_by_last_task()
	{
		constexpr int rounds = 50;
		Thread_Pool pool(Config(1, 1));
		Thread_Registration registration(pool);

		Group_State group_state(pool.Current_slot_index());
		int ran = 0;
		for (int round = 0; round < rounds; ++round)
		{
			std::atomic<bool> started{false};
			Task task([&ran, &started] {
				started.store(true);
				std::this_thread::sleep_for(1ms);
				++ran;
			}, group_state);
			group_state.pending_count.fetch_add(1);
			pool.Schedule(&task);
			Spin_until([&started] { return started.load(); });
			while (group_state.pending_count.load(std::memory_order_acquire) != 0)
				pool.Park_owner(group_state);
		}
		CHECK(ran == rounds);
	}
}

int main()
{
	Test_blocked_tasks_do_not_stop_others();
	Test_task_waiting_for_queued_task_with_free_worker();
	Test_single_worker_always_wakes();
	Test_bursts_wake_enough_workers();
	Test_wait_sleeps_and_is_woken_by_last_task();
	Test_wait_with_zero_budget_sleeps();
	Test_wait_with_large_budget_returns_without_sleeping();
	Test_schedule_pushes_to_own_deque();
	Test_schedule_runs_inline_when_full();
	Test_schedule_wakes_a_worker();
	Test_try_run_task_prefers_own_slot_then_steals();
	Test_try_run_task_finishes_stolen_range();
	Test_try_run_task_leaves_older_tasks();
	Test_try_run_task_with_nothing_to_do();
	Test_park_owner_returns_on_zero();
	Test_park_owner_does_not_sleep_with_queued_task();
	Test_park_owner_is_woken_by_last_task();

	return Loom_test::Result("Test_pool_progress");
}
