// Standalone harness for tests/connect_fuzz.py: starts the real ConnectServer
// on 127.0.0.1:0 with a counting ToyControl, prints "PORT=<n>" and then waits
// for SIGTERM.
//
// The fake toy records every level it is handed and reports (on stderr) one
// "SET <level>" line per call plus an "OOB level=<n>" line whenever a level
// outside 0..20 arrives. The fuzzer asserts on that stream, so an
// out-of-range command is visible even though the protocol glue is not.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "connect_protocol.hpp"
#include "connect_server.hpp"

using namespace lovense::connectpc;

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int)
{
	g_stop = true;
}

class CountingToys final : public ToyControl {
public:
	std::vector<ToyInfo> list() const override
	{
		ToyInfo toy;
		toy.id = "toy1";
		toy.model = "Diamo";
		toy.battery = 100;
		return {toy};
	}

	bool set_level_for(const std::string &toy_id, int level) override
	{
		++set_calls;
		if (level < 0 || level > 20) {
			++out_of_range;
			std::cerr << "OOB level=" << level << " toy=" << toy_id
				  << std::endl;
		}
		std::cerr << "SET " << level << std::endl;
		last_level = level;
		return toy_id == "toy1";
	}

	void stop_all() override { ++stop_calls; }

	long set_calls = 0;
	long stop_calls = 0;
	long out_of_range = 0;
	int last_level = -1;
};

} // namespace

int main()
{
	struct sigaction sa {};
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);

	CountingToys toys;
	ConnectServer server;
	server.set_toy(&toys);
	server.set_port(0);
	if (!server.start()) {
		std::cerr << "ConnectServer failed to bind" << std::endl;
		return 1;
	}
	std::cout << "PORT=" << server.bound_port() << std::endl;

	while (!g_stop)
		std::this_thread::sleep_for(std::chrono::milliseconds(25));

	server.stop();
	std::cout << "COUNTS set=" << toys.set_calls
		  << " stop=" << toys.stop_calls
		  << " oob=" << toys.out_of_range
		  << " last=" << toys.last_level << std::endl;
	return 0;
}
