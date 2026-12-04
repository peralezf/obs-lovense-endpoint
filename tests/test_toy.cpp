// White-box tests for the BLE toy layer's hardware-free logic: packet
// parsing, notify framing (including the un-framed flood cap) and the toy
// registry's disconnect/reconnect bookkeeping. toy_ble.cpp is included
// directly to reach its anonymous-namespace helpers; the friend seams
// (ToyTestAccess / ToyManagerTestAccess in toy_ble.hpp) expose the private
// callbacks. No adapter, no bluetoothd, no OBS runtime — blog() logs and
// the test never issues a BLE call.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "../src/toy_ble.cpp"

using namespace lovense::toy;

namespace lovense {
namespace toy {

// Test seams declared as friends in toy_ble.hpp.
struct ToyTestAccess {
	static void on_notify(Toy &toy, const std::string &data)
	{
		toy.on_notify(data);
	}
	static std::string buffer(Toy &toy) { return toy.notify_buffer_; }
	static bool overflowed(Toy &toy) { return toy.notify_overflowed_; }
	static void set_connected(Toy &toy, bool connected)
	{
		toy.state_.connected = connected;
	}
};

struct ToyManagerTestAccess {
	using Registry = std::map<std::string, std::shared_ptr<Toy>>;
	static Registry &toys(ToyManager &mgr) { return mgr.toys_; }
	static std::vector<std::shared_ptr<Toy>> &reap(ToyManager &mgr)
	{
		return mgr.reap_;
	}
	static void remove_toy(ToyManager &mgr, const std::string &address,
			       std::shared_ptr<Toy> keep_alive)
	{
		mgr.remove_toy(address, std::move(keep_alive));
	}
	static std::function<void(const std::string &)>
	dead_callback(ToyManager &mgr, std::shared_ptr<Toy> toy)
	{
		return mgr.dead_callback(std::move(toy));
	}
	// Hold a strong reference to the teardown token so a late callback
	// still resolves it after the manager is gone. This is the window the
	// guard exists for: without it the weak_ptr simply expires and the
	// `alive` check is never reached.
	static std::shared_ptr<ManagerLifetime> lifetime(ToyManager &mgr)
	{
		return mgr.lifetime_;
	}
};

} // namespace toy
} // namespace lovense

namespace {

void test_parse_battery()
{
	int out = -1;
	assert(parse_battery("87", out) && out == 87);
	assert(parse_battery("s87", out) && out == 87);
	assert(parse_battery("battery:88", out) && out == 88);
	assert(parse_battery("100", out) && out == 100);
	assert(!parse_battery("101", out)); // out of range
	assert(!parse_battery("s", out));   // prefix without digits
	assert(!parse_battery("", out));
	assert(!parse_battery("12a", out));
	assert(!parse_battery("1234", out)); // more than 3 digits
	assert(!parse_battery("OK", out));
}

void test_parse_device_type()
{
	std::string out;
	assert(parse_device_type("R:04,DEBB5F0B03D3", out) &&
	       out == "debb5f0b03d3");
	assert(parse_device_type("R:04:DEBB5F0B03D3", out) &&
	       out == "debb5f0b03d3");
	assert(parse_device_type("S:129:EBA897551894", out) &&
	       out == "eba897551894");
	assert(!parse_device_type("R:04,NOPE", out));
	assert(!parse_device_type("R:04", out));
	assert(!parse_device_type("OK", out));
}

void test_model_from_name()
{
	assert(model_from_name("LVS-Diamo04") == "Diamo");
	assert(model_from_name("LVS-Lush129") == "Lush");
	assert(model_from_name("LVS-Nora") == "Nora");
	assert(model_from_name("LVS-") == "Lovense");  // prefix only
	assert(model_from_name("LVS69") == "Lovense"); // no model part
	assert(model_from_name("Other") == "Lovense");
	assert(model_from_name("") == "Lovense");
}

void test_clamp_level()
{
	assert(clamp_level(-1) == 0);
	assert(clamp_level(0) == 0);
	assert(clamp_level(10) == 10);
	assert(clamp_level(20) == 20);
	assert(clamp_level(21) == 20);
}

void test_notify_framing()
{
	Toy toy("debb5f0b03d3");
	// A battery reply split across two notifications must still parse.
	ToyTestAccess::on_notify(toy, "s8");
	ToyTestAccess::on_notify(toy, "7;");
	assert(toy.snapshot().battery == 87);
	assert(ToyTestAccess::buffer(toy).empty());
	// DeviceType updates the visible toy id.
	ToyTestAccess::on_notify(toy, "R:04,DEBB5F0B03D3;");
	assert(toy.snapshot().id == "debb5f0b03d3");
	// CRLF around frames is stripped.
	ToyTestAccess::on_notify(toy, "s55\r\n;");
	assert(toy.snapshot().battery == 55);
	assert(ToyTestAccess::buffer(toy).empty());
}

void test_notify_flood_cap()
{
	Toy toy("debb5f0b03d3");
	std::string chunk(2048, 'x');
	ToyTestAccess::on_notify(toy, chunk); // 2 KiB: buffered
	assert(ToyTestAccess::buffer(toy).size() == 2048);
	ToyTestAccess::on_notify(toy, chunk); // 4 KiB: still buffered
	assert(ToyTestAccess::buffer(toy).size() == 4096);
	ToyTestAccess::on_notify(toy, chunk); // over the cap: dropped
	assert(ToyTestAccess::buffer(toy).empty());
	// Recovery: framed data flows again (and resets the flood flag).
	ToyTestAccess::on_notify(toy, "s42;");
	assert(toy.snapshot().battery == 42);
	assert(ToyTestAccess::buffer(toy).empty());
}

void test_notify_flood_warn_once()
{
	Toy toy("debb5f0b03d3");
	ToyTestAccess::on_notify(toy, std::string(5000, 'x'));
	assert(ToyTestAccess::overflowed(toy));
	assert(ToyTestAccess::buffer(toy).empty());
	// Still the same un-framed episode: the WARN flag must not re-arm
	// (one WARN per episode, not one per dropped notification).
	ToyTestAccess::on_notify(toy, std::string(5000, 'y'));
	assert(ToyTestAccess::overflowed(toy));
	// The first real frame ends the episode and re-arms the WARN.
	ToyTestAccess::on_notify(toy, "s42;");
	assert(!ToyTestAccess::overflowed(toy));
	assert(toy.snapshot().battery == 42);
}

void test_connected_count_matches_list()
{
	ToyManager mgr;
	auto connected = std::make_shared<Toy>("aaaaaaaaaaaa");
	auto midconnect = std::make_shared<Toy>("bbbbbbbbbbbb");
	ToyTestAccess::set_connected(*connected, true);
	ToyManagerTestAccess::toys(mgr)["aaaaaaaaaaaa"] = connected;
	ToyManagerTestAccess::toys(mgr)["bbbbbbbbbbbb"] = midconnect;
	// Both are registered, but only one has a live link. The count must
	// agree with /GetToys (list()) and the dock (snapshot_all()).
	assert(mgr.list().size() == 1);
	assert(mgr.snapshot_all().size() == 1);
	assert(mgr.connected_count() == 1);
}

void test_remove_toy_keeps_successor()
{
	ToyManager mgr;
	auto dying = std::make_shared<Toy>("debb5f0b03d3");
	auto successor = std::make_shared<Toy>("debb5f0b03d3");
	ToyManagerTestAccess::Registry &toys = ToyManagerTestAccess::toys(mgr);
	toys["debb5f0b03d3"] = successor;

	// The old toy's late disconnect must not unregister the successor:
	// a key-only erase would orphan the fresh toy (managed by nothing,
	// invisible to /GetToys and the dock).
	ToyManagerTestAccess::remove_toy(mgr, "debb5f0b03d3", dying);
	assert(toys.size() == 1);
	assert(toys["debb5f0b03d3"] == successor);
	assert(ToyManagerTestAccess::reap(mgr).size() == 1);
	assert(ToyManagerTestAccess::reap(mgr)[0] == dying);

	// The normal path still unregisters the registered toy.
	ToyManagerTestAccess::remove_toy(mgr, "debb5f0b03d3", successor);
	assert(toys.empty());
	assert(ToyManagerTestAccess::reap(mgr).size() == 2);
}

} // namespace

static void test_late_dead_callback_is_ignored()
{
	auto mgr = std::make_shared<ToyManager>();
	auto toy = std::make_shared<Toy>("aabbccddeeff");
	auto &registry = ToyManagerTestAccess::toys(*mgr);
	registry[toy->address()] = toy;
	auto late = ToyManagerTestAccess::dead_callback(*mgr, toy);

	// Alive: the callback unregisters the toy.
	late("aabbccddeeff");
	assert(registry.empty());

	// Destroyed manager: the same callback must be a harmless no-op.
	// Without the ManagerLifetime guard this calls remove_toy() on a
	// freed ToyManager (use-after-free).
	registry[toy->address()] = toy;
	mgr.reset();
	late("aabbccddeeff");
}

static void test_dead_callback_with_live_token_after_manager_dies()
{
	// The previous test only reaches the `!guard` early return: the sole
	// strong owner of the token dies with the manager, so weak_ptr::lock()
	// fails. That leaves the `alive == false` branch untested. Keep the
	// token alive past the manager (as an in-flight callback's `guard`
	// local does) and re-run the callback: the guard resolves, alive is
	// false, and remove_toy() must not run against the freed manager.
	auto mgr = std::make_shared<ToyManager>();
	auto toy = std::make_shared<Toy>("aabbccddeeff");
	ToyManagerTestAccess::toys(*mgr)[toy->address()] = toy;
	auto late = ToyManagerTestAccess::dead_callback(*mgr, toy);
	auto life = ToyManagerTestAccess::lifetime(*mgr);
	assert(life && life->alive);

	mgr.reset();

	// The token survives (strong ref above) but the manager is gone; the
	// destructor must have flipped alive under the token mutex.
	assert(!life->alive);
	assert(life.use_count() == 1);
	late("aabbccddeeff"); // must be a no-op, not a UAF on `this`
}

static void test_dead_callback_races_manager_destruction()
{
	// Every callback in flight during teardown must either finish its
	// remove_toy() before ~ToyManager returns or observe alive == false.
	// Run it repeatedly so the interleaving is actually exercised; ASan
	// flags any remove_toy() that lands on the freed manager.
	for (int i = 0; i < 200; ++i) {
		auto mgr = std::make_shared<ToyManager>();
		auto toy = std::make_shared<Toy>("aabbccddeeff");
		ToyManagerTestAccess::toys(*mgr)[toy->address()] = toy;
		auto cb = ToyManagerTestAccess::dead_callback(*mgr, toy);
		auto life = ToyManagerTestAccess::lifetime(*mgr);

		std::atomic<bool> go{false};
		std::thread t([&] {
			while (!go.load())
				std::this_thread::yield();
			cb("aabbccddeeff");
		});
		go = true;
		mgr.reset();
		t.join();
		assert(!life->alive);
	}
}

int main()
{
	test_parse_battery();
	test_parse_device_type();
	test_model_from_name();
	test_clamp_level();
	test_notify_framing();
	test_notify_flood_cap();
	test_notify_flood_warn_once();
	test_remove_toy_keeps_successor();
	test_connected_count_matches_list();
	test_late_dead_callback_is_ignored();
	test_dead_callback_with_live_token_after_manager_dies();
	test_dead_callback_races_manager_destruction();
	std::cout << "test_toy: all checks passed\n";
	return 0;
}
