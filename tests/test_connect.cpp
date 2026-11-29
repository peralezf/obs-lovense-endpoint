// Unit tests for the Connect-PC protocol logic (no BLE, no OBS, no sockets).
// Build + run via the `test_connect` CMake target.
// The tests use assert(), and the release build types define NDEBUG, which
// would compile every check away and let a broken implementation "pass".
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <iostream>
#include <map>

#include "connect_protocol.hpp"
#include "toy_text.hpp"

using namespace lovense::connectpc;

namespace {

class FakeToys final : public ToyControl {
public:
	std::vector<ToyInfo> list() const override { return toys_; }
	bool set_level_for(const std::string &toy_id, int level) override
	{
		for (const ToyInfo &toy : toys_) {
			if (toy.id == toy_id) {
				levels_[toy_id] = level;
				last_requested_ = toy_id;
				return true;
			}
		}
		return false;
	}
	void stop_all() override
	{
		for (const ToyInfo &toy : toys_)
			levels_[toy.id] = 0;
		stop_all_called_ = true;
	}

	std::vector<ToyInfo> toys_;
	std::map<std::string, int> levels_;
	std::string last_requested_;
	bool stop_all_called_ = false;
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

FakeToys two_toys()
{
	FakeToys toys;
	ToyInfo a;
	a.id = "debb5f0b03d3";
	a.model = "Diamo";
	a.battery = 84;
	ToyInfo b;
	b.id = "aabbccddeeff";
	b.model = "Lush";
	b.battery = 91;
	toys.toys_ = {a, b};
	return toys;
}

void test_gettoys_multi()
{
	FakeToys toys = two_toys();
	std::string body;
	assert(handle_request("GET", "/GetToys?timestamp=1&from=camext", &toys,
			      nullptr, body) == 200);
	assert(body.find("debb5f0b03d3") != std::string::npos);
	assert(body.find("aabbccddeeff") != std::string::npos);
	assert(body.find("\"battery\":84") != std::string::npos);
	assert(body.find("\"battery\":91") != std::string::npos);
	assert(body.find("\"toyType\":\"lush\"") != std::string::npos);

	// No toys -> empty data map.
	FakeToys none;
	assert(handle_request("GET", "/GetToys", &none, nullptr, body) == 200);
	assert(body.find("\"data\":{}") != std::string::npos);
	std::cout << "GetToys multi OK\n";
}

void test_vibrate_routes_by_id()
{
	FakeToys toys = two_toys();
	std::string body;

	assert(handle_request("GET",
			      "/Vibrate?v=5&t=debb5f0b03d3&date=1", &toys,
			      nullptr, body) == 200);
	assert(toys.levels_["debb5f0b03d3"] == 5);
	assert(toys.levels_.count("aabbccddeeff") == 0); // untouched

	// Unknown id: acked but drives nobody.
	std::string warned;
	assert(handle_request("GET", "/Vibrate?v=9&t=ffffffffffff", &toys,
			      [&](const std::string &m) { warned = m; },
			      body) == 200);
	assert(toys.levels_.size() == 1);
	assert(warned.find("unknown toy") != std::string::npos);
	std::cout << "Vibrate routing OK\n";
}

void test_stop_hits_every_toy()
{
	FakeToys toys = two_toys();
	toys.levels_["debb5f0b03d3"] = 10;
	toys.levels_["aabbccddeeff"] = 7;
	std::string body;
	assert(handle_request("GET", "/Stop", &toys, nullptr, body) == 200);
	assert(toys.stop_all_called_);
	assert(toys.levels_["debb5f0b03d3"] == 0);
	assert(toys.levels_["aabbccddeeff"] == 0);
	std::cout << "Stop all OK\n";
}

void test_usblist_and_404()
{
	FakeToys toys;
	std::string body;
	assert(handle_request("GET", "/usbList?timestamp=1", &toys, nullptr,
			      body) == 200);
	assert(body.find("[]") != std::string::npos);
	assert(handle_request("GET", "/nope", &toys, nullptr, body) == 404);

	// OPTIONS preflight answers 200 with an empty object body.
	assert(handle_request("OPTIONS", "/GetToys", &toys, nullptr, body) ==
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
	assert(handle_request("GET", "/Stop", nullptr, nullptr, body) == 200);
	std::cout << "null toy OK\n";
}

void test_toy_text()
{
	using namespace lovense::toy;
	// The v1.2.1 cold-start reclaim regression was a colonize() bug.
	assert(normalize_id("DE:BB:5F:0B:03:D3") == "debb5f0b03d3");
	assert(normalize_id("EB-A8-97-55-18-94") == "eba897551894");
	assert(colonize("debb5f0b03d3") == "DE:BB:5F:0B:03:D3");
	assert(colonize("eba897551894") == "EB:A8:97:55:18:94");
	assert(colonize("EB:A8:97:55:18:94") == "EB:A8:97:55:18:94"); // passthrough
	assert(colonize("short") == "short");
	// Round trip: reclaim targets must be accepted by BlueZ.
	assert(normalize_id(colonize("debb5f0b03d3")) == "debb5f0b03d3");
	std::cout << "toy_text helpers OK\n";
}

void test_origin_gate()
{
	// Non-browser clients send neither header and must keep working.
	assert(request_origin_allowed("", ""));
	assert(request_origin_allowed("chrome-extension://abcdef", ""));
	assert(request_origin_allowed("https://extension.lovense.com", ""));
	assert(request_origin_allowed(
		"https://extension.lovense.com",
		"https://extension.lovense.com/popup/index.html"));
	// A page the user visits must not be able to drive a toy.
	assert(!request_origin_allowed("https://evil.example", ""));
	assert(!request_origin_allowed("", "https://evil.example/x"));
	assert(!request_origin_allowed("https://extension.lovense.com.evil",
				       ""));
	// Fail closed on headers that do not parse: sandboxed iframes and
	// file:// or data: pages send these.
	assert(!request_origin_allowed("null", ""));
	assert(!request_origin_allowed("NULL", ""));
	assert(!request_origin_allowed("evil.example", ""));
	assert(!request_origin_allowed("", "evil.example/x"));
	assert(!request_origin_allowed("data:text/html,x", ""));
	// Legitimate variants of the extension origin stay allowed.
	assert(request_origin_allowed("https://extension.lovense.com/", ""));
	assert(request_origin_allowed("HTTPS://EXTENSION.LOVENSE.COM", ""));
	assert(request_origin_allowed("https://extension.lovense.com:443",
				      ""));
	assert(request_origin_allowed(" https://extension.lovense.com\t", ""));
	std::cout << "origin gate OK\n";
}

void test_vibrate_level_parsing()
{
	FakeToys toys = two_toys();
	std::string body;
	const std::string id = "debb5f0b03d3";

	handle_request("GET", "/Vibrate?v=7&t=" + id, &toys, nullptr, body);
	// A handler that does nothing must not satisfy these: look the entry up
	// instead of letting operator[] default-insert 0.
	auto level_of = [&toys](const std::string &toy_id) {
		auto it = toys.levels_.find(toy_id);
		assert(it != toys.levels_.end());
		return it->second;
	};
	assert(level_of(id) == 7);
	// Numeric but out of range clamps to the maximum.
	handle_request("GET", "/Vibrate?v=99999999&t=" + id, &toys, nullptr,
		       body);
	assert(level_of(id) == 20);
	// An absurdly long number is still a number: it clamps, no overflow.
	handle_request("GET", "/Vibrate?v=" + std::string(400, '9') + "&t=" + id,
		       &toys, nullptr, body);
	assert(level_of(id) == 20);
	// Garbage fails safe to stop, so a malformed request cannot leave a
	// toy running.
	handle_request("GET", "/Vibrate?v=12abc&t=" + id, &toys, nullptr, body);
	assert(level_of(id) == 0);
	handle_request("GET", "/Vibrate?v=-5&t=" + id, &toys, nullptr, body);
	assert(level_of(id) == 0);
	handle_request("GET", "/Vibrate?v=nan&t=" + id, &toys, nullptr, body);
	assert(level_of(id) == 0);
	std::cout << "Vibrate level parsing OK\n";
}

} // namespace

int main()
{
	test_parse_control_command();
	test_parse_rejects_noise();
	test_parse_multi_toy();
	test_gettoys_multi();
	test_vibrate_routes_by_id();
	test_stop_hits_every_toy();
	test_usblist_and_404();
	test_null_toy_is_safe();
	test_origin_gate();
	test_vibrate_level_parsing();
	test_toy_text();
	std::cout << "all connect-protocol tests passed\n";
	return 0;
}
