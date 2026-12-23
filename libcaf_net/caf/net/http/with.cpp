// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/net/http/with.hpp"

#include "caf/net/http/async_client.hpp"
#include "caf/net/http/client.hpp"
#include "caf/net/http/router.hpp"
#include "caf/net/http/server.hpp"
#include "caf/net/middleman.hpp"
#include "caf/net/socket_manager.hpp"

#include "caf/abstract_actor.hpp"
#include "caf/actor_system.hpp"
#include "caf/add_ref.hpp"
#include "caf/defaults.hpp"
#include "caf/detail/accept_handler.hpp"
#include "caf/detail/connection_acceptor.hpp"
#include "caf/detail/connection_guard.hpp"
#include "caf/detail/connector.hpp"
#include "caf/internal/make_transport.hpp"
#include "caf/internal/net_config.hpp"
#include "caf/make_counted.hpp"

#include <atomic>
#include <memory>
#include <variant>

namespace caf::net::http {

namespace {

/// Owns the request buffer for as long as the catch-all route is active.
class http_request_queue {
public:
  using buffer_ptr = async::spsc_buffer_ptr<net::http::request>;

  explicit http_request_queue(buffer_ptr buf) : buf_(std::move(buf)) {
    // nop
  }

  ~http_request_queue() {
    close();
  }

  bool push(const net::http::request& item) {
    return buf_ && buf_->try_push(item) == async::write_result::ok;
  }

  void close() {
    if (buf_) {
      buf_->close();
      buf_.reset();
    }
  }

private:
  buffer_ptr buf_;
};

class http_request_producer : public async::producer {
public:
  http_request_producer(async::execution_context_ptr ecp,
                        std::weak_ptr<http_request_queue> queue)
    : ecp_(std::move(ecp)), queue_(std::move(queue)) {
    // nop
  }

  void on_consumer_ready() override {
    // nop
  }

  void on_consumer_cancel() override {
    // The buffer calls us under its lock. Close the queue on the multiplexer
    // to serialize cleanup with incoming requests.
    ecp_->schedule_fn([queue = queue_] {
      if (auto ptr = queue.lock())
        ptr->close();
    });
  }

  void on_consumer_demand(size_t, bool) override {
    // nop
  }

  void ref() const noexcept final {
    ref_count_.inc();
  }

  void deref() const noexcept final {
    ref_count_.dec(this);
  }

  void delete_this() const noexcept final {
    delete this;
  }

private:
  mutable detail::atomic_ref_count ref_count_;
  async::execution_context_ptr ecp_;
  // The buffer owns this producer, so keep only a weak reference to the queue.
  std::weak_ptr<http_request_queue> queue_;
};

auto make_http_request_queue(async::execution_context_ptr ecp,
                             async::spsc_buffer_ptr<net::http::request> buf) {
  auto queue = std::make_shared<http_request_queue>(buf);
  buf->set_producer(make_counted<http_request_producer>(std::move(ecp), queue));
  return queue;
}

/// Guards the lifetime of an HTTP connection. The destructor schedules a
/// callback on the multiplexer. By having the socket manager's router hold a
/// reference to the guard, and each http::request also hold a reference, the
/// callback fires only when both the socket manager has cleaned up AND all
/// outstanding requests have been destroyed.
class http_connection_guard : public detail::connection_guard {
public:
  http_connection_guard(net::multiplexer* mpx, action on_close)
    : mpx_(mpx, add_ref), on_close_(std::move(on_close)) {
    // nop
  }

  ~http_connection_guard() override {
    if (on_close_)
      mpx_->schedule(std::move(on_close_));
  }

  bool orphaned() const noexcept override {
    return orphaned_.load(std::memory_order_acquire);
  }

  void set_orphaned() noexcept override {
    orphaned_.store(true, std::memory_order_release);
  }

private:
  std::atomic<bool> orphaned_{false};
  net::multiplexer_ptr mpx_;
  action on_close_;
};

template <class Connection>
net::socket_manager_ptr
make_http_socket_manager(net::multiplexer* mpx, Connection conn,
                         const std::vector<route_ptr>& routes,
                         size_t max_consecutive_reads, size_t max_request_size,
                         action on_close) {
  // Create the connection guard. The router and each http::request hold a
  // reference. When all references are released, on_close fires.
  auto guard = make_counted<http_connection_guard>(mpx, std::move(on_close));
  auto app = net::http::router::make(routes, std::move(guard));
  auto serv = net::http::server::make(std::move(app));
  serv->max_request_size(max_request_size);
  auto transport = std::unique_ptr<net::octet_stream::transport>{};
  if constexpr (std::is_same_v<std::decay_t<Connection>, net::ssl::connection>)
    transport = net::ssl::transport::make(std::move(conn), std::move(serv));
  else
    transport = net::octet_stream::transport::make(std::move(conn),
                                                   std::move(serv));
  transport->max_consecutive_reads(max_consecutive_reads);
  transport->active_policy().accept();
  return net::socket_manager::make(mpx, std::move(transport));
}

template <class Acceptor>
class http_conn_acceptor : public detail::connection_acceptor {
public:
  http_conn_acceptor(Acceptor acceptor,
                     std::vector<net::http::route_ptr> routes,
                     size_t max_consecutive_reads, size_t max_request_size)
    : acceptor_(std::move(acceptor)),
      routes_(std::move(routes)),
      max_consecutive_reads_(max_consecutive_reads),
      max_request_size_(max_request_size) {
    // nop
  }

  error start(net::socket_manager* parent, action on_conn_close) override {
    parent_ = parent;
    on_conn_close_ = std::move(on_conn_close);
    return error{};
  }

  void abort(const error&) override {
    // nop
  }

  expected<net::socket_manager_ptr> try_accept() override {
    if (parent_ == nullptr)
      return expected<net::socket_manager_ptr>{unexpect, sec::runtime_error,
                                               "acceptor not started"};
    auto conn = accept(acceptor_);
    if (!conn)
      return expected<net::socket_manager_ptr>{unexpect,
                                               std::move(conn.error())};
    auto* mpx = parent_->mpx_ptr();
    auto res = make_http_socket_manager(mpx, std::move(*conn), routes_,
                                        max_consecutive_reads_,
                                        max_request_size_, on_conn_close_);
    mpx->watch(res->as_disposable());
    return res;
  }

  net::socket handle() const override {
    if constexpr (std::is_convertible_v<Acceptor, net::socket>)
      return acceptor_;
    else
      return acceptor_.fd();
  }

private:
  net::socket_manager* parent_ = nullptr;
  Acceptor acceptor_;
  std::vector<net::http::route_ptr> routes_;
  size_t max_consecutive_reads_;
  size_t max_request_size_;
  action on_conn_close_;
};

detail::connection_acceptor_ptr
make_http_conn_acceptor(net::tcp_accept_socket fd,
                        std::vector<net::http::route_ptr> routes,
                        size_t max_consecutive_reads, size_t max_request_size) {
  using impl_t = http_conn_acceptor<net::tcp_accept_socket>;
  return std::make_unique<impl_t>(std::move(fd), std::move(routes),
                                  max_consecutive_reads, max_request_size);
}

detail::connection_acceptor_ptr
make_http_conn_acceptor(net::ssl::tcp_acceptor acceptor,
                        std::vector<net::http::route_ptr> routes,
                        size_t max_consecutive_reads, size_t max_request_size) {
  using impl_t = http_conn_acceptor<net::ssl::tcp_acceptor>;
  return std::make_unique<impl_t>(std::move(acceptor), std::move(routes),
                                  max_consecutive_reads, max_request_size);
}

// Builds the RFC 7230 `Host` header value from endpoint. The port is
// omitted when it is unset, or equal to the default.
std::string host_header_value(const uri& endpoint) {
  const auto& scheme = endpoint.scheme();
  auto auth = endpoint.authority();
  if (auth.userinfo) {
    auth.userinfo = std::nullopt; // suppress userinfo in 'Host' header field
  }
  if (scheme == "http" && auth.port == defaults::net::http_default_port) {
    auth.port = 0; // suppress default HTTP port in 'Host' Header field
  }
  if (scheme == "https" && auth.port == defaults::net::https_default_port) {
    auth.port = 0; // suppress default HTTPS port in 'Host' Header field
  }
  return to_string(auth);
}

} // namespace

class with_t::config_impl : public internal::net_config {
public:
  using super = internal::net_config;

  using push_t = async::producer_resource<request>;

  using pull_t = async::consumer_resource<request>;

  using super::super;

  expected<void> prepare_http_routes() {
    if (push) {
      auto queue = make_http_request_queue({mpx, add_ref}, push.try_open());
      auto new_route = make_route([queue](responder& res) {
        auto req = responder{res}.to_request();
        if (!queue->push(req)) {
          req.respond(status::service_unavailable, "text/plain",
                      "service unavailable: request could not be queued");
        }
      });
      if (!new_route) {
        return expected<void>{unexpect, std::move(new_route.error())};
      }
      routes.push_back(std::move(*new_route));
    } else if (routes.empty()) {
      return expected<void>{unexpect, sec::logic_error,
                            "cannot start an HTTP server without any routes"};
    }
    for (auto& ptr : routes)
      ptr->init();
    return {};
  }

  template <class Acceptor>
  expected<disposable> do_start_server(Acceptor& acc) {
    auto prep = prepare_http_routes();
    if (!prep) {
      close(acc);
      return expected<disposable>{unexpect, std::move(prep.error())};
    }
    auto factory = make_http_conn_acceptor(std::move(acc), routes,
                                           max_consecutive_reads,
                                           max_request_size);
    auto impl = detail::make_accept_handler(std::move(factory), max_connections,
                                            monitored_actors);
    auto mgr = net::socket_manager::make(mpx, std::move(impl));
    if (mpx->start(mgr)) {
      return disposable{std::move(mgr)};
    }
    return expected<disposable>{
      unexpect, sec::logic_error,
      "failed to register socket manager to net::multiplexer"};
  }

  expected<disposable> start_server_impl(net::ssl::tcp_acceptor& acc) override {
    return do_start_server(acc);
  }

  expected<disposable> start_server_impl(net::tcp_accept_socket acc) override {
    return do_start_server(acc);
  }

  expected<disposable> start_server_impl(net::stream_socket conn) override {
    auto prep = prepare_http_routes();
    if (!prep) {
      close(conn);
      return expected<disposable>{unexpect, std::move(prep.error())};
    }
    auto ptr = make_http_socket_manager(mpx, std::move(conn), routes,
                                        max_consecutive_reads, max_request_size,
                                        action{});
    if (!monitored_actors.empty()) {
      auto cb = make_action([p = ptr] { p->shutdown(); });
      ptr->add_cleanup_listener(make_action([cb]() mutable { cb.dispose(); }));
      auto ctx = async::execution_context_ptr{mpx, add_ref};
      for (const auto& hdl : monitored_actors) {
        CAF_ASSERT(hdl);
        hdl->managed()->attach_functor([ctx, cb] {
          if (!cb.disposed())
            ctx->schedule(cb);
        });
      }
    }
    if (mpx->start(ptr))
      return disposable{std::move(ptr)};
    return expected<disposable>{
      unexpect, sec::logic_error,
      "failed to register socket manager to net::multiplexer"};
  }

  template <typename Connection>
  expected<disposable> do_start_client(Connection& conn) {
    auto app_t = async_client::make(method, path, fields, payload);
    resp = app_t->get_future();
    auto http_client = http::client::make(std::move(app_t));
    http_client->max_response_size(max_response_size);
    auto transport = internal::make_transport(std::move(conn),
                                              std::move(http_client));
    transport->active_policy().connect();
    auto ptr = socket_manager::make(mpx, std::move(transport));
    if (mpx->start(ptr))
      return disposable{std::move(ptr)};
    return expected<disposable>{
      unexpect, sec::logic_error,
      "failed to register socket manager to net::multiplexer"};
  }

  expected<disposable> start_client_impl(net::ssl::connection& conn) override {
    return do_start_client(conn);
  }

  expected<disposable> start_client_impl(net::stream_socket conn) override {
    return do_start_client(conn);
  }

  expected<disposable> start_client_impl(uri& endpoint) override {
    auto auth = endpoint.authority();
    auto use_ssl = false;
    // Sanity checking.
    if (auth.host_str().empty())
      return expected<disposable>{unexpect, sec::invalid_argument,
                                  "URI must provide a valid hostname"};
    if (endpoint.scheme() == "http") {
      if (auth.port == 0)
        auth.port = defaults::net::http_default_port;
    } else if (endpoint.scheme() == "https") {
      if (auth.port == 0)
        auth.port = defaults::net::https_default_port;
      use_ssl = true;
    } else {
      auto err = make_error(sec::invalid_argument,
                            "unsupported URI scheme: expected http or https");
      return expected<disposable>{unexpect, std::move(err)};
    }
    if (use_ssl) {
      if (!ctx) {
        if (auto maybe_ctx = (*context_factory)())
          ctx = std::make_shared<ssl::context>(std::move(*maybe_ctx));
        else
          return expected<disposable>{unexpect, std::move(maybe_ctx.error())};
      }
    }
    auto host = auth.host_str();
    auto port = auth.port;
    return start_client(host, port);
  }

  // State for servers.

  /// Stores the available routes on the HTTP server.
  std::vector<route_ptr> routes;

  /// Store the maximum size for incoming HTTP requests.
  size_t max_request_size = defaults::net::http_max_request_size;

  /// Stores the producer resource for `do_start_server`.
  push_t push;

  // State for clients.

  /// Store HTTP method for the request.
  http::method method;

  /// Store payload path for the request.
  const_byte_span payload;

  /// Store HTTP path for the request.
  std::string path;

  /// Store HTTP header fields for the request.
  caf::unordered_flat_map<std::string, std::string> fields;

  /// Stores the response from `do_start_client`.
  async::future<response> resp;

  /// Stores the maximum size for an incoming HTTP response.
  size_t max_response_size = defaults::net::http_max_response_size;
};

// -- server API ---------------------------------------------------------------

with_t::server::server(config_ptr&& cfg) noexcept : config_(std::move(cfg)) {
  // nop
}

with_t::server::~server() {
  // nop
}

with_t::server&& with_t::server::max_connections(size_t value) && {
  config_->max_connections = value;
  return std::move(*this);
}

with_t::server&& with_t::server::max_connections(expected<size_t> value) && {
  if (value)
    config_->max_connections = *value;
  return std::move(*this);
}

with_t::server&& with_t::server::max_request_size(size_t value) && {
  config_->max_request_size = value;
  return std::move(*this);
}

with_t::server&& with_t::server::max_request_size(expected<size_t> value) && {
  if (value)
    config_->max_request_size = *value;
  return std::move(*this);
}

with_t::server&& with_t::server::reuse_address(bool value) && {
  if (auto* lazy = std::get_if<internal::net_config::server_config::lazy>(
        &config_->server.value))
    lazy->reuse_addr = value;
  return std::move(*this);
}

void with_t::server::do_monitor(strong_actor_ptr ptr) {
  config_->do_monitor(std::move(ptr));
}

void with_t::server::add_route(expected<route_ptr>& new_route) {
  if (config_->err.valid())
    return;
  if (new_route) {
    CAF_ASSERT(*new_route != nullptr);
    config_->routes.push_back(std::move(*new_route));
    return;
  }
  config_->err = std::move(new_route.error());
}

expected<disposable> with_t::server::do_start(push_t push) {
  config_->push = std::move(push);
  // Handle an error that could've been created by the DSL during server setup.
  if (config_->err.valid()) {
    if (config_->on_error)
      (*config_->on_error)(config_->err);
    return expected<disposable>{unexpect, config_->err};
  }
  return config_->start_server();
}

// -- client API ---------------------------------------------------------------

with_t::client::client(config_ptr&& cfg) noexcept : config_(std::move(cfg)) {
  // nop
}

with_t::client::~client() {
  // nop
}

with_t::client&& with_t::client::retry_delay(timespan value) && {
  config_->retry_delay = value;
  return std::move(*this);
}

with_t::client&& with_t::client::connection_timeout(timespan value) && {
  config_->connection_timeout = value;
  return std::move(*this);
}

with_t::client&& with_t::client::max_response_size(size_t value) && {
  config_->max_response_size = value;
  return std::move(*this);
}

with_t::client&& with_t::client::max_retry_count(size_t value) && {
  config_->max_retry_count = value;
  return std::move(*this);
}

with_t::client&&
with_t::client::connector(std::unique_ptr<detail::connector>&& ptr) && {
  config_->connector_ = std::move(ptr);
  return std::move(*this);
}

void with_t::client::do_add_header_field(std::string name, std::string value) {
  config_->fields.insert(std::pair{std::move(name), std::move(value)});
}

expected<std::pair<async::future<response>, disposable>>
with_t::client::request(http::method method, const_byte_span payload) {
  // Handle an error that could've been created by the DSL during client setup.
  if (config_->err.valid()) {
    if (config_->on_error)
      (*config_->on_error)(config_->err);
    return expected<std::pair<async::future<response>, disposable>>{
      unexpect, config_->err};
  }
  using client_cfg = internal::net_config::client_config;
  const uri* endpoint_ptr = nullptr;
  if (auto* lazy = std::get_if<client_cfg::lazy>(&config_->client.value)) {
    if (!std::holds_alternative<uri>(lazy->server)) {
      return expected<std::pair<async::future<response>, disposable>>{
        unexpect, sec::logic_error, "HTTP with client requires a URI endpoint"};
    }
    endpoint_ptr = &std::get<uri>(lazy->server);
  } else {
    return expected<std::pair<async::future<response>, disposable>>{
      unexpect, sec::logic_error, "invalid HTTP with client configuration"};
  }
  const uri& endpoint = *endpoint_ptr;
  config_->path = endpoint.path_query_fragment();
  config_->method = method;
  config_->payload = payload;
  do_add_header_field("Host", host_header_value(endpoint));
  auto lift = [this](disposable&& disp) {
    return std::pair(std::move(config_->resp), std::move(disp));
  };
  return config_->start_client().transform(lift);
}

expected<std::pair<async::future<response>, disposable>>
with_t::client::request(http::method method, std::string_view payload) {
  return request(method, as_bytes(std::span{payload}));
}

// -- with API -----------------------------------------------------------------

with_t with(multiplexer* mpx) {
  return with_t{mpx};
}

with_t with(actor_system& sys) {
  return with(sys.network_manager().mpx_ptr());
}

with_t::with_t(multiplexer* mpx) : config_(new config_impl(mpx)) {
  // nop
}

with_t::with_t(with_t&&) noexcept = default;
with_t& with_t::operator=(with_t&&) noexcept = default;

with_t::~with_t() {
  // nop
}

with_t&& with_t::context(ssl::context ctx) && {
  config_->ctx = std::make_shared<ssl::context>(std::move(ctx));
  return std::move(*this);
}

with_t&& with_t::context(expected<ssl::context> ctx) && {
  if (ctx) {
    config_->ctx = std::make_shared<ssl::context>(std::move(*ctx));
  } else if (ctx.error().valid()) {
    config_->err = std::move(ctx.error());
  }
  return std::move(*this);
}

with_t::server with_t::accept(uint16_t port, std::string bind_address,
                              bool reuse_addr) && {
  config_->server.assign(port, std::move(bind_address), reuse_addr);
  return server{std::move(config_)};
}

with_t::server with_t::accept(tcp_accept_socket fd) && {
  config_->server.assign(std::move(fd));
  return server{std::move(config_)};
}

with_t::server with_t::accept(ssl::tcp_acceptor acc) && {
  config_->ctx = acc.ctx_ptr();
  config_->server.assign(acc.fd());
  return server{std::move(config_)};
}

with_t::server with_t::serve(net::stream_socket fd) && {
  config_->server.assign(std::move(fd));
  return server{std::move(config_)};
}

with_t::client with_t::connect(uri endpoint) && {
  config_->client.assign(std::move(endpoint));
  return client{std::move(config_)};
}

with_t::client with_t::connect(expected<uri> endpoint) && {
  if (endpoint) {
    config_->client.assign(std::move(*endpoint));
  } else if (endpoint.error().valid()) {
    config_->err = std::move(endpoint.error());
  }
  return client{std::move(config_)};
}

void with_t::set_on_error(on_error_callback ptr) {
  config_->on_error = std::move(ptr);
}

void with_t::set_context_factory(
  unique_callback_ptr<expected<ssl::context>()> fn) {
  config_->context_factory = std::move(fn);
}

} // namespace caf::net::http
