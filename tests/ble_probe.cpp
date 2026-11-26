// Standalone BLE probe: does SimpleBLE work on this machine, outside OBS?
#include <chrono>
#include <cstdio>
#include <thread>

#include <simpleble/SimpleBLE.h>

using namespace std::chrono_literals;

int main()
{
	printf("bluetooth_enabled: %s\n",
	       SimpleBLE::Adapter::bluetooth_enabled() ? "yes" : "no");
	printf("getting adapters...\n");
	auto adapters = SimpleBLE::Adapter::get_adapters();
	printf("adapters: %zu\n", adapters.size());
	if (adapters.empty())
		return 1;
	auto &adapter = adapters[0];
	printf("using adapter %s (%s)\n", adapter.identifier().c_str(),
	       adapter.address().c_str());
	printf("scanning 8s...\n");
	adapter.scan_for(8000);
	auto results = adapter.scan_get_results();
	printf("results: %zu\n", results.size());
	for (auto &p : results) {
		if (p.identifier().rfind("LVS-", 0) == 0)
			printf("FOUND %s %s\n", p.identifier().c_str(),
			       p.address().c_str());
	}
	return 0;
}
