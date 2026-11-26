// BLE toy control behind the Connect-PC emulation (see connect_server.hpp).
// Clean-room Linux port of the verified python service
// (lovense-linux/lovense-connect-pc): BlueZ via SimpleBLE, Lovense BLE GATT
// profile, reconnect loop, stale-link reclaim, keepalive battery poll, and a
// coalescing vibration writer for control-link slider floods.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <obs-module.h>

#include "connect_protocol.hpp"

namespace SimpleBLE {
class Peripheral;
}

namespace lovense {
namespace toy {

// Lovense BLE GATT profile (verified 2026-11-25 against LVS-Diamo04).
constexpr const char *kService = "52300001-0023-4bd4-bbd5-a6920e4c5653";
constexpr const char *kWriteChar = "52300002-0023-4bd4-bbd5-a6920e4c5653";
constexpr const char *kNotifyChar = "52300003-0023-4bd4-bbd5-a6920e4c5653";

// State consumed by the Connect-PC HTTP handlers.
struct State {
	bool connected = false;
	std::string toy_id; // BLE MAC without separators, lowercase ("" when away)
	std::string model;  // "Diamo" (from the advertised LVS-<model><n> name)
	int battery = -1;   // percent, -1 unknown
	int level = 0;      // last applied Vibrate level (0-20)
};

class ToyManager : public connectpc::ToyControl {
public:
	ToyManager();
	~ToyManager();

	ToyManager(const ToyManager &) = delete;
	ToyManager &operator=(const ToyManager &) = delete;

	void start();
	void stop();

	State snapshot() const;

	// ToyControl (consumed by the Connect-PC protocol handlers).
	bool connected() const override;
	std::string toy_id() const override;
	std::string model() const override;
	int battery() const override;
	void set_level(int level) override;

private:
	void run_loop();
	void coalesce_loop();
	bool ensure_connected();
	bool connect_peripheral(SimpleBLE::Peripheral &peripheral);
	void disconnect_local();

	// Blocking write with the 50 ms inter-command pacing the toys expect.
	void write(const std::string &cmd);
	void on_notify(const std::string &data);
	void handle_message(const std::string &msg);
	void on_disconnected();

	// `bluetoothctl disconnect <addr>` (stale BlueZ link reclaim, proven
	// against this setup) and `bluetoothctl devices` scraping for a known
	// LVS- address on cold start.
	static void run_bluetoothctl(const std::vector<std::string> &args);
	static std::string bluez_known_lovense_addr();

	static bool is_lovense_name(const std::string &name);

	mutable std::mutex mutex_;
	State state_;
	std::shared_ptr<SimpleBLE::Peripheral> peripheral_;
	std::string last_addr_;
	std::string notify_buffer_;

	std::atomic<bool> running_{false};
	std::condition_variable stop_cv_;
	std::mutex stop_mutex_;

	// Coalesced level writer.
	int target_level_ = 0;
	bool level_dirty_ = false;
	std::condition_variable level_cv_;
	std::mutex level_mutex_;

	// Serializes BLE writes from the keepalive and coalescer threads.
	std::mutex write_mutex_;

	std::thread worker_;
	std::thread coalescer_;
};

} // namespace toy
} // namespace lovense
