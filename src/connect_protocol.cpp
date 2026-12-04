#include "connect_protocol.hpp"

#include <cctype>
#include <cmath>

#include <nlohmann/json.hpp>

namespace lovense {
namespace connectpc {

namespace {

using json = nlohmann::json;

std::string ok_body(const json &data)
{
	return json{{"code", 200}, {"message", "ok"}, {"data", data}}.dump();
}

std::string resource_path(const std::string &resource)
{
	return resource.substr(0, resource.find('?'));
}

std::string query_value(const std::string &resource, const std::string &key)
{
	size_t q = resource.find('?');
	if (q == std::string::npos)
		return {};
	std::string query = resource.substr(q + 1);
	size_t pos = 0;
	while (pos <= query.size()) {
		size_t amp = query.find('&', pos);
		std::string pair = query.substr(
			pos, amp == std::string::npos ? std::string::npos
						      : amp - pos);
		size_t eq = pair.find('=');
		if (eq != std::string::npos && pair.substr(0, eq) == key)
			return pair.substr(eq + 1);
		if (amp == std::string::npos)
			break;
		pos = amp + 1;
	}
	return {};
}

std::string lower(const std::string &s)
{
	std::string out = s;
	for (char &c : out)
		c = static_cast<char>(
			std::tolower(static_cast<unsigned char>(c)));
	return out;
}

// "https://extension.lovense.com/path?q=1" -> "https://extension.lovense.com".
// Returns "" when the value is not a URL at all (a bare host, the literal
// "null" that sandboxed iframes send, "data:...", ...), so the caller can
// tell "no header" apart from "header that cannot be trusted".
std::string origin_of(const std::string &url)
{
	std::string s = lower(url);
	size_t first = s.find_first_not_of(" \t");
	size_t last = s.find_last_not_of(" \t");
	if (first == std::string::npos)
		return {};
	s = s.substr(first, last - first + 1);
	size_t scheme = s.find("://");
	if (scheme == std::string::npos)
		return {};
	size_t slash = s.find('/', scheme + 3);
	if (slash != std::string::npos)
		s.resize(slash);
	// Default ports are the same origin: https://host:443 == https://host.
	if (s.rfind("https://", 0) == 0 && s.size() > 12 &&
	    s.compare(s.size() - 4, 4, ":443") == 0)
		s.resize(s.size() - 4);
	else if (s.rfind("http://", 0) == 0 && s.size() > 10 &&
		 s.compare(s.size() - 3, 3, ":80") == 0)
		s.resize(s.size() - 3);
	return s;
}

constexpr const char *kExtensionOrigin = "https://extension.lovense.com";

bool is_allowed_origin(const std::string &origin)
{
	return origin == kExtensionOrigin ||
	       origin.rfind("chrome-extension://", 0) == 0;
}

constexpr int kMaxLevel = 20;

// /Vibrate?v= is documented as 0-20. Digits only, clamped to the range (so a
// huge value cannot exceed the maximum); anything else collapses to 0, which
// is the fail-safe direction — a malformed request stops the toy rather than
// leaving it running.
int parse_level(const std::string &v)
{
	if (v.empty())
		return 0;
	int value = 0;
	for (char c : v) {
		if (!std::isdigit(static_cast<unsigned char>(c)))
			return 0;
		// Stop accumulating past the maximum: cannot overflow, and
		// the result still clamps.
		if (value <= kMaxLevel)
			value = value * 10 + (c - '0');
	}
	return value > kMaxLevel ? kMaxLevel : value;
}

json toy_entry(const ToyInfo &toy)
{
	json entry;
	entry["id"] = toy.id;
	entry["toyId"] = toy.id;
	entry["name"] = toy.model;
	entry["nickName"] = toy.model;
	entry["status"] = 1;
	entry["version"] = "1";
	entry["toyType"] = lower(toy.model);
	if (toy.battery >= 0)
		entry["battery"] = toy.battery;
	return entry;
}

} // namespace

std::vector<std::pair<std::string, int>>
parse_ws_command(const std::string &text)
{
	json outer;
	try {
		outer = json::parse(text);
	} catch (...) {
		return {};
	}
	if (!outer.is_object() || !outer.contains("type") ||
	    !outer["type"].is_string() || outer["type"] != "101")
		return {};
	if (!outer.contains("data") || !outer["data"].is_object())
		return {};
	const json &data = outer["data"];
	if (!data.contains("type") || !data["type"].is_string() ||
	    data["type"] != "command")
		return {};
	if (!data.contains("data") || !data["data"].is_string())
		return {};
	json inner;
	try {
		inner = json::parse(data["data"].get<std::string>());
	} catch (...) {
		return {};
	}
	if (!inner.is_object() || !inner.contains("id") ||
	    !inner["id"].is_object())
		return {};
	std::vector<std::pair<std::string, int>> out;
	for (auto it = inner["id"].begin(); it != inner["id"].end(); ++it) {
		if (!it.value().is_object() || !it.value().contains("v"))
			continue;
		const json &value = it.value()["v"];
		// Only numbers are meaningful. Reading the level as int
		// directly would let a float ("v":1e300) hit a checked
		// float->int conversion and hand the toy INT_MIN; clamp the
		// same way the HTTP /Vibrate parser does.
		if (!value.is_number())
			continue;
		int level = 0;
		try {
			double number = value.get<double>();
			if (!std::isfinite(number) || number <= 0.0)
				level = 0;
			else if (number >= static_cast<double>(kMaxLevel))
				level = kMaxLevel;
			else
				level = static_cast<int>(number);
		} catch (...) {
			continue;
		}
		out.emplace_back(it.key(), level);
	}
	return out;
}

bool request_origin_allowed(const std::string &origin,
			    const std::string &referer)
{
	// Absent header: not a browser page (OBS, curl, scripts). A header that
	// is present but does not parse as a URL ("null", a bare host,
	// "data:...") fails closed — that is what a sandboxed iframe or a
	// local file sends, and it can carry a hostile page's intent.
	auto allowed = [](const std::string &header) {
		if (header.empty())
			return true;
		const std::string origin = origin_of(header);
		return !origin.empty() && is_allowed_origin(origin);
	};
	return allowed(origin) && allowed(referer);
}

int handle_request(const std::string &method, const std::string &resource,
		   ToyControl *toy,
		   const std::function<void(const std::string &)> &warn,
		   std::string &body_out)
{
	const std::string path = lower(resource_path(resource));

	if (method == "OPTIONS") {
		body_out = ok_body(json::object());
		return 200;
	}
	if (path == "/gettoys" || path == "/gettoy") {
		json data = json::object();
		if (toy) {
			for (const ToyInfo &info : toy->list())
				data[info.id] = toy_entry(info);
		}
		body_out = ok_body(data);
		return 200;
	}
	if (path == "/usblist") {
		body_out = ok_body(json::array());
		return 200;
	}
	if (path == "/vibrate") {
		int level = parse_level(query_value(resource, "v"));
		std::string target = lower(query_value(resource, "t"));
		if (toy) {
			if (target.empty()) {
				// No id given: global command, drive everyone.
				toy->stop_all();
				if (level > 0)
					for (const ToyInfo &info :
					     toy->list())
						toy->set_level_for(info.id,
								   level);
			} else if (!toy->set_level_for(target, level) &&
				   warn) {
				warn("vibrate for unknown toy " + target);
			}
		}
		body_out = ok_body(json::object());
		return 200;
	}
	if (path == "/stop" || path == "/command") {
		if (toy)
			toy->stop_all();
		body_out = ok_body(json::object());
		return 200;
	}
	if (path == "/rotate" || path == "/air" || path == "/preset" ||
	    path == "/position") {
		// Only Vibrate is mapped (Diamo-class toys have no other
		// actuators); ack so the extension UI stays happy.
		body_out = ok_body(json::object());
		return 200;
	}
	body_out = json{{"code", 404}, {"message", "not found"}}.dump();
	return 404;
}

} // namespace connectpc
} // namespace lovense
