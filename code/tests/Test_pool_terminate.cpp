#include <Loom/Tasks_Group.hpp>
#include <Loom/Thread_Pool.hpp>
#include <Loom/Thread_Registration.hpp>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>

// E1: si una tarea lanza una excepción, se llama a std::terminate.
//
// La función de std::set_terminate termina el proceso con éxito. Si main llega al final, nadie
// llamó a std::terminate y la prueba falla. No usa Check.hpp: el resultado es el código de
// salida del proceso.

namespace
{
	[[noreturn]] void Exit_with_success() noexcept
	{
		std::fputs("Test_pool_terminate: std::terminate llamado, como se esperaba\n", stdout);
		std::fflush(stdout);
		std::_Exit(EXIT_SUCCESS);
	}
}

int main()
{
	std::set_terminate(Exit_with_success);

	Loom::Pool_Config config;
	config.requested_worker_count = 1u;
	Loom::Thread_Pool pool(config);
	Loom::Thread_Registration registration(pool);

	{
		Loom::Tasks_Group group(pool);
		group.Submit([] { throw std::runtime_error("una tarea que lanza"); });
		group.Wait();
	}

	std::fputs("Test_pool_terminate: FALLO: la excepción de la tarea no llamó a std::terminate\n", stderr);
	return EXIT_FAILURE;
}
