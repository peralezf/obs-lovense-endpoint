// Threading contract of the OBS dock (src/dock.cpp).
//
// The dock is a Qt6 widget, so it is not linked here (src/dock.cpp needs
// obs-frontend-api + Qt6::Widgets and cannot run headless). What dock.cpp
// *does* own is a call pattern into ToyManager, executed from the OBS UI
// thread while SimpleBLE callbacks / the scanner thread mutate the same
// manager:
//
//   refresh()    -> snapshot_all()                 (connected toys)
//   sync_rows()  -> snapshot_all()                 (again, same tick)
//   slider       -> set_level_for(id, value)
//   button       -> stop_all()
// plus list()/connected_count() used by the Connect-PC side.
//
// This test drives exactly that pattern from a second thread while a
// writer thread churns the registry and toy state, and from a third
// thread running the Connect-PC reader calls. Under TSan that is the
// check that the dock's calls are race-free; under ASan it catches any
// use-after-free from a registry erase racing a snapshot.
//
// toy_ble.cpp is included directly (same seam as tests/test_toy.cpp):
// the friend structs below expose the private mutex/state so the writer
// can mutate under the manager's own lock, not by poking unsynchronised
// memory (which would be a test bug, not a product bug).
#if defined(TEST_DOCK_HAVE_QT)
// Qt6 headers are present: the widget the pattern comes from can exist.
#else
// No Qt6 dev headers -> the dock cannot be built on this host. Skip
// with the CTest convention for "unavailable dependency".
#include <iostream>
int main()
{
	std::cout << "test_dock: Qt6 headers absent, skipping\n";
	return 77;
}
#define LOVENSE_DOCK_SKIPPED 1
#endif

#ifndef LOVENSE_DOCK_SKIPPED

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <cctype>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../src/toy_ble.cpp"

using namespace lovense::toy;

namespace lovense {
namespace toy {

// Test seams declared as friends in toy_ble.hpp. Every mutator takes the
// lock the production code takes for the same field.
struct ToyTestAccess {
	// DeviceType/battery arrive on the notify path; the dock keys rows by
	// state.id, which only exists after the first "R:04,ADDR;" frame.
	static void on_notify(Toy &toy, const std::string &data)
	{
		toy.on_notify(data);
	}
	static void set_connected(Toy &toy, bool connected)
	{
		std::lock_guard<std::mutex> lock(toy.mutex_);
		toy.state_.connected = connected;
	}
	static void set_battery(Toy &toy, int battery)
	{
		std::lock_guard<std::mutex> lock(toy.mutex_);
		toy.state_.battery = battery;
	}
};

struct ToyManagerTestAccess {
	using Registry = std::map<std::string, std::shared_ptr<Toy>>;
	static std::mutex &mutex(ToyManager &mgr) { return mgr.mutex_; }
	static Registry &toys(ToyManager &mgr) { return mgr.toys_; }
	// The manager-side disconnect callback Toy holds. Production invokes
	// it from the SimpleBLE dispatch thread / worker thread, outside
	// Toy::mutex_ — the one path that takes lifetime_->mutex and then
	// ToyManager::mutex_, i.e. the reverse of snapshot_all()'s order.
	static std::function<void(const std::string &)>
	dead_callback(ToyManager &mgr, std::shared_ptr<Toy> toy)
	{
		return mgr.dead_callback(std::move(toy));
	}
};

} // namespace toy
} // namespace lovense

namespace {

constexpr int kAddresses = 4;
const char *address_for(int i)
{
	static const char *const kAddressesList[kAddresses] = {
		"aaaaaaaaaaaa", "bbbbbbbbbbbb", "cccccccccccc", "dddddddddddd"};
	return kAddressesList[i % kAddresses];
}

// Deterministic contract: the dock only ever sees connected toys, with
// the fields it renders, and commands to unknown/disconnected ids fail
// instead of acting on a stale registry entry.
void test_snapshot_contract()
{
	ToyManager mgr;
	auto toy = std::make_shared<Toy>("aaaaaaaaaaaa");
	ToyTestAccess::on_notify(*toy, "R:04,AAAAAAAAAAAA;");
	ToyTestAccess::set_connected(*toy, true);
	ToyTestAccess::set_battery(*toy, 40);
	{
		std::lock_guard<std::mutex> lock(
			ToyManagerTestAccess::mutex(mgr));
		ToyManagerTestAccess::toys(mgr)["aaaaaaaaaaaa"] = toy;
	}

	auto states = mgr.snapshot_all();
	assert(states.size() == 1);
	assert(states[0].id == "aaaaaaaaaaaa");
	assert(states[0].battery == 40);
	assert(mgr.connected_count() == 1);
	// The dock's slider path: known + connected -> accepted.
	assert(mgr.set_level_for("aaaaaaaaaaaa", 7));
	// Unknown id, then a disconnected toy: both rejected.
	assert(!mgr.set_level_for("ffffffffffff", 7));
	ToyTestAccess::set_connected(*toy, false);
	assert(mgr.snapshot_all().empty());
	assert(mgr.connected_count() == 0);
	assert(!mgr.set_level_for("aaaaaaaaaaaa", 7));
	mgr.stop_all(); // must be a no-op, not a crash
}

// The real point: three threads, one manager.
//   writer  — inserts/erases registry entries and flips toy state,
//             mirroring spawn_toy/remove_toy/handle_message.
//   dock    — refresh()/sync_rows()/slider/button pattern.
//   peer    — Connect-PC list()/connected_count() pattern.
// Everything goes through ToyManager's public API (plus the locked
// writer seam); TSan must report no data race, ASan no UAF.
void test_poll_while_writer_churns()
{
	ToyManager mgr;
	std::atomic<bool> stop{false};
	std::atomic<unsigned long> dock_polls{0};
	std::atomic<unsigned long> peer_polls{0};

	std::thread writer([&] {
		for (unsigned long i = 0; !stop.load(); ++i) {
			const std::string addr = address_for(
				static_cast<int>(i));
			auto toy = std::make_shared<Toy>(addr);
			// Give it a protocol id, as the first DeviceType
			// notify would.
			std::string frame = "R:04,";
			for (char c : addr)
				frame.push_back(static_cast<char>(
					std::toupper(
						static_cast<unsigned char>(c))));
			frame.push_back(';');
			ToyTestAccess::on_notify(*toy, frame);
			ToyTestAccess::set_connected(*toy, true);
			ToyTestAccess::set_battery(
				*toy, static_cast<int>(i % 101));
			{
				std::lock_guard<std::mutex> lock(
					ToyManagerTestAccess::mutex(mgr));
				ToyManagerTestAccess::toys(mgr)[addr] = toy;
			}
			// Mutate a live toy while the dock may be reading it.
			ToyTestAccess::set_battery(
				*toy, static_cast<int>((i * 7) % 101));
			if (i % 5 == 0) {
				// A link drop: the callback unregisters and
				// parks the toy (lifetime -> manager mutex),
				// racing the dock's manager -> toy lock
				// order. A real inversion would deadlock
				// here or trip TSan.
				auto cb = ToyManagerTestAccess::dead_callback(
					mgr, toy);
				cb(addr);
			}
			if (i % 3 == 0) {
				// Erase the neighbouring slot, keeping the
				// shared_ptr alive exactly as remove_toy's
				// keep_alive argument does.
				std::shared_ptr<Toy> dropped;
				const std::string victim = address_for(
					static_cast<int>(i + 1));
				{
					std::lock_guard<std::mutex> lock(
						ToyManagerTestAccess::mutex(
							mgr));
					auto &registry =
						ToyManagerTestAccess::toys(
							mgr);
					auto it = registry.find(victim);
					if (it != registry.end()) {
						dropped = it->second;
						registry.erase(it);
					}
				}
			}
			std::this_thread::yield();
		}
	});

	std::thread dock([&] {
		for (int i = 0; i < 5000; ++i) {
			// refresh() + sync_rows() snapshot twice per
			// tick; the second call must tolerate the first
			// result going stale.
			auto states = mgr.snapshot_all();
			auto again = mgr.snapshot_all();
			(void)again;
			if (!states.empty()) {
				// Slider + Stop-all paths.
				mgr.set_level_for(states[0].id,
						  i % 21);
				mgr.stop_all();
			}
			++dock_polls;
			std::this_thread::yield();
		}
	});

	std::thread peer([&] {
		for (int i = 0; i < 5000; ++i) {
			(void)mgr.list();
			(void)mgr.connected_count();
			++peer_polls;
			std::this_thread::yield();
		}
	});

	dock.join();
	peer.join();
	stop = true;
	writer.join();

	assert(dock_polls == 5000);
	assert(peer_polls == 5000);
	// The manager is intact after the churn.
	(void)mgr.snapshot_all();
	mgr.stop_all();
}

} // namespace

int main()
{
	test_snapshot_contract();
	test_poll_while_writer_churns();
	std::cout << "test_dock: all checks passed\n";
	return 0;
}

#endif // LOVENSE_DOCK_SKIPPED
