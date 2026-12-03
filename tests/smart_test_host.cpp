// Standalone host for the SmartCam transport regression tests. It runs the
// real WsServer on an ephemeral loopback port and keeps serving until the
// test driver terminates it.
#include "smart_server.hpp"

#include <csignal>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <sys/prctl.h>
#include <unistd.h>

int main()
{
	sigset_t signals;
	if (sigemptyset(&signals) != 0 || sigaddset(&signals, SIGTERM) != 0 ||
	    sigaddset(&signals, SIGINT) != 0)
		return 2;
	if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0)
		return 2;

	pid_t parent = getppid();
	if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parent)
		return 2;

	auto server = std::make_shared<lovense::smart::WsServer>();
	// Match the production LocalProxy glue: a decoded 101 event from the
	// Cam side is re-wrapped by WsServer for the renderer side.
	server->set_dispatch_hook([server_ptr = server.get()](
					 const std::string & /*id*/, int side,
					 const std::string &plain) {
		if (side == lovense::ws::CLIENT_FROM_CAM)
			server_ptr->SendMessageToClient(
				plain, lovense::ws::CLIENT_FROM_CAM, true);
	});

	try {
		server->listen(0);
		server->run();
	} catch (const std::exception &e) {
		std::cerr << "smart_test_host: " << e.what() << "\n";
		return 3;
	}

	std::cout << "PORT=" << server->port() << std::endl;

	int received_signal = 0;
	if (sigwait(&signals, &received_signal) != 0)
		return 4;
	server->stop();
	return 0;
}
