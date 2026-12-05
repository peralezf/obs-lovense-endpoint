#include <obs-module.h>
#include <obs-frontend-api.h>

#include "connect_server.hpp"
#include "dock.hpp"
#include "smart_server.hpp"
#include "toy_ble.hpp"

#include <atomic>
#include <memory>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-lovense-endpoint", "en-US")
OBS_MODULE_AUTHOR("Farida")

namespace {
using namespace lovense;

// True only if the 11000 relay actually bound: Proxy::Start() never
// throws — bind failure comes back through on_start(err) — so the dock
// can't read relay health off g_endpoint alone.
std::atomic<bool> g_relay_bound{false};

class LocalProxy final : public smart::Proxy<smart::WsServer> {
public:
	using Transport = smart::WsServer;
	using Connection = Transport::Connection;
	using Base = smart::Proxy<Transport>;

	LocalProxy(std::shared_ptr<Transport> transport, int port,
		   smart::PluginInfo plugin)
		: Base(std::move(transport), port, std::move(plugin))
	{
	}

protected:
	void on_start(const std::string &error) override
	{
		g_relay_bound = error.empty();
		if (!error.empty()) {
			blog(LOG_ERROR, "[Lovense endpoint] start failed: %s",
			     error.c_str());
			return;
		}
		blog(LOG_INFO,
		     "[Lovense endpoint] listening on 127.0.0.1:%d/smartcam/ws",
		     port());
	}

	void on_open_client(int client_type,
			    std::shared_ptr<Connection> /*connection*/) override
	{
		const char *side = client_type == ws::CLIENT_FROM_CAM
					   ? "cam extension"
					   : "video-feedback renderer";
		blog(LOG_INFO, "[Lovense endpoint] %s connected", side);
	}

	void on_plain_message(const std::string & /*client_id*/,
			      int client_type,
			      const std::string &plain) override
	{
		// The Cam Extension sends encrypted 101 state envelopes. Forward
		// their decoded inner envelope to the native renderer lane; the
		// SmartCam transport re-wraps and encrypts it for that client.
		if (client_type == ws::CLIENT_FROM_CAM)
			SendMessageToClient(plain, ws::CLIENT_FROM_CAM, true);
	}
};

class EndpointServer final : public smart::Server {
protected:
	std::shared_ptr<ws::WebServerImpl>
	create_server_impl(ws::WsocketType type) override
	{
		if (type != ws::WsocketType::WS_SOCKET)
			return {};

		auto transport = std::make_shared<smart::WsServer>();
		auto proxy = std::make_shared<LocalProxy>(
			transport, config_.ws_port, config_.plugin);
		proxy->set_port_strategy(config_.port_strategy);
		return proxy;
	}
};

std::unique_ptr<EndpointServer> g_endpoint;
std::unique_ptr<toy::ToyManager> g_toys;
std::unique_ptr<connectpc::ConnectServer> g_connectpc;
bool g_dock_added = false;
std::atomic<bool> g_unloading{false};
// FINISHED_LOADING fired at least once in this process. On an in-process
// module reload it is already true, and it never re-fires — so the load
// path must create the dock itself instead of waiting for the event.
std::atomic<bool> g_frontend_ready{false};
// Incremented on every obs_module_load. A dock captures the value live at
// creation; a reload bumps it, so a stale widget (whose deletion the
// frontend may defer) stays inert even when the allocator hands the new
// ToyManager the same address the old one had.
std::atomic<unsigned long long> g_load_generation{0};

// Docks must be created on the UI thread once the frontend is up; the
// frontend owns (and destroys) the widget itself. Safe to call from the
// FINISHED_LOADING event or directly from obs_module_load on a reload.
void try_add_dock()
{
	if (g_dock_added || !g_toys || !g_connectpc)
		return;
	// alive() token: the dock survives teardown deletion (the frontend
	// may defer it) and a reload swaps g_toys for a fresh instance. The
	// load generation catches a reload even when make_unique reuses the
	// freed manager's address, which a pointer comparison alone misses.
	auto *my_toys = g_toys.get();
	const auto my_generation = g_load_generation.load();
	auto *dock = new LovenseDock(
		my_toys,
		[my_toys, my_generation] {
			return !g_unloading.load() &&
			       g_load_generation.load() == my_generation &&
			       g_toys.get() == my_toys;
		},
		[] { return g_relay_bound.load(); },
		[] { return g_connectpc != nullptr; });
	if (obs_frontend_add_dock_by_id("lovense-toys", "Lovense Toys", dock))
		g_dock_added = true;
	else
		delete dock;
}

void frontend_event(enum obs_frontend_event event, void *)
{
	if (event == OBS_FRONTEND_EVENT_EXIT) {
		// Remove while the frontend is provably alive; the
		// obs_module_unload call below stays as a fallback.
		if (g_dock_added) {
			obs_frontend_remove_dock("lovense-toys");
			g_dock_added = false;
		}
		return;
	}
	if (event != OBS_FRONTEND_EVENT_FINISHED_LOADING)
		return;
	g_frontend_ready = true;
	try_add_dock();
}

// Teardown shared by obs_module_unload and the obs_module_load catch block.
// libobs only calls obs_module_unload when obs_module_load returned TRUE
// (libobs/obs-module.c free_module: `if (mod->loaded && mod->unload)`), so a
// startup failure that lands in the catch after the relay bound would
// otherwise leak its asio worker and the 11000/20010 sockets for the rest of
// the session. Idempotent: every step is null/guard-checked.
void shutdown_all()
{
	// The dock polls g_toys on a 1 s timer; if the frontend defers
	// widget deletion, a tick could otherwise land after the teardown
	// below. refresh() checks this flag first.
	g_unloading = true;
	obs_frontend_remove_event_callback(frontend_event, nullptr);
	if (g_dock_added) {
		obs_frontend_remove_dock("lovense-toys");
		g_dock_added = false;
	}
	if (g_connectpc) {
		try {
			g_connectpc->stop();
		} catch (...) {
		}
		g_connectpc.reset();
	}
	if (g_toys) {
		try {
			g_toys->stop();
		} catch (...) {
		}
		g_toys.reset();
	}
	if (g_endpoint) {
		g_endpoint->shutdown();
		g_endpoint.reset();
		blog(LOG_INFO, "[Lovense endpoint] stopped");
	}
}
} // namespace

bool obs_module_load(void)
{
	try {
		// An in-process reload (scripting hot-reload) runs load after
		// the previous unload set this; without the reset the reloaded
		// dock's alive() guard would stay dead forever.
		g_unloading = false;
		// Kill any dock the frontend still holds from the previous load.
		++g_load_generation;
		auto endpoint = std::make_unique<EndpointServer>();
		smart::Server::Config config;
		config.app_name = "OBS-local-lovense-endpoint";
		config.ws_port = 11000;
		config.wss_port = 0;
		config.port_strategy = smart::Server::PORT_STATIC;
		config.plugin.dist_version = "3.7.0";
		config.plugin.toolset_version = "1.3.0";

		endpoint->initialize(config);
		endpoint->start();
		g_endpoint = std::move(endpoint);

		// Lovense Connect-PC emulation + BLE toys (replaces the
		// lovense-pc-connect python service).
		g_toys = std::make_unique<toy::ToyManager>();
		g_connectpc = std::make_unique<connectpc::ConnectServer>();
		g_connectpc->set_toy(g_toys.get());
		if (!g_connectpc->start()) {
			// Port 20010 taken (python service still up): the
			// SmartCam endpoint keeps working; toys stay down.
			g_connectpc.reset();
			g_toys.reset();
		} else {
			g_toys->start();
		}
		obs_frontend_add_event_callback(frontend_event, nullptr);
		// In-process reload: the frontend is already up and
		// FINISHED_LOADING will never fire again — add the dock now.
		// On a normal first start this is a no-op (not ready yet).
		if (g_frontend_ready)
			try_add_dock();
		return true;
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[Lovense endpoint] module startup failed: %s",
		     error.what());
		// OBS never calls obs_module_unload for a failed load, so
		// anything started above must be torn down here (see
		// shutdown_all).
		shutdown_all();
		return false;
	} catch (...) {
		blog(LOG_ERROR,
		     "[Lovense endpoint] module startup failed: unknown exception");
		// An exception escaping into libobs' C caller is undefined
		// behavior; contain it like the std::exception path.
		shutdown_all();
		return false;
	}
}

void obs_module_unload(void)
{
	shutdown_all();
}
