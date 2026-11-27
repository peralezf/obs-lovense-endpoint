#include "connect_protocol.hpp"

#include <cctype>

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
		try {
			out.emplace_back(it.key(), it.value()["v"].get<int>());
		} catch (...) {
		}
	}
	return out;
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
		int level = 0;
		try {
			std::string v = query_value(resource, "v");
			if (!v.empty())
				level = std::stoi(v);
		} catch (...) {
			level = 0;
		}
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
