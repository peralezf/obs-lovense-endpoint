// Unit tests for the Connect-PC protocol logic (no BLE, no OBS, no sockets).
// Build + run via the `test_connect` CMake target.
#include <cassert>
#include <iostream>

#include "connect_protocol.hpp"

using namespace lovense::connectpc;

namespace {

class FakeToy final : public ToyControl {
public:
	bool connected() const override { return connected_; }
	std::string toy_id() const override { return id_; }
	std::string model() const override { return model_; }
	int battery() const override { return battery_; }
	void set_level(int level) override
	{
		levels_.push_back(level);
		last_level_ = level;
	}

	bool connected_ = false;
	std::string id_ = "debb5f0b03d3";
	std::string model_ = "Diamo";
	int battery_ = 84;
	int last_level_ = -1;
	std::vector<int> levels_;
};

const char *kControlCommand =
	"{\"data\":{\"data\":\"{\\\"version\\\":4,\\\"cate\\\":\\\"id\\\","
	"\\\"id\\\":{\\\"debb5f0b03d3\\\":{\\\"v\\\":20}}}\","
	"\"type\":\"command\"},\"sid\":\"\",\"to\":\"\",\"from\":\"system\","
	"\"type\":\"101\"}";

const char *kControlRelease =
	"{\"data\":{\"data\":\"{\\\"cate\\\":\\\"id\\\",\\\"operateType\\\":2,"
	"\\\"id\\\":{\\\"debb5f0b03d3\\\":{\\\"p\\\":0,\\\"r\\\":0,\\\"t\\\":0,"
	"\\\"v\\\":0}},\\\"version\\\":4}\",\"type\":\"command\"},"
	"\"sid\":\"\",\"to\":\"\",\"from\":\"system\",\"type\":\"101\"}";

void test_parse_control_command()
{
	auto cmds = parse_ws_command(kControlCommand);
	assert(cmds.size() == 1);
	assert(cmds[0].first == "debb5f0b03d3");
	assert(cmds[0].second == 20);

	auto release = parse_ws_command(kControlRelease);
	assert(release.size() == 1);
	assert(release[0].second == 0);
	std::cout << "parse_ws_command: control/release OK\n";
}

void test_parse_rejects_noise()
{
	assert(parse_ws_command("{\"type\":\"103\"}").empty());
	assert(parse_ws_command("not json at all").empty());
	assert(parse_ws_command("").empty());
	assert(parse_ws_command("{\"type\":\"101\",\"data\":{\"type\":\"x\"}}")
		       .empty());
	std::cout << "parse_ws_command: rejects noise OK\n";
}

void test_parse_multi_toy()
{
	std::string payload =
		"{\"type\":\"101\",\"data\":{\"type\":\"command\",\"data\":"
		"\"{\\\"id\\\":{\\\"aaa\\\":{\\\"v\\\":3},\\\"bbb\\\":"
		"{\\\"v\\\":7}}}\"}}";
	auto cmds = parse_ws_command(payload);
	assert(cmds.size() == 2);
	std::cout << "parse_ws_command: multi-toy OK\n";
}

void test_gettoys()
{
	FakeToy toy;
	std::string body;

	toy.connected_ = false;
	assert(handle_request("GET", "/GetToys?timestamp=1&from=camext", &toy,
			      nullptr, body) == 200);
	assert(body.find("\"data\":{}") != std::string::npos);

	toy.connected_ = true;
	assert(handle_request("GET", "/GetToys?timestamp=1", &toy, nullptr,
			      body) == 200);
	assert(body.find("debb5f0b03d3") != std::string::npos);
	assert(body.find("\"battery\":84") != std::string::npos);
	assert(body.find("\"toyType\":\"diamo\"") != std::string::npos);
	std::cout << "GetToys OK\n";
}

void test_vibrate_and_stop()
{
	FakeToy toy;
	toy.connected_ = true;
	std::string body;

	assert(handle_request("GET",
			      "/Vibrate?v=5&t=debb5f0b03d3&date=1", &toy,
			      nullptr, body) == 200);
	assert(toy.last_level_ == 5);

	// A foreign toy id must not drive our toy.
	assert(handle_request("GET", "/Vibrate?v=9&t=aaaaaaaaaaaa", &toy,
			      nullptr, body) == 200);
	assert(toy.last_level_ == 5);

	assert(handle_request("GET", "/Stop", &toy, nullptr, body) == 200);
	assert(toy.last_level_ == 0);
	std::cout << "Vibrate/Stop OK\n";
}

void test_usblist_and_404()
{
	FakeToy toy;
	std::string body;
	assert(handle_request("GET", "/usbList?timestamp=1", &toy, nullptr,
			      body) == 200);
	assert(body.find("[]") != std::string::npos);
	assert(handle_request("GET", "/nope", &toy, nullptr, body) == 404);

	// OPTIONS preflight answers 200 with an empty object body.
	assert(handle_request("OPTIONS", "/GetToys", &toy, nullptr, body) ==
	       200);
	std::cout << "usbList/404/OPTIONS OK\n";
}

void test_null_toy_is_safe()
{
	std::string body;
	assert(handle_request("GET", "/GetToys", nullptr, nullptr, body) ==
	       200);
	assert(body.find("\"data\":{}") != std::string::npos);
	assert(handle_request("GET", "/Vibrate?v=5", nullptr, nullptr, body) ==
	       200);
	std::cout << "null toy OK\n";
}

} // namespace

int main()
{
	test_parse_control_command();
	test_parse_rejects_noise();
	test_parse_multi_toy();
	test_gettoys();
	test_vibrate_and_stop();
	test_usblist_and_404();
	test_null_toy_is_safe();
	std::cout << "all connect-protocol tests passed\n";
	return 0;
}
