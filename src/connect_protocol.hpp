// Lovense Connect-PC protocol (127.0.0.1:20010): what the Cam extension
// talks to instead of the official Lovense Connect desktop app.
//
// Protocol captured from extension v31.6.9 against a logging stub, then
// verified live (see lovense-linux/lovense-connect-pc/README.md):
//   GET /GetToys?from=camext&email=...&live=0   polled every 3 s
//   GET /usbList?timestamp=...                  USB dongle toy list
//   GET /Vibrate?v=<0-20>&t=<toyId>&date=<ms>   tip/test vibration
//   GET /ws (websocket)                         control-link commands
// All responses are {"code":200,"message":"ok","data":...}; /GetToys data is
// a map keyed by toy id (BLE MAC, no separators, lowercase) — one entry per
// connected toy.
//
// This header is deliberately free of OBS dependencies: the same functions
// serve the plugin and the unit tests.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace lovense {
namespace connectpc {

// One connected toy as the protocol layer sees it.
struct ToyInfo {
	std::string id;    // BLE MAC without separators, lowercase
	std::string model; // "Diamo" (from the advertised LVS-<model><n> name)
	int battery = -1;  // percent, -1 unknown
};

// What the protocol handlers drive; toy::ToyManager implements it, tests
// fake it. Multi-toy by design: every command is routed by toy id.
class ToyControl {
public:
	virtual ~ToyControl() = default;
	virtual std::vector<ToyInfo> list() const = 0;
	// Route a level to one toy; false when the id is unknown.
	virtual bool set_level_for(const std::string &toy_id, int level) = 0;
	virtual void stop_all() = 0;
};

// Control-link WS command -> (toy_id, level) pairs. Wire shape (captured
// 2026-11-25): {"type":"101","from":"system",...,"data":{"type":"command",
// "data":"{\"version\":4,\"cate\":\"id\",\"id\":{\"<toyId>\":{\"v\":20}}}"}}.
// data.data is a JSON document encoded as a string; v is 0-20; the release
// command adds operateType:2 with v:0. Anything else parses to {}.
std::vector<std::pair<std::string, int>>
parse_ws_command(const std::string &text);

// True when a request's Origin/Referer belongs to the Lovense Cam extension,
// or when neither header is present (non-browser clients: OBS, curl, tests).
// A present-but-unparseable header ("null", a bare host, "data:") fails
// closed: sandboxed iframes and local files send those, and a web page must
// not be able to drive a toy just because it can reach 127.0.0.1.
bool request_origin_allowed(const std::string &origin,
			    const std::string &referer);

// One HTTP request -> response status + JSON body. toy may be null (toy
// layer down): GetToys reports no toys, vibration is a no-op ack. warn is
// called for protocol anomalies worth an OBS log line.
int handle_request(const std::string &method, const std::string &resource,
		   ToyControl *toy,
		   const std::function<void(const std::string &)> &warn,
		   std::string &body_out);

} // namespace connectpc
} // namespace lovense
