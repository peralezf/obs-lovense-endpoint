// Toy-id text helpers, OBS-free so unit tests can cover them directly.
// (The v1.2.1 cold-start reclaim regression was exactly a colonize() bug —
// these get tested in tests/test_connect.cpp now.)
#pragma once

#include <cctype>
#include <string>

namespace lovense {
namespace toy {

// Strip separators, lowercase: "DE:BB:5F:0B:03:D3" -> "debb5f0b03d3".
inline std::string normalize_id(const std::string &address)
{
	std::string out;
	for (char c : address)
		if (c != ':' && c != '-')
			out += static_cast<char>(
				std::tolower(static_cast<unsigned char>(c)));
	return out;
}

// "debb5f0b03d3" -> "DE:BB:5F:0B:03:D3" (bluetoothctl format; BlueZ device
// paths use the upper-case form). Passes anything else through unchanged.
inline std::string colonize(const std::string &id)
{
	if (id.size() != 12)
		return id;
	std::string out;
	for (size_t i = 0; i < id.size(); i += 2) {
		if (i)
			out += ':';
		out += id.substr(i, 2);
	}
	for (char &c : out)
		c = static_cast<char>(
			std::toupper(static_cast<unsigned char>(c)));
	return out;
}

} // namespace toy
} // namespace lovense
