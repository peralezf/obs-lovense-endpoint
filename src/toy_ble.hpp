// Multi-toy BLE control behind the Connect-PC emulation (see
// connect_protocol.hpp). Clean-room Linux port of the verified python
// service (lovense-linux/lovense-connect-pc), extended to a toy registry:
// BlueZ via SimpleBLE, Lovense BLE GATT profile, one worker thread per toy
// (keepalive battery poll + coalesced vibration writes), a shared scanner
// thread, and stale-link reclaim.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <obs-module.h>

#include <simpleble/SimpleBLE.h>

#include "connect_protocol.hpp"

namespace lovense {
namespace toy {

// Lovense BLE GATT profile: two generations (legacy 5230xxxxx, newer
// 5330xxxxx), same structure — see kFamilies in toy_ble.cpp. Commands are
// ASCII with ';' terminator: DeviceType;, Battery;, Vibrate:N; (N 0-20).

// Full state of one toy (ToyInfo is the protocol-visible subset).
struct State : connectpc::ToyInfo {
	bool connected = false;
	int level = 0; // last applied Vibrate level (0-20)
};

// One BLE toy connection. Thread-safe; owns its worker thread.
class Toy : public std::enable_shared_from_this<Toy> {
public:
	explicit Toy(std::string address);
	~Toy();

	Toy(const Toy &) = delete;
	Toy &operator=(const Toy &) = delete;

	// Sets up notify + keepalive worker. False on connect failure.
	bool connect(SimpleBLE::Peripheral peripheral);
	void shutdown(); // stop worker + drop the BLE link

	const std::string &address() const { return address_; }
	State snapshot() const;
	void set_level(int level); // coalesced, latest wins

	// Set by the manager AFTER a successful connect; called from a
	// SimpleBLE thread when the link drops. Must only unregister — never
	// join/shutdown (single dispatch thread, see toy_ble.cpp).
	void set_on_dead(
		std::function<void(const std::string &address)> callback);

private:
	void worker_loop(); // keepalive + coalesced vibration writer
	void write(const std::string &cmd);
	void on_notify(const std::string &data);
	void handle_message(const std::string &msg);

	// White-box seam for tests/test_toy.cpp (notify framing has no BLE
	// dependencies).
	friend struct ToyTestAccess;

	std::string address_;
	mutable std::mutex mutex_;
	State state_;
	SimpleBLE::Peripheral peripheral_;
	bool have_peripheral_ = false;
	std::string notify_buffer_;
	// One WARN per un-framed flood episode (kMaxNotifyBuffer, toy_ble.cpp);
	// reset when a properly framed message arrives again.
	bool notify_overflowed_ = false;
	size_t family_ = 0; // index into kFamilies (set during connect)
	std::function<void(const std::string &address)> on_dead_;
	std::chrono::steady_clock::time_point last_warn_{};
	int write_failures_ = 0; // consecutive failed worker cycles

	std::mutex shutdown_mutex_; // serializes shutdown() calls
	std::atomic<bool> stop_{false};
	int target_level_ = 0;
	bool level_dirty_ = false;
	std::condition_variable level_cv_;
	std::mutex level_mutex_;
	std::mutex write_mutex_; // paces BLE writes (50 ms)

	std::thread worker_;
};

// Registry + scanner. ToyControl implementation (multi-toy).
//
// Teardown guard: a SimpleBLE disconnect callback runs on the D-Bus
// dispatch thread and may already be past its lock when OBS unloads and
// destroys the manager. Every callback holds a weak reference to this
// token; the manager's destructor flips `alive` under `mutex` after
// stop(), so a late callback either completes its remove_toy before the
// destructor returns or observes alive == false and does nothing.
struct ManagerLifetime {
	std::mutex mutex;
	bool alive = true;
};

class ToyManager : public connectpc::ToyControl {
public:
	ToyManager();
	~ToyManager();

	ToyManager(const ToyManager &) = delete;
	ToyManager &operator=(const ToyManager &) = delete;

	void start();
	void stop();

	// ToyControl.
	std::vector<connectpc::ToyInfo> list() const override;
	bool set_level_for(const std::string &toy_id, int level) override;
	void stop_all() override;

	// Dock extras.
	std::vector<State> snapshot_all() const; // connected toys only
	size_t connected_count() const;

private:
	void scan_loop();
	void reap_dead();
	void spawn_toy(SimpleBLE::Peripheral peripheral);
	void remove_toy(const std::string &address,
			std::shared_ptr<Toy> keep_alive);
	// Manager-side disconnect callback for one toy, guarded by
	// lifetime_ so it can never call into a destroyed manager.
	std::function<void(const std::string &)>
	dead_callback(std::shared_ptr<Toy> toy);
	void reclaim_stale_links();

	// White-box seam for tests/test_toy.cpp (registry bookkeeping).
	friend struct ToyManagerTestAccess;

	static bool is_lovense_name(const std::string &name);
	static std::vector<std::string> bluez_connected_lovense_addrs();

	mutable std::mutex mutex_;
	// See ManagerLifetime: callbacks keep only a weak reference.
	std::shared_ptr<ManagerLifetime> lifetime_ =
		std::make_shared<ManagerLifetime>();
	// key: normalized address == toy id
	std::map<std::string, std::shared_ptr<Toy>> toys_;
	// Toys awaiting shutdown(); drained by the scanner thread — never on
	// the SimpleBLE dispatch thread (deadlock, see remove_toy).
	std::vector<std::shared_ptr<Toy>> reap_;
	// Addresses seen advertising this session, stamped with the last
	// sighting. Feeds stale-link reclaim; entries idle beyond
	// kKnownAddrTTL are pruned so a vanished MAC (toy off, neighbor's
	// device seen once) stops being re-targeted. key: normalized
	// address == toy id.
	std::map<std::string, std::chrono::steady_clock::time_point>
		known_addrs_;
	// Last stale-link reclaim attempt per address: without it a
	// powered-off toy is re-targeted (fork + log) every cycle. Guarded
	// by mutex_.
	std::map<std::string, std::chrono::steady_clock::time_point>
		reclaim_attempts_;
	// BlueZ's connected-device list for stale-link reclaim: merged into
	// the candidate set so a stale link is found even after another toy
	// already connected. The popen forks — cached, refreshed at most
	// every kBlueZListRefresh. Guarded by mutex_.
	std::vector<std::string> bluez_connected_;
	std::chrono::steady_clock::time_point bluez_connected_ts_{};
	bool connected_any_ = false;

	std::atomic<bool> running_{false};
	std::condition_variable scan_cv_;
	std::mutex scan_mutex_;

	std::thread scanner_;
};

} // namespace toy
} // namespace lovense
