// Transport tests for ConnectServer: the Origin gate on the /ws handshake,
// the HTTP gate, and a real control command over an accepted socket.
//
// Why these exist: the gate used to live in set_http_handler(), which
// websocketpp never calls for upgrade requests, so any web page could open
// the toy-control socket. These tests fail without set_validate_handler().
//
// No OBS, no BLE: a FakeToys records what the protocol asks for.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <websocketpp/client.hpp>
#include <websocketpp/config/asio_no_tls_client.hpp>
#include <websocketpp/config/asio_no_tls.hpp>

#include "connect_protocol.hpp"
#include "connect_server.hpp"

using namespace lovense::connectpc;

namespace {

class FakeToys final : public ToyControl {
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
		if (toy_id != "toy1")
			return false;
		last_level = level;
		return true;
	}
	void stop_all() override { stop_all_called = true; }

	std::atomic<int> last_level{-1};
	bool stop_all_called = false;
};

using ws_client = websocketpp::client<websocketpp::config::asio_client>;

// One handshake attempt with the given Origin header. Returns the HTTP
// handshake status: 101 when accepted, the rejection status (normally 403),
// or -1 for a local setup failure. A timeout is a test failure, not a rejection.
int ws_handshake_status(int port, const std::string &origin, bool with_origin,
			const std::string &referer = "")
{
	ws_client client;
	client.init_asio();
	client.clear_access_channels(websocketpp::log::alevel::all);
	client.clear_error_channels(websocketpp::log::elevel::all);

	auto result = std::make_shared<std::promise<int>>();
	auto done = result->get_future();
	bool settled = false;

	client.set_open_handler(
		[&, result](websocketpp::connection_hdl) {
			if (!settled) {
				settled = true;
				result->set_value(101);
			}
		});
	client.set_fail_handler(
		[&, result](websocketpp::connection_hdl hdl) {
			if (!settled) {
				settled = true;
				int status = -1;
				try {
					status = client.get_con_from_hdl(hdl)
							 ->get_response()
							 .get_status_code();
				} catch (...) {
				}
				result->set_value(status);
			}
		});

	websocketpp::lib::error_code ec;
	const std::string uri =
		"ws://127.0.0.1:" + std::to_string(port) + "/ws";
	auto con = client.get_connection(uri, ec);
	if (ec)
		return -1;
	if (with_origin)
		con->replace_header("Origin", origin);
	if (!referer.empty())
		con->replace_header("Referer", referer);

	client.connect(con);
	std::thread runner([&client] {
		try {
			client.run();
		} catch (...) {
		}
	});

	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds(5);
	const bool completed =
		done.wait_until(deadline) == std::future_status::ready;
	const int status = completed ? done.get() : -1;

	// Tear down regardless: stop() unwinds run().
	try {
		client.stop_listening();
	} catch (...) {
	}
	try {
		client.stop();
	} catch (...) {
	}
	if (runner.joinable())
		runner.join();
	assert(completed && "websocket handshake timed out");
	return status;
}

// Minimal HTTP/1.1 GET over a plain POSIX socket, used for the HTTP gate.
// (Raw sockets deliberately: no asio error_code plumbing in the test.)
int http_status(int port, const std::string &path,
		const std::string &origin)
{
	const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<uint16_t>(port));
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (::connect(fd, reinterpret_cast<sockaddr *>(&addr),
		      sizeof(addr)) != 0) {
		::close(fd);
		return -1;
	}

	std::string request = "GET " + path +
			      " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
			      "Connection: close\r\n";
	if (!origin.empty())
		request += "Origin: " + origin + "\r\n";
	request += "\r\n";
	::send(fd, request.data(), request.size(), 0);

	char buf[512] = {0};
	const ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
	::close(fd);
	if (n <= 0)
		return -1;
	int status = -1;
	if (std::sscanf(buf, "HTTP/1.1 %d", &status) != 1)
		return -1;
	return status;
}

void test_ws_rejects_foreign_origin(int port)
{
	const int status = ws_handshake_status(
		port, "https://evil.example", true);
	std::cout << "ws foreign origin status=" << status << "\n";
	assert(status == 403);
}

void test_ws_rejects_untrusted_origin_forms(int port)
{
	assert(ws_handshake_status(port, "null", true) == 403);
	assert(ws_handshake_status(port, "evil.example", true) == 403);
	assert(ws_handshake_status(port, "data:text/html,x", true) == 403);
	assert(ws_handshake_status(port, "", false,
				   "https://evil.example/page") == 403);
	assert(ws_handshake_status(
		       port, "chrome-extension://abcdefghijklmnop", true,
		       "https://evil.example/page") == 403);
}

void test_ws_accepts_extension_origin(int port)
{
	assert(ws_handshake_status(
		       port, "chrome-extension://abcdefghijklmnop", true) == 101);
}

void test_ws_accepts_no_origin(int port)
{
	assert(ws_handshake_status(port, "", false) == 101);
}

void test_http_gate(int port)
{
	const int evil = http_status(port, "/GetToys", "https://evil.example");
	const int allowed = http_status(
		port, "/GetToys", "chrome-extension://abcdefghijklmnop");
	std::cout << "http evil=" << evil << " allowed=" << allowed << "\n";
	assert(evil == 403);
	assert(allowed == 200);
}

void test_control_command_over_accepted_socket(int port, FakeToys &toys)
{
	ws_client client;
	client.init_asio();
	client.clear_access_channels(websocketpp::log::alevel::all);
	client.clear_error_channels(websocketpp::log::elevel::all);

	auto opened = std::make_shared<std::promise<bool>>();
	auto done = opened->get_future();
	client.set_open_handler(
		[&, opened](websocketpp::connection_hdl) {
			opened->set_value(true);
		});
	client.set_fail_handler(
		[&, opened](websocketpp::connection_hdl) {
			opened->set_value(false);
		});

	websocketpp::lib::error_code ec;
	auto con = client.get_connection(
		"ws://127.0.0.1:" + std::to_string(port) + "/ws", ec);
	if (ec) {
		assert(false && "get_connection failed");
		return;
	}
	client.connect(con);
	std::thread runner([&client] {
		try {
			client.run();
		} catch (...) {
		}
	});

	if (done.wait_for(std::chrono::seconds(5)) !=
	    std::future_status::ready) {
		client.stop();
		if (runner.joinable())
			runner.join();
		assert(false && "control socket did not open");
		return;
	}
	assert(done.get());

	const std::string command =
		R"({"type":"101","from":"system","data":{"type":"command","data":"{\"version\":4,\"cate\":\"id\",\"id\":{\"toy1\":{\"v\":20}}}"}})";
	client.send(con, command, websocketpp::frame::opcode::text);

	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (toys.last_level != 20 &&
	       std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	assert(toys.last_level == 20);

	client.stop();
	if (runner.joinable())
		runner.join();
}

void test_restart_after_stop()
{
	ConnectServer server;
	server.set_port(0);
	assert(server.start());
	assert(server.bound_port() > 0);
	server.stop();

	server.set_port(0);
	assert(server.start());
	const int port = server.bound_port();
	assert(port > 0);
	const int status = ws_handshake_status(port, "", false);
	server.stop();
	assert(status == 101);
}

} // namespace

int main()
{
	ConnectServer server;
	FakeToys toys;
	server.set_toy(&toys);
	// Port 0 lets the kernel pick a free one, so the tests never collide
	// with a real Connect-PC instance on 20010.
	server.set_port(0);
	if (!server.start()) {
		std::cerr << "ConnectServer failed to bind\n";
		return 1;
	}
	const int port = server.bound_port();
	assert(port > 0);

	test_ws_rejects_foreign_origin(port);
	test_ws_rejects_untrusted_origin_forms(port);
	test_http_gate(port);
	test_ws_accepts_extension_origin(port);
	test_ws_accepts_no_origin(port);
	test_control_command_over_accepted_socket(port, toys);

	server.stop();
	test_restart_after_stop();
	std::cout << "connect_server tests passed\n";
	return 0;
}
