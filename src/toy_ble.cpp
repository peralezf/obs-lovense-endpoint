#include "toy_ble.hpp"
#include "toy_text.hpp"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>

#include <simpleble/SimpleBLE.h>

namespace lovense {
namespace toy {

namespace {

using namespace std::chrono_literals;

constexpr auto kScanTimeout = 8s;
constexpr auto kRetryDelay = 3s;
constexpr auto kKeepaliveInterval = 20s;
constexpr auto kWritePacing = 50ms;
constexpr auto kErrorBackoff = 1s;
constexpr auto kIdleScanInterval = 10s;
// Persistent scan-loop failure (bluetoothd absent): re-warn at most this
// often instead of every retry.
constexpr auto kScanErrorLogInterval = 60s;
// popen throttle for `bluetoothctl devices Connected` (stale-link
// reclaim): refresh the cached list at most this often, keep the last
// result between refreshes.
constexpr auto kBlueZListRefresh = 5min;
constexpr const char *kNamePrefix = "LVS-"; // random-static MACs: match by name
constexpr int kMaxLevel = 20;
// A hung link never delivers the disconnect signal; after this many
// consecutive failed worker cycles the link is given up on entirely.
constexpr int kMaxWriteFailures = 5;
// A notify stream that never frames (';') must not grow the buffer without
// bound: one wedged firmware would eat memory for the rest of a 24/7 run.
constexpr size_t kMaxNotifyBuffer = 4096;
// An address stops being a stale-link-reclaim target this long after its
// last sighting. Reclaim attempts run every scan cycle while idle (~10 s),
// so 10 min leaves ample room for a genuine stale link to be dropped; a
// reclaimed toy re-advertises within seconds and is re-stamped. Without
// the TTL a MAC seen once (powered-off toy, neighbor's device) gets a
// bluetoothctl fork + INFO log every minute forever.
constexpr auto kKnownAddrTTL = 10min;

// Lovense GATT families: legacy toys use 5230xxxxx (Diamo04), newer
// generations use 5330xxxxx (Lush129). Same structure, same ASCII protocol.
struct GattFamily {
	const char *service;
	const char *write_char;
	const char *notify_char;
};
const GattFamily kFamilies[] = {
	{"52300001-0023-4bd4-bbd5-a6920e4c5653",
	 "52300002-0023-4bd4-bbd5-a6920e4c5653",
	 "52300003-0023-4bd4-bbd5-a6920e4c5653"},
	{"53300001-0023-4bd4-bbd5-a6920e4c5653",
	 "53300002-0023-4bd4-bbd5-a6920e4c5653",
	 "53300003-0023-4bd4-bbd5-a6920e4c5653"},
};
constexpr size_t kFamilyCount = sizeof(kFamilies) / sizeof(kFamilies[0]);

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

bool parse_battery(const std::string &msg, int &out)
{
	// Battery replies observed: "87", "s87" (and "battery:NN" defensively).
	std::string body = msg;
	for (const std::string prefix : {"battery:", "s"}) {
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

void run_bluetoothctl(const std::vector<std::string> &args)
{
	std::string cmd = "bluetoothctl";
	for (const auto &arg : args)
		cmd += " '" + arg + "'";
	cmd += " >/dev/null 2>&1";
	int rc = std::system(cmd.c_str());
	(void)rc;
}

// "R:04,DEBB5F0B03D3" / "R:04:DEBB5F0B03D3" -> "debb5f0b03d3";
// new-gen toys answer "S:129:EBA897551894" instead.
bool parse_device_type(const std::string &msg, std::string &out)
{
	size_t value_start = std::string::npos;
	if (msg.compare(0, 2, "R:") == 0) {
		size_t sep = msg.find_first_of(",:", 2);
		if (sep == std::string::npos)
			return false;
		value_start = sep + 1;
	} else if (msg.compare(0, 2, "S:") == 0) {
		size_t sep = msg.find(':', 2);
		if (sep == std::string::npos)
			return false;
		value_start = sep + 1;
	} else {
		return false;
	}
	std::string id = normalize_id(msg.substr(value_start));
	if (id.size() != 12)
		return false;
	for (char c : id)
		if (!std::isxdigit(static_cast<unsigned char>(c)))
			return false;
	out = id;
	return true;
}

} // namespace

// ---- Toy -------------------------------------------------------------------

Toy::Toy(std::string address) : address_(std::move(address)) {}

Toy::~Toy()
{
	shutdown();
}

bool Toy::connect(SimpleBLE::Peripheral peripheral)
{
	try {
		peripheral.set_callback_on_disconnected([this] {
			auto self = shared_from_this(); // survive the callback
			// Copy the callback under the lock: shutdown() may
			// clear it concurrently, and invoking a std::function
			// while another thread reassigns it is a data race.
			std::function<void(const std::string &)> cb;
			bool was_connected;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				was_connected = state_.connected;
				peripheral_ = SimpleBLE::Peripheral();
				have_peripheral_ = false;
				state_.connected = false;
				state_.level = 0;
				cb = on_dead_;
			}
			// The connect-retry cycles fire this callback for a
			// toy that never got connected; only report a real
			// drop.
			if (was_connected)
				blog(LOG_INFO,
				     "[Lovense toys] %s disconnected",
				     address_.c_str());
			// Invoked OUTSIDE the lock, and it must only
			// unregister (never join/shutdown) — all SimpleBLE
			// callbacks share one dispatch thread that also
			// completes our in-flight GATT writes.
			if (cb)
				cb(address_);
		});

		// Service discovery can lag or stall on first contact (Lush129
		// hit both: notify() before services resolved, then nothing).
		// Retry the whole cycle; always drop the link on failure so
		// the toy re-advertises, and clear BlueZ's cached GATT db
		// between cycles — a stale cache served an EMPTY vendor table
		// for the Lush until the device object was removed.
		size_t family = SIZE_MAX;
		for (int cycle = 0; cycle < 3 && family == SIZE_MAX; cycle++) {
			if (cycle > 0) {
				try {
					peripheral.disconnect();
				} catch (...) {
				}
				run_bluetoothctl({"remove", address_});
				std::this_thread::sleep_for(1s);
			}
			try {
				peripheral.connect();
			} catch (const std::exception &e) {
				blog(LOG_WARNING,
				     "[Lovense toys] %s connect attempt %d: %s",
				     address_.c_str(), cycle + 1, e.what());
				continue;
			}
			if (!peripheral.is_connected())
				continue;
			for (int wait = 0; wait < 30 && family == SIZE_MAX;
			     wait++) {
				for (auto &service : peripheral.services())
					for (size_t f = 0; f < kFamilyCount;
					     f++)
						if (service.uuid() ==
						    kFamilies[f].service)
							family = f;
				if (family == SIZE_MAX)
					std::this_thread::sleep_for(200ms);
			}
			if (family == SIZE_MAX)
				blog(LOG_WARNING,
				     "[Lovense toys] %s services unresolved on attempt %d",
				     address_.c_str(), cycle + 1);
		}
		if (family == SIZE_MAX) {
			try {
				peripheral.disconnect();
			} catch (...) {
			}
			throw std::runtime_error(
				"Lovense service not found after connect");
		}

		{
			std::lock_guard<std::mutex> lock(mutex_);
			peripheral_ = peripheral;
			have_peripheral_ = true;
			family_ = family;
			state_.connected = true;
			state_.id = address_;
			state_.model = model_from_name(peripheral.identifier());
			state_.battery = -1;
			state_.level = 0;
			notify_buffer_.clear();
			notify_overflowed_ = false;
		}
		// Same survival pattern as the disconnect callback: the
		// dispatch thread may still be inside this lambda when the
		// last owner drops the Toy.
		auto self = shared_from_this(); // survive the callback
		peripheral.notify(kFamilies[family].service,
				  kFamilies[family].notify_char,
				  [self](SimpleBLE::ByteArray payload) {
					  self->on_notify(std::string(
						  payload.begin(),
						  payload.end()));
				  });
		write("DeviceType;");
		std::this_thread::sleep_for(150ms);
		write("Battery;");
		stop_ = false;
		worker_ = std::thread([this] { worker_loop(); });
		blog(LOG_INFO,
		     "[Lovense toys] connected to %s (%s) toy_id %s",
		     peripheral.identifier().c_str(),
		     peripheral.address().c_str(), address_.c_str());
		return true;
	} catch (const std::exception &e) {
		blog(LOG_WARNING, "[Lovense toys] connect failed for %s: %s",
		     address_.c_str(), e.what());
		// A failure after peripheral.connect() succeeded (service
		// discovery, notify setup, first writes) must not leak the
		// BlueZ link: the local Peripheral dies here, but the
		// connection it holds does not. disconnect() fires the
		// disconnect callback synchronously — on_dead_ is not set
		// yet and no lock is held here, so the callback only resets
		// state under mutex_. No-op (throws) when never connected.
		try {
			peripheral.disconnect();
		} catch (...) {
		}
		return false;
	}
}

void Toy::shutdown()
{
	// Idempotent and concurrency-safe: the scanner thread, the reap
	// drain and ToyManager::stop() can all end up here, and two
	// concurrent join()s on the same std::thread are UB.
	std::lock_guard<std::mutex> guard(shutdown_mutex_);
	stop_ = true;
	{
		std::lock_guard<std::mutex> lock(level_mutex_);
		level_dirty_ = true;
	}
	level_cv_.notify_all();
	std::thread worker;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		worker = std::move(worker_);
	}
	if (worker.joinable())
		worker.join();
	SimpleBLE::Peripheral peripheral;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		peripheral = peripheral_;
		peripheral_ = SimpleBLE::Peripheral();
		have_peripheral_ = false;
		state_.connected = false;
		state_.level = 0;
	}
	if (peripheral.initialized()) {
		try {
			peripheral.disconnect();
		} catch (...) {
		}
	}
	// Drop the manager callback. It only holds weak references now (the
	// teardown guard), but clearing it keeps the Toy free of a dangling
	// manager pointer until its destructor runs.
	std::lock_guard<std::mutex> lock(mutex_);
	on_dead_ = nullptr;
}

void Toy::set_on_dead(
	std::function<void(const std::string &address)> callback)
{
	std::lock_guard<std::mutex> lock(mutex_);
	on_dead_ = std::move(callback);
}

State Toy::snapshot() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return state_;
}

void Toy::set_level(int level)
{
	{
		std::lock_guard<std::mutex> lock(level_mutex_);
		target_level_ = clamp_level(level);
		level_dirty_ = true;
	}
	level_cv_.notify_all();
}

void Toy::worker_loop()
{
	while (!stop_) {
		bool dirty = false;
		{
			std::unique_lock<std::mutex> lock(level_mutex_);
			level_cv_.wait_for(lock, kKeepaliveInterval,
					   [this] {
						   return level_dirty_ ||
							  stop_.load();
					   });
			dirty = level_dirty_;
			level_dirty_ = false;
		}
		if (stop_)
			break;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (!state_.connected)
				break;
		}
		const bool was_level_write = dirty;
		try {
			if (dirty) {
				// Read the target under level_mutex_ together
				// with the dirty flag: an unlocked read could
				// lose a just-arrived stop command.
				int target;
				{
					std::lock_guard<std::mutex> lock(
						level_mutex_);
					target = target_level_;
				}
				State snap = snapshot();
				if (snap.connected && target != snap.level) {
					write("Vibrate:" + std::to_string(target) +
					      ";");
					{
						std::lock_guard<std::mutex>
							lock(mutex_);
						state_.level = target;
					}
					blog(LOG_INFO,
					     "[Lovense toys] %s level %d",
					     address_.c_str(), target);
				}
				// Slider floods re-wake us instantly; pace
				// the loop so BLE sees <= one write per
				// kWritePacing.
				std::this_thread::sleep_for(kWritePacing);
			} else {
				write("Battery;"); // keepalive + battery
			}
			write_failures_ = 0;
		} catch (const std::exception &e) {
			// A transient GATT error (e.g. BlueZ "In Progress"
			// during a scan) must not kill the worker: an absent
			// worker means the toy can never be stopped. Only a
			// real disconnect ends the loop.
			auto now = std::chrono::steady_clock::now();
			if (now - last_warn_ > 10s) {
				last_warn_ = now;
				blog(LOG_WARNING,
				     "[Lovense toys] %s worker error: %s",
				     address_.c_str(), e.what());
			}
			if (!snapshot().connected) {
				blog(LOG_WARNING,
				     "[Lovense toys] %s worker exiting (disconnected)",
				     address_.c_str());
				break;
			}
			if (was_level_write) {
				// The write may have been lost — retry it,
				// otherwise a failed Vibrate:0 leaves the toy
				// running until the next command arrives.
				std::lock_guard<std::mutex> lock(level_mutex_);
				level_dirty_ = true;
			}
			// A hung link never fires the disconnect callback:
			// the worker would retry writes forever while the toy
			// stays managed (blocked from re-spawn AND skipped by
			// stale-link reclaim). Give up on the link after
			// kMaxWriteFailures consecutive failed cycles, using
			// the same dead path as the disconnect callback —
			// unregister + park for reaping, never join/shutdown
			// (the worker must not join itself; the scanner reaps).
			if (++write_failures_ >= kMaxWriteFailures) {
				blog(LOG_WARNING,
				     "[Lovense toys] %s link dead after %d failed write cycles",
				     address_.c_str(), write_failures_);
				std::function<void(const std::string &)> cb;
				{
					std::lock_guard<std::mutex> lock(
						mutex_);
					state_.connected = false;
					state_.level = 0;
					cb = on_dead_;
				}
				if (cb)
					cb(address_);
				break;
			}
			std::this_thread::sleep_for(kErrorBackoff);
		}
	}
}

void Toy::write(const std::string &cmd)
{
	SimpleBLE::Peripheral peripheral;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		peripheral = peripheral_;
	}
	if (!peripheral.initialized() || !peripheral.is_connected())
		throw std::runtime_error("toy not connected");

	std::lock_guard<std::mutex> pace(write_mutex_);
	SimpleBLE::ByteArray payload(cmd.begin(), cmd.end());
	try {
		peripheral.write_request(kFamilies[family_].service,
					 kFamilies[family_].write_char,
					 payload);
	} catch (...) {
		// Some firmwares only accept write-without-response.
		peripheral.write_command(kFamilies[family_].service,
					 kFamilies[family_].write_char,
					 payload);
	}
	std::this_thread::sleep_for(kWritePacing);
}

void Toy::on_notify(const std::string &data)
{
	// Single buffer under lock; handle_message runs unlocked between
	// messages. BlueZ delivers on one D-Bus thread today, but a
	// copy-under-lock/process/write-back-under-lock pair would lose data
	// if that ever changed.
	std::unique_lock<std::mutex> lock(mutex_);
	notify_buffer_ += data;
	if (notify_buffer_.size() > kMaxNotifyBuffer) {
		// Un-framed flood (no ';' ever arrives): drop the buffer
		// instead of growing it without bound. One WARN per episode;
		// the flag resets when a framed message arrives again.
		if (!notify_overflowed_) {
			notify_overflowed_ = true;
			blog(LOG_WARNING,
			     "[Lovense toys] %s notify flood without framing, dropping buffer",
			     address_.c_str());
		}
		notify_buffer_.clear();
		return;
	}
	size_t pos;
	while ((pos = notify_buffer_.find(';')) != std::string::npos) {
		std::string msg = notify_buffer_.substr(0, pos);
		notify_buffer_.erase(0, pos + 1);
		while (!msg.empty() &&
		       (msg.back() == '\r' || msg.back() == '\n'))
			msg.pop_back();
		if (msg.empty())
			continue;
		notify_overflowed_ = false;
		lock.unlock();
		handle_message(msg);
		lock.lock();
	}
}

void Toy::handle_message(const std::string &msg)
{
	std::string id;
	if (parse_device_type(msg, id)) {
		std::string previous;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			previous = state_.id;
			state_.id = id;
		}
		if (previous != id)
			blog(LOG_INFO, "[Lovense toys] toy id %s (%s)",
			     id.c_str(), address_.c_str());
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
			blog(LOG_INFO, "[Lovense toys] %s battery %d%%",
			     address_.c_str(), battery);
		return;
	}
	// "OK" acks and anything else: not worth log spam.
}

// ---- ToyManager ------------------------------------------------------------

ToyManager::ToyManager() = default;

ToyManager::~ToyManager()
{
	try {
		stop();
	} catch (...) {
		// join() can throw (std::system_error). Escaping a destructor
		// would terminate OBS during unload; the threads are already
		// signalled, so log and continue.
		blog(LOG_WARNING,
		     "[Lovense toys] manager stop failed during teardown");
	}
	// Close the teardown window: a SimpleBLE callback that already
	// copied its handler may still be headed for remove_toy(). It must
	// hold this mutex, so flipping alive here either waits for that
	// call to finish or makes it a no-op.
	std::lock_guard<std::mutex> lock(lifetime_->mutex);
	lifetime_->alive = false;
}

void ToyManager::start()
{
	if (running_.exchange(true))
		return;
	scanner_ = std::thread([this] { scan_loop(); });
	blog(LOG_INFO, "[Lovense toys] manager started");
}

void ToyManager::stop()
{
	if (!running_.exchange(false))
		return;
	scan_cv_.notify_all();
	if (scanner_.joinable())
		scanner_.join();
	std::vector<std::shared_ptr<Toy>> all;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto &kv : toys_)
			all.push_back(kv.second);
		toys_.clear();
		all.insert(all.end(), reap_.begin(), reap_.end());
		reap_.clear();
	}
	for (auto &toy : all)
		toy->shutdown();
	blog(LOG_INFO, "[Lovense toys] manager stopped");
}

std::vector<connectpc::ToyInfo> ToyManager::list() const
{
	std::vector<connectpc::ToyInfo> out;
	std::lock_guard<std::mutex> lock(mutex_);
	for (auto &kv : toys_) {
		State snap = kv.second->snapshot();
		if (!snap.connected)
			continue;
		connectpc::ToyInfo info;
		info.id = snap.id;
		info.model = snap.model;
		info.battery = snap.battery;
		out.push_back(std::move(info));
	}
	return out;
}

std::vector<State> ToyManager::snapshot_all() const
{
	std::vector<State> out;
	std::lock_guard<std::mutex> lock(mutex_);
	for (auto &kv : toys_) {
		State snap = kv.second->snapshot();
		if (snap.connected)
			out.push_back(std::move(snap));
	}
	return out;
}

size_t ToyManager::connected_count() const
{
	// Count live connections, not registry entries: toys_ also holds a
	// toy while spawn_toy() is still inside connect(), and reporting
	// that as connected contradicts list()/snapshot_all() (the /GetToys
	// and dock views).
	std::lock_guard<std::mutex> lock(mutex_);
	size_t count = 0;
	for (auto &kv : toys_)
		if (kv.second->snapshot().connected)
			++count;
	return count;
}

bool ToyManager::set_level_for(const std::string &toy_id, int level)
{
	std::shared_ptr<Toy> toy;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = toys_.find(normalize_id(toy_id));
		if (it == toys_.end())
			return false;
		toy = it->second;
	}
	if (!toy->snapshot().connected)
		return false;
	toy->set_level(level);
	return true;
}

void ToyManager::stop_all()
{
	std::vector<std::shared_ptr<Toy>> all;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto &kv : toys_)
			all.push_back(kv.second);
	}
	for (auto &toy : all)
		if (toy->snapshot().connected)
			toy->set_level(0);
}

bool ToyManager::is_lovense_name(const std::string &name)
{
	return name.rfind(kNamePrefix, 0) == 0;
}

void ToyManager::scan_loop()
{
	blog(LOG_INFO, "[Lovense toys] scan loop running");
	// BT-down logging is transition-gated: an adapter that stays off
	// would otherwise WARN every pass (3-5 s) forever. Scanner-thread
	// locals — scan_loop is single-threaded.
	bool bt_down_logged = false;
	std::chrono::steady_clock::time_point last_scan_error_log{};
	while (running_) {
		try {
			// Parked toys are joined here, before a scan can see
			// their address as unmanaged again. Re-opening the
			// link while the old worker still holds it yields a
			// duplicate BlueZ connection; and the adapter-off /
			// no-adapter paths below would otherwise park a toy
			// (and its worker thread) for as long as Bluetooth
			// stays down.
			reap_dead();
			if (!SimpleBLE::Adapter::bluetooth_enabled()) {
				if (!bt_down_logged) {
					blog(LOG_WARNING,
					     "[Lovense toys] bluetooth is disabled");
					bt_down_logged = true;
				}
				std::unique_lock<std::mutex> lock(scan_mutex_);
				scan_cv_.wait_for(lock, 5s, [this] {
					return !running_.load();
				});
				continue;
			}
			auto adapters = SimpleBLE::Adapter::get_adapters();
			if (adapters.empty()) {
				if (!bt_down_logged) {
					blog(LOG_WARNING,
					     "[Lovense toys] no bluetooth adapter found");
					bt_down_logged = true;
				}
				std::unique_lock<std::mutex> lock(scan_mutex_);
				scan_cv_.wait_for(lock, 5s, [this] {
					return !running_.load();
				});
				continue;
			}
			if (bt_down_logged) {
				// Recovered from a BT-down episode.
				blog(LOG_INFO,
				     "[Lovense toys] bluetooth adapter available");
				bt_down_logged = false;
			}
			auto &adapter = adapters[0];
			adapter.scan_for(
				int(std::chrono::duration_cast<
				    std::chrono::milliseconds>(kScanTimeout)
					    .count()));
			auto results = adapter.scan_get_results();

			std::vector<SimpleBLE::Peripheral> candidates;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				connected_any_ = false;
				for (auto &kv : toys_)
					if (kv.second->snapshot().connected)
						connected_any_ = true;
			}

			for (auto &peripheral : results) {
				if (!is_lovense_name(peripheral.identifier()))
					continue;
				std::string addr =
					normalize_id(peripheral.address());
				{
					std::lock_guard<std::mutex> lock(
						mutex_);
					// Insert-or-stamp: the sighting time
					// drives the reclaim-target TTL.
					known_addrs_[addr] =
						std::chrono::steady_clock::now();
					if (toys_.count(addr))
						continue; // already managed
				}
				candidates.push_back(peripheral);
			}
			// A disconnect during the scan parks the toy while its
			// address stops being managed again — reap it before
			// spawning, or the same toy gets two links.
			reap_dead();
			for (auto &peripheral : candidates)
				spawn_toy(peripheral);
			reap_dead(); // join/shutdown off the dispatch thread

			blog(LOG_DEBUG,
			     "[Lovense toys] scan: %zu results, %zu toy(s) connected",
			     results.size(), connected_count());

			// Stale-link reclaim runs whenever a scan yields no
			// new LVS- candidates, even while other toys are
			// connected — a zombie link on one toy must not block
			// it from re-advertising.
			if (candidates.empty())
				reclaim_stale_links();

			std::unique_lock<std::mutex> lock(scan_mutex_);
			scan_cv_.wait_for(
				lock,
				(connected_any_ ? kIdleScanInterval
						: kRetryDelay),
				[this] { return !running_.load(); });
		} catch (const std::exception &e) {
			// A persistent failure (bluetoothd absent) lands here
			// every kRetryDelay; warn at most once a minute.
			auto now = std::chrono::steady_clock::now();
			if (now - last_scan_error_log >
			    kScanErrorLogInterval) {
				last_scan_error_log = now;
				blog(LOG_WARNING,
				     "[Lovense toys] scan error: %s", e.what());
			}
			std::unique_lock<std::mutex> lock(scan_mutex_);
			scan_cv_.wait_for(lock, kRetryDelay, [this] {
				return !running_.load();
			});
		}
	}
}

std::function<void(const std::string &)>
ToyManager::dead_callback(std::shared_ptr<Toy> toy)
{
	// `this` is only dereferenced while holding lifetime_->mutex with
	// alive == true, which the destructor cannot invalidate until the
	// callback returns.
	std::weak_ptr<ManagerLifetime> life = lifetime_;
	std::weak_ptr<Toy> weak_toy = toy;
	return [this, life, weak_toy](const std::string &address) {
		auto guard = life.lock();
		auto self = weak_toy.lock();
		if (!guard || !self)
			return;
		std::lock_guard<std::mutex> lock(guard->mutex);
		if (!guard->alive)
			return;
		remove_toy(address, self);
	};
}

void ToyManager::spawn_toy(SimpleBLE::Peripheral peripheral)
{
	auto toy = std::make_shared<Toy>(normalize_id(peripheral.address()));
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (toys_.count(toy->address()))
			return;
		toys_[toy->address()] = toy;
	}
	if (!toy->connect(peripheral)) {
		remove_toy(toy->address(), toy);
		reap_dead();
		return;
	}
	// Manager-side dead handler, set only AFTER a successful connect:
	// SimpleBLE fires the disconnect callback synchronously from
	// disconnect(), so the connect-retry cycles (which call
	// disconnect() themselves) would otherwise unregister the toy
	// mid-connect and orphan it if a later cycle succeeded.
	toy->set_on_dead(dead_callback(toy));
	if (!toy->snapshot().connected) {
		// Raced: the toy dropped between connect() and callback
		// registration — no callback will fire, so clean up here.
		remove_toy(toy->address(), toy);
		reap_dead();
	}
}

void ToyManager::remove_toy(const std::string &address,
			    std::shared_ptr<Toy> keep_alive)
{
	// Unregister + park for reaping only. This runs on the SimpleBLE
	// dispatch thread, which is ALSO the thread that completes in-flight
	// GATT writes — calling shutdown()/join() here could deadlock for up
	// to 30 s (a worker write waiting for a reply this thread must
	// deliver). The scanner thread reaps (shutdown + join) instead, and
	// reaping is what clears on_dead_ (which holds a shared_ptr — the
	// alternative is leaking every disconnected toy).
	{
		std::lock_guard<std::mutex> lock(mutex_);
		// Identity check, not a plain key erase: while this toy's
		// disconnect event was in flight, a reconnect may already
		// have spawned a NEW Toy under the same address (BlueZ scan
		// results lag the drop). Erasing by key alone would
		// unregister the successor and orphan it — managed by
		// nothing, invisible to /GetToys and the dock, holding its
		// link until the toy is power-cycled.
		auto it = toys_.find(address);
		if (it != toys_.end() && it->second == keep_alive)
			toys_.erase(it);
		// Recompute from the live states: a toy that is registered
		// but still mid-connect (spawn_toy inserts before connect()
		// finishes) must not count as connected — it would stretch
		// the idle scan interval and over-report the count.
		connected_any_ = false;
		for (auto &kv : toys_)
			if (kv.second->snapshot().connected)
				connected_any_ = true;
		if (keep_alive)
			reap_.push_back(std::move(keep_alive));
	}
}

void ToyManager::reap_dead()
{
	// Runs on the scanner thread only (or after the scanner is joined in
	// stop()): shutdown() may block on joins and GATT timeouts, which is
	// exactly why the dispatch thread must never end up here.
	std::vector<std::shared_ptr<Toy>> dead;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		dead.swap(reap_);
	}
	for (auto &toy : dead)
		toy->shutdown();
}

void ToyManager::reclaim_stale_links()
{
	// A toy that is not advertising while unmanaged is nearly always
	// holding a stale BlueZ link from a previous session (bluetoothctl
	// reports Connected: yes and the toy stays silent). Drop it and
	// rescan — verified recovery. Never touch managed (healthy) toys.
	// Candidates are the addresses seen this session MERGED with BlueZ's
	// connected-device list, so a stale link is found even after another
	// toy already connected (multi-toy cold start). The popen forks, so
	// it must not run under the lock — that would stall /GetToys,
	// /Vibrate and the dock behind it — and it is throttled to
	// kBlueZListRefresh; the last list is kept between refreshes.
	std::vector<std::string> known;
	std::vector<std::string> bluez;
	bool refresh_bluez = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		// Prune addresses not seen advertising within kKnownAddrTTL:
		// a vanished MAC must not be re-targeted every minute
		// forever. Live stale links re-enter the set the moment the
		// toy re-advertises; cold-start links (silent since the last
		// session) come from the BlueZ list below instead.
		const auto now = std::chrono::steady_clock::now();
		for (auto it = known_addrs_.begin();
		     it != known_addrs_.end();) {
			if (now - it->second > kKnownAddrTTL)
				it = known_addrs_.erase(it);
			else {
				known.push_back(it->first);
				++it;
			}
		}
		bluez = bluez_connected_;
		refresh_bluez = now - bluez_connected_ts_ > kBlueZListRefresh;
	}
	if (refresh_bluez) {
		bluez = bluez_connected_lovense_addrs();
		std::lock_guard<std::mutex> lock(mutex_);
		bluez_connected_ = bluez;
		bluez_connected_ts_ = std::chrono::steady_clock::now();
	}
	// Duplicates are harmless: the per-address throttle below dedupes.
	known.insert(known.end(), bluez.begin(), bluez.end());
	std::vector<std::string> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		// Prune stale throttle entries so the map cannot grow
		// without bound.
		const auto now = std::chrono::steady_clock::now();
		for (auto it = reclaim_attempts_.begin();
		     it != reclaim_attempts_.end();) {
			if (now - it->second > 1h)
				it = reclaim_attempts_.erase(it);
			else
				++it;
		}
		for (const std::string &addr : known) {
			std::string key = addr;
			// normalize: strip separators
			std::string norm;
			for (char c : key)
				if (c != ':' && c != '-')
					norm += (char)std::tolower(
						(unsigned char)c);
			if (toys_.count(norm))
				continue; // managed (healthy) toy
			// Per-address throttle: a powered-off toy never
			// re-advertises, so re-targeting it every cycle
			// would fork bluetoothctl and log forever. One
			// disconnect attempt per address per minute.
			auto attempt = reclaim_attempts_.find(norm);
			if (attempt != reclaim_attempts_.end() &&
			    now - attempt->second < 60s)
				continue;
			reclaim_attempts_[norm] = now;
			// bluetoothctl wants the colon format. known_addrs_
			// stores the normalized form; the BlueZ list is
			// already colon-form (normalizing it keeps the
			// lookup key consistent either way).
			if (norm.size() == 12)
				norm = colonize(norm);
			targets.push_back(norm);
		}
	}
	for (const std::string &addr : targets) {
		blog(LOG_INFO,
		     "[Lovense toys] toy not advertising; dropping stale link to %s",
		     addr.c_str());
		run_bluetoothctl({"disconnect", addr});
	}
	if (!targets.empty()) {
		std::unique_lock<std::mutex> lock(scan_mutex_);
		scan_cv_.wait_for(lock, 1s, [this] { return !running_.load(); });
	}
}

std::vector<std::string> ToyManager::bluez_connected_lovense_addrs()
{
	std::vector<std::string> out;
	FILE *pipe = popen("bluetoothctl devices Connected 2>/dev/null", "r");
	if (!pipe)
		return out;
	std::string blob;
	char buf[256];
	while (fgets(buf, sizeof(buf), pipe))
		blob += buf;
	pclose(pipe);
	size_t pos = 0;
	while ((pos = blob.find(kNamePrefix, pos)) != std::string::npos) {
		size_t line_start = blob.rfind('\n', pos);
		line_start = line_start == std::string::npos
				     ? 0
				     : line_start + 1;
		if (blob.compare(line_start, 7, "Device ") == 0) {
			size_t addr_start = line_start + 7;
			size_t addr_end = blob.find(' ', addr_start);
			if (addr_end != std::string::npos &&
			    addr_end > addr_start)
				out.push_back(blob.substr(
					addr_start, addr_end - addr_start));
		}
		pos += 5;
	}
	return out;
}

} // namespace toy
} // namespace lovense
