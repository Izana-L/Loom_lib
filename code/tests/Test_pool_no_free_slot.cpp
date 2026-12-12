#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <thread>

// H3: si un hilo se registra y no queda ninguna ranura externa libre, el programa llama a
// std::terminate, también en Release.
//
// Con K = 1, el hilo principal ocupa la única ranura y un segundo hilo intenta registrarse.
// La función de std::set_terminate termina el proceso con éxito; si main llega al final, el
// registro sobrante no terminó el programa y la prueba falla. No usa Check.hpp: el resultado
// es el código de salida del proceso.

namespace
{
	[[noreturn]] void Exit_with_success() noexcept
	{
		std::fputs("Test_pool_no_free_slot: std::terminate llamado, como se esperaba\n", stdout);
		std::fflush(stdout);
		std::_Exit(EXIT_SUCCESS);
	}
}

int main()
{
	std::set_terminate(Exit_with_success);

	Loom::Pool_Config config;
	config.requested_worker_count = 1u;
	config.max_external_threads = 1;
	Loom::Thread_Pool pool(config);
	Loom::Thread_Registration registration(pool);

	std::thread extra([&pool] {
		Loom::Thread_Registration extra_registration(pool);
	});
	extra.join();

	std::fputs("Test_pool_no_free_slot: FALLO: registrarse sin ranura libre no llamó a std::terminate\n", stderr);
	return EXIT_FAILURE;
}
