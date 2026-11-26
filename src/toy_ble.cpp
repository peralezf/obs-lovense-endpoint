#include "toy_ble.hpp"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include <simpleble/SimpleBLE.h>

namespace lovense {
namespace toy {

namespace {

using namespace std::chrono_literals;

constexpr auto kScanTimeout = 8s;
constexpr auto kRetryDelay = 3s;
constexpr auto kKeepaliveInterval = 20s;
constexpr auto kWritePacing = 50ms;
constexpr auto kCoalesceInterval = 120ms;
constexpr const char *kNamePrefix = "LVS-"; // random-static MACs: match by name
constexpr int kMaxLevel = 20;

int clamp_level(int level)
{
	return level < 0 ? 0 : (level > kMaxLevel ? kMaxLevel : level);
}

// "LVS-Diamo04" -> "Diamo"; "" -> "Lovense".
std::string model_from_name(const std::string &name)
{
	const std::string prefix = kNamePrefix;
	if (name.size() <= prefix.size() ||
	    name.compare(0, prefix.size(), prefix) != 0)
		return "Lovense";
	size_t end = name.size();
	while (end > prefix.size() &&
	       std::isdigit(static_cast<unsigned char>(name[end - 1])))
		end--;
	return name.substr(prefix.size(), end - prefix.size());
}

std::string to_lower(const std::string &s)
{
	std::string out = s;
	for (char &c : out)
		c = static_cast<char>(
			std::tolower(static_cast<unsigned char>(c)));
	return out;
}

std::string normalize_id(const std::string &address)
{
	std::string out;
	for (char c : address)
		if (c != ':' && c != '-')
			out += static_cast<char>(
				std::tolower(static_cast<unsigned char>(c)));
	return out;
}

bool parse_battery(const std::string &msg, int &out)
{
	// Battery replies observed: "87", "s87" (and "battery:NN" defensively).
	std::string body = msg;
	for (const std::string &prefix : {"battery:", "s"}) {
		if (body.size() > prefix.size() && body.compare(0, prefix.size(),
								prefix) == 0) {
			body = body.substr(prefix.size());
			break;
		}
	}
	if (body.empty() || body.size() > 3)
		return false;
	for (char c : body)
		if (!std::isdigit(static_cast<unsigned char>(c)))
			return false;
	int value = std::atoi(body.c_str());
	if (value < 0 || value > 100)
		return false;
	out = value;
	return true;
}

// "R:04,DEBB5F0B03D3" / "R:04:DEBB5F0B03D3" -> "debb5f0b03d3".
bool parse_device_type(const std::string &msg, std::string &out)
{
	if (msg.compare(0, 2, "R:") != 0)
		return false;
	size_t sep = msg.find_first_of(",:", 2);
	if (sep == std::string::npos)
		return false;
	std::string id = msg.substr(sep + 1);
	id = normalize_id(id);
	if (id.size() != 12)
		return false;
	for (char c : id)
		if (!std::isxdigit(static_cast<unsigned char>(c)))
			return false;
	out = id;
	return true;
}

} // namespace

ToyManager::ToyManager() = default;

ToyManager::~ToyManager()
{
	stop();
}

void ToyManager::start()
{
	if (running_.exchange(true))
		return;
	worker_ = std::thread([this] { run_loop(); });
	coalescer_ = std::thread([this] { coalesce_loop(); });
	blog(LOG_INFO, "[Lovense toys] manager started");
}

void ToyManager::stop()
{
	if (!running_.exchange(false))
		return;
	{
		std::lock_guard<std::mutex> lock(stop_mutex_);
	}
	stop_cv_.notify_all();
	{
		std::lock_guard<std::mutex> lock(level_mutex_);
		level_dirty_ = true;
	}
	level_cv_.notify_all();
	disconnect_local();
	if (worker_.joinable())
		worker_.join();
	if (coalescer_.joinable())
		coalescer_.join();
	blog(LOG_INFO, "[Lovense toys] manager stopped");
}

State ToyManager::snapshot() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_;
}

bool ToyManager::connected() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_.connected;
}

std::string ToyManager::toy_id() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_.toy_id;
}

std::string ToyManager::model() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_.model;
}

int ToyManager::battery() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_.battery;
}

void ToyManager::set_level(int level)
{
	{
		std::lock_guard<std::mutex> lock(level_mutex_);
		target_level_ = clamp_level(level);
		level_dirty_ = true;
	}
	level_cv_.notify_all();
}

void ToyManager::coalesce_loop()
{
	while (running_) {
		int level = 0;
		{
			std::unique_lock<std::mutex> lock(level_mutex_);
			level_cv_.wait(lock, [this] {
				return level_dirty_ || !running_.load();
			});
			if (!running_)
				return;
			level = target_level_;
			level_dirty_ = false;
		}
		try {
			State snap;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				snap = state_;
			}
			if (snap.connected && level != snap.level) {
				write("Vibrate:" + std::to_string(level) + ";");
				{
					std::lock_guard<std::mutex> lock(mutex_);
					state_.level = level;
				}
				blog(LOG_INFO, "[Lovense toys] level %d", level);
			}
		} catch (const std::exception &e) {
			blog(LOG_WARNING, "[Lovense toys] vibrate failed: %s",
			     e.what());
		}
		std::this_thread::sleep_for(kCoalesceInterval);
	}
}

void ToyManager::run_loop()
{
	blog(LOG_INFO, "[Lovense toys] loop running");
	while (running_) {
		try {
			if (!ensure_connected()) {
				std::unique_lock<std::mutex> lock(stop_mutex_);
				stop_cv_.wait_for(lock, kRetryDelay,
						  [this] {
							  return !running_.load();
						  });
				continue;
			}
			// Connected: keepalive + battery refresh until the
			// link drops or we are stopped.
			while (running_) {
				{
					std::lock_guard<std::mutex> lock(mutex_);
					if (!state_.connected)
						break;
				}
				std::unique_lock<std::mutex> lock(stop_mutex_);
				stop_cv_.wait_for(lock, kKeepaliveInterval,
						  [this] {
							  return !running_.load();
						  });
				if (!running_)
					break;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					if (!state_.connected)
						break;
				} // not held across write(): write() locks mutex_
				write("Battery;");
			}
		} catch (const std::exception &e) {
			blog(LOG_WARNING, "[Lovense toys] loop error: %s",
			     e.what());
			disconnect_local();
		}
	}
}

bool ToyManager::is_lovense_name(const std::string &name)
{
	return name.rfind(kNamePrefix, 0) == 0;
}

bool ToyManager::ensure_connected()
{
	blog(LOG_DEBUG, "[Lovense toys] checking bluetooth power");
	if (!SimpleBLE::Adapter::bluetooth_enabled()) {
		blog(LOG_WARNING, "[Lovense toys] bluetooth is disabled");
		return false;
	}
	blog(LOG_DEBUG, "[Lovense toys] getting adapters");
	auto adapters = SimpleBLE::Adapter::get_adapters();
	if (adapters.empty()) {
		blog(LOG_WARNING, "[Lovense toys] no bluetooth adapter found");
		return false;
	}
	auto &adapter = adapters[0];
	blog(LOG_INFO, "[Lovense toys] scanning on %s",
	     adapter.identifier().c_str());

	adapter.scan_for(int(std::chrono::duration_cast<std::chrono::milliseconds>(
				  kScanTimeout)
				  .count()));
	auto found = adapter.scan_get_results();
	blog(LOG_INFO, "[Lovense toys] scan results: %zu", found.size());
	for (auto &peripheral : found) {
		if (is_lovense_name(peripheral.identifier()))
			return connect_peripheral(peripheral);
	}

	// Not advertising: nearly always a stale BlueZ link from a previous
	// session (bluetoothctl reports Connected: yes and the toy stays
	// silent). Drop it and rescan once — verified recovery path.
	std::string addr = last_addr_.empty() ? bluez_known_lovense_addr()
					      : last_addr_;
	if (addr.empty())
		return false;
	blog(LOG_INFO,
	     "[Lovense toys] toy not advertising; dropping stale link to %s",
	     addr.c_str());
	run_bluetoothctl({"disconnect", addr});
	adapter.scan_for(int(std::chrono::duration_cast<std::chrono::milliseconds>(
				  kScanTimeout)
				  .count()));
	for (auto &peripheral : adapter.scan_get_results()) {
		if (is_lovense_name(peripheral.identifier()))
			return connect_peripheral(peripheral);
	}
	return false;
}

bool ToyManager::connect_peripheral(SimpleBLE::Peripheral &peripheral)
{
	try {
		peripheral.set_callback_on_disconnected([this] {
			on_disconnected();
		});
		peripheral.connect();
		if (!peripheral.is_connected())
			return false;

		std::string model = model_from_name(peripheral.identifier());
		{
			std::lock_guard<std::mutex> lock(mutex_);
			peripheral_ = std::make_shared<SimpleBLE::Peripheral>(
				peripheral);
			last_addr_ = peripheral.address();
			state_.connected = true;
			state_.toy_id = normalize_id(peripheral.address());
			state_.model = model;
			state_.battery = -1;
			state_.level = 0;
			notify_buffer_.clear();
		}
		peripheral.notify(kService, kNotifyChar,
				  [this](SimpleBLE::ByteArray payload) {
					  on_notify(std::string(
						  payload.begin(),
						  payload.end()));
				  });
		write("DeviceType;");
		std::this_thread::sleep_for(150ms);
		write("Battery;");
		State snap = snapshot();
		blog(LOG_INFO,
		     "[Lovense toys] connected to %s (%s) toy_id %s",
		     peripheral.identifier().c_str(),
		     peripheral.address().c_str(), snap.toy_id.c_str());
		return true;
	} catch (const std::exception &e) {
		blog(LOG_WARNING, "[Lovense toys] connect failed: %s",
		     e.what());
		disconnect_local();
		return false;
	}
}

void ToyManager::disconnect_local()
{
	std::shared_ptr<SimpleBLE::Peripheral> peripheral;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		peripheral = peripheral_;
		peripheral_.reset();
		state_.connected = false;
		state_.level = 0;
	}
	if (peripheral) {
		try {
			peripheral->disconnect();
		} catch (...) {
		}
	}
}

void ToyManager::on_disconnected()
{
	std::lock_guard<std::mutex> lock(mutex_);
	peripheral_.reset();
	state_.connected = false;
	state_.level = 0;
	blog(LOG_INFO, "[Lovense toys] toy disconnected");
}

void ToyManager::write(const std::string &cmd)
{
	std::shared_ptr<SimpleBLE::Peripheral> peripheral;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		peripheral = peripheral_;
	}
	if (!peripheral || !peripheral->is_connected())
		throw std::runtime_error("toy not connected");

	std::lock_guard<std::mutex> pace(write_mutex_);
	SimpleBLE::ByteArray payload(cmd.begin(), cmd.end());
	try {
		peripheral->write_request(kService, kWriteChar, payload);
	} catch (...) {
		// Some firmwares only accept write-without-response.
		peripheral->write_command(kService, kWriteChar, payload);
	}
	std::this_thread::sleep_for(kWritePacing);
}

void ToyManager::on_notify(const std::string &data)
{
	std::string buffer;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		notify_buffer_ += data;
		buffer = notify_buffer_;
	}
	size_t pos;
	while ((pos = buffer.find(';')) != std::string::npos) {
		std::string msg = buffer.substr(0, pos);
		buffer.erase(0, pos + 1);
		while (!msg.empty() &&
		       (msg.back() == '\r' || msg.back() == '\n'))
			msg.pop_back();
		if (!msg.empty())
			handle_message(msg);
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		notify_buffer_ = buffer;
	}
}

void ToyManager::handle_message(const std::string &msg)
{
	std::string id;
	if (parse_device_type(msg, id)) {
		std::string previous;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			previous = state_.toy_id;
			state_.toy_id = id;
		}
		if (previous != id)
			blog(LOG_INFO, "[Lovense toys] toy id %s", id.c_str());
		return;
	}
	int battery = 0;
	if (parse_battery(msg, battery)) {
		bool changed = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			changed = state_.battery != battery;
			state_.battery = battery;
		}
		if (changed)
			blog(LOG_INFO, "[Lovense toys] battery %d%%", battery);
		return;
	}
	// "OK" acks and anything else: not worth log spam.
}

void ToyManager::run_bluetoothctl(const std::vector<std::string> &args)
{
	std::string cmd = "bluetoothctl";
	for (const auto &arg : args)
		cmd += " '" + arg + "'";
	cmd += " >/dev/null 2>&1";
	int rc = std::system(cmd.c_str());
	(void)rc;
}

std::string ToyManager::bluez_known_lovense_addr()
{
	FILE *pipe = popen("bluetoothctl devices 2>/dev/null", "r");
	if (!pipe)
		return {};
	std::string out;
	char buf[256];
	while (fgets(buf, sizeof(buf), pipe)) {
		// "Device DE:BB:5F:0B:03:D3 LVS-Diamo04"
		out += buf;
	}
	pclose(pipe);
	size_t pos = 0;
	while ((pos = out.find(kNamePrefix, pos)) != std::string::npos) {
		// Walk back to the "Device <addr> " prefix.
		size_t line_start = out.rfind('\n', pos);
		line_start = line_start == std::string::npos ? 0
							     : line_start + 1;
		if (out.compare(line_start, 7, "Device ") == 0) {
			size_t addr_start = line_start + 7;
			size_t addr_end = out.find(' ', addr_start);
			if (addr_end != std::string::npos && addr_end > pos)
				return out.substr(addr_start,
						  addr_end - addr_start);
		}
		pos += 5;
	}
	return {};
}

} // namespace toy
} // namespace lovense
