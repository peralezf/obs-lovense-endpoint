#include "connect_server.hpp"

#include <obs-module.h>

#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>

#include "connect_protocol.hpp"

namespace lovense {
namespace connectpc {

struct ConnectServer::Impl {
	using endpoint_type = websocketpp::server<websocketpp::config::asio>;

	endpoint_type endpoint;
	ToyControl *toy = nullptr;
};

ConnectServer::ConnectServer() : impl_(new Impl)
{
	impl_->endpoint.init_asio();
	impl_->endpoint.set_reuse_addr(true);
	// Real control-link commands are tiny; a local process flooding 32 MB
	// frames could starve the single asio thread (json parse + per-toy
	// fan-out per message).
	impl_->endpoint.set_max_message_size(64 * 1024);
	impl_->endpoint.clear_access_channels(websocketpp::log::alevel::all);
	impl_->endpoint.clear_error_channels(websocketpp::log::elevel::all);
}

ConnectServer::~ConnectServer()
{
	try {
		stop();
	} catch (...) {
		// join() can throw; a destructor must not propagate.
	}
}

void ConnectServer::set_toy(ToyControl *toy)
{
	impl_->toy = toy;
}

void ConnectServer::set_port(int port)
{
	if (!running_)
		port_ = port;
}

int ConnectServer::bound_port() const
{
	return bound_port_;
}

bool ConnectServer::start()
{
	if (running_.exchange(true))
		return true;
	ToyControl *toy = impl_->toy;

	// Upgrade requests never reach the HTTP handler, so the websocket
	// handshake needs its own gate: CORS does not cover this socket and
	// it drives toys directly. validate_handler runs before the upgrade
	// is accepted; returning false with a 403 aborts it.
	impl_->endpoint.set_validate_handler(
		[this](websocketpp::connection_hdl hdl) {
			try {
				auto con =
					impl_->endpoint.get_con_from_hdl(hdl);
				const std::string origin =
					con->get_request().get_header(
						"Origin");
				const std::string referer =
					con->get_request().get_header(
						"Referer");
				if (request_origin_allowed(origin, referer))
					return true;
				con->set_status(
					websocketpp::http::status_code::value(
						403));
				con->set_body(
					"{\"code\":403,\"message\":\"forbidden origin\"}");
				blog(LOG_DEBUG,
				     "[Lovense toys] rejected cross-origin websocket from %s",
				     origin.c_str());
			} catch (const std::exception &e) {
				blog(LOG_WARNING,
				     "[Lovense toys] validate handler error: %s",
				     e.what());
			} catch (...) {
				blog(LOG_WARNING,
				     "[Lovense toys] validate handler unknown error");
			}
			return false;
		});

	impl_->endpoint.set_http_handler(
		[this, toy](websocketpp::connection_hdl hdl) {
			try {
				auto con =
					impl_->endpoint.get_con_from_hdl(hdl);
				const std::string origin =
					con->get_request().get_header(
						"Origin");
				const std::string referer =
					con->get_request().get_header(
						"Referer");
				const bool origin_ok = request_origin_allowed(
					origin, referer);
				std::string body;
				int status;
				if (!origin_ok) {
					// A web page the user visited must
					// not be able to vibrate a toy: CORS
					// does not block the request itself,
					// only reading the reply.
					status = 403;
					body = "{\"code\":403,\"message\":"
					       "\"forbidden origin\"}";
					blog(LOG_DEBUG,
					     "[Lovense toys] rejected cross-origin %s from %s",
					     con->get_resource().c_str(),
					     origin.c_str());
				} else {
					status = handle_request(
						con->get_request().get_method(),
						con->get_resource(), toy,
						[](const std::string &message) {
							blog(LOG_WARNING,
							     "[Lovense toys] %s",
							     message.c_str());
						},
						body);
				}
				con->set_status(
					websocketpp::http::status_code::value(
						status));
				con->set_body(body);
				con->append_header("Content-Type",
						   "application/json");
				// The extension fetches from
				// https://extension.lovense.com, so it needs
				// an origin grant. Echo the requesting origin
				// instead of "*", and only on allowed
				// requests, so no other page can read either
				// a reply or a rejection.
				if (origin_ok && !origin.empty()) {
					con->append_header(
						"Access-Control-Allow-Origin",
						origin);
					con->append_header("Vary", "Origin");
					con->append_header(
						"Access-Control-Allow-Headers",
						"*");
					con->append_header(
						"Access-Control-Allow-Methods",
						"GET,POST,OPTIONS");
				}
			} catch (const std::exception &e) {
				blog(LOG_WARNING,
				     "[Lovense toys] http handler error: %s",
				     e.what());
			} catch (...) {
				// Anything escaping into asio's run() would
				// end the whole 20010 endpoint for the
				// session.
				blog(LOG_WARNING,
				     "[Lovense toys] http handler unknown error");
			}
		});

	impl_->endpoint.set_message_handler(
		[toy](websocketpp::connection_hdl,
		      Impl::endpoint_type::message_ptr msg) {
			try {
				if (msg->get_opcode() !=
				    websocketpp::frame::opcode::text)
					return;
				for (const auto &cmd : parse_ws_command(
					     msg->get_payload())) {
					if (!toy)
						continue;
					if (toy->set_level_for(cmd.first,
							       cmd.second))
						blog(LOG_DEBUG,
						     "[Lovense toys] %s control level %d",
						     cmd.first.c_str(),
						     cmd.second);
					else
						blog(LOG_DEBUG,
						     "[Lovense toys] control for unknown toy %s",
						     cmd.first.c_str());
				}
			} catch (...) {
				// Same rule as the HTTP handler: an escape
				// would end the endpoint's asio run() loop.
				blog(LOG_WARNING,
				     "[Lovense toys] ws handler error");
			}
		});

	// stop() stops the io_context; make the endpoint reusable after stop().
	impl_->endpoint.reset();
	try {
		impl_->endpoint.listen(
			websocketpp::lib::asio::ip::tcp::endpoint(
				websocketpp::lib::asio::ip::address_v4::loopback(),
				port_));
		impl_->endpoint.start_accept();
	} catch (const std::exception &e) {
		blog(LOG_ERROR,
		     "[Lovense toys] bind failed on 127.0.0.1:%d: %s"
		     " (is lovense-pc-connect.service still running?)",
		     port_, e.what());
		running_ = false;
		return false;
	}

	// Record the real port (tests listen on port 0).
	try {
		websocketpp::lib::asio::error_code ec;
		const auto local = impl_->endpoint.get_local_endpoint(ec);
		bound_port_ = ec ? port_ : local.port();
	} catch (...) {
		bound_port_ = port_;
	}

	worker_ = std::thread([this] {
		try {
			impl_->endpoint.run();
		} catch (...) {
		}
	});
	blog(LOG_INFO,
	     "[Lovense toys] Connect-PC endpoint listening on 127.0.0.1:%d",
	     bound_port_);
	return true;
}

void ConnectServer::stop()
{
	if (!running_.exchange(false))
		return;
	try {
		impl_->endpoint.stop_listening();
	} catch (...) {
	}
	try {
		impl_->endpoint.stop();
	} catch (...) {
	}
	if (worker_.joinable())
		worker_.join();
}

} // namespace connectpc
} // namespace lovense
