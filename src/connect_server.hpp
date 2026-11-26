// Loopback HTTP+WS transport for the Connect-PC protocol; protocol logic in
// connect_protocol.hpp, toy state in toy_ble.hpp.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace lovense {
namespace connectpc {

class ToyControl;

// websocketpp endpoint on 127.0.0.1:<port>: plain HTTP GETs (Extension
// polling/vibration) plus the /ws socket (control-link commands).
class ConnectServer {
public:
	ConnectServer();
	~ConnectServer();

	ConnectServer(const ConnectServer &) = delete;
	ConnectServer &operator=(const ConnectServer &) = delete;

	void set_toy(ToyControl *toy);
	void set_port(int port) { port_ = port; }

	// Bind + serve in a background thread. Returns false (with a logged
	// reason) when the port cannot be bound.
	bool start();
	void stop();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
	ToyControl *toy_ = nullptr;
	int port_ = 20010;
	std::atomic<bool> running_{false};
	std::thread worker_;
};

} // namespace connectpc
} // namespace lovense
