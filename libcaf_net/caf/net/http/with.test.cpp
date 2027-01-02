// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/net/http/with.hpp"

#include "caf/test/scenario.hpp"
#include "caf/test/test.hpp"

#include "caf/net/http/response.hpp"
#include "caf/net/http/status.hpp"
#include "caf/net/http/with_v2.hpp"
#include "caf/net/middleman.hpp"
#include "caf/net/network_socket.hpp"
#include "caf/net/socket.hpp"
#include "caf/net/socket_guard.hpp"
#include "caf/net/stream_socket.hpp"
#include "caf/net/tcp_accept_socket.hpp"
#include "caf/net/tcp_stream_socket.hpp"

#include "caf/actor_system.hpp"
#include "caf/actor_system_config.hpp"
#include "caf/async/blocking_consumer.hpp"
#include "caf/defaults.hpp"
#include "caf/detail/connector.hpp"
#include "caf/detail/scope_guard.hpp"
#include "caf/fwd.hpp"
#include "caf/sec.hpp"
#include "caf/string_algorithms.hpp"
#include "caf/uri.hpp"

#include <chrono>
#include <future>
#include <latch>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace caf;
using namespace std::literals;

namespace {

/// A connector that returns a pre-existing socket on the first connect call.
/// Intended for unit tests that use connected socket pairs.
class socket_connector : public detail::connector {
public:
  explicit socket_connector(net::stream_socket fd) : fd_(fd) {
  }

  expected<net::stream_socket> connect(const std::string&, uint16_t, timespan,
                                       size_t, timespan) override {
    auto result = fd_;
    fd_.id = net::invalid_socket_id;
    return result;
  }

private:
  net::stream_socket fd_;
};

class error_log {
public:
  void append(error err) {
    std::lock_guard<std::mutex> guard{mtx_};
    errors_.push_back(std::move(err));
  }

  template <class Code>
  void append(Code code, std::string what) {
    append(make_error(code, std::move(what)));
  }

  auto errors() const {
    std::lock_guard<std::mutex> guard{mtx_};
    return errors_;
  }

private:
  mutable std::mutex mtx_;
  std::vector<error> errors_;
};

using error_log_ptr = std::shared_ptr<error_log>;

using latch_ptr = std::shared_ptr<std::latch>;

// std::latch has no timed wait; poll try_wait() until timeout.
static bool latch_count_down_and_wait_for(latch_ptr lptr,
                                          std::chrono::seconds timeout) {
  lptr->count_down();
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!lptr->try_wait()) {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

void test_client(const char* host, uint16_t port, bool wait_before_connect,
                 latch_ptr lptr, error_log_ptr elog_ptr) {
  auto do_wait = [=] {
    if (!latch_count_down_and_wait_for(lptr, 1s)) {
      elog_ptr->append(sec::request_timeout,
                       "timeout while waiting on the latch");
      return;
    }
  };
  // Two workers will wait here. Meaning they will try to connect only after the
  // other two are connected.
  if (wait_before_connect) {
    do_wait();
  }
  auto maybe_fd = net::make_connected_tcp_stream_socket(host, port, 1s);
  if (!maybe_fd) {
    elog_ptr->append(maybe_fd.error());
    return;
  }
  auto fd = *maybe_fd;
  net::socket_guard guard{fd};
  // Two workers will wait here after connecting to delay when the other two
  // threads are trying to connect.
  if (!wait_before_connect) {
    do_wait();
  }
  // This sleep is to keep the connection open for a while in order to trigger
  // the max-connections limit.
  std::this_thread::sleep_for(50ms);
  // Send the HTTP request.
  auto request = detail::format("GET /status HTTP/1.1\r\n"
                                "Host: localhost:{}\r\n"
                                "User-Agent: AwesomeLib/1.0\r\n\r\n",
                                port);
  if (auto res = net::write(fd, as_bytes(std::span{request}));
      res != static_cast<ptrdiff_t>(request.size())) {
    elog_ptr->append(sec::socket_operation_failed,
                     "failed to send HTTP request");
    return;
  }
  // We don't really care about the response. Just read the first 10 bytes.
  if (auto err = net::receive_timeout(fd, 1s); err.valid()) {
    elog_ptr->append(err);
    return;
  }
  byte_buffer buf;
  buf.resize(10);
  if (auto res = net::read(fd, buf); res != 10) {
    auto msg = detail::format("failed to read HTTP response: {}",
                              net::last_socket_error_as_string());
    elog_ptr->append(sec::socket_operation_failed, std::move(msg));
  }
}

constexpr auto ok = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK"sv;

std::string read_request(net::stream_socket fd) {
  auto buf = byte_buffer(512);
  auto request = std::string{};
  while (request.find("\r\n\r\n") == std::string::npos) {
    auto n = net::read(fd, buf);
    if (n <= 0)
      return {};
    request.append(to_string_view(buf).substr(0, n));
  }
  return request;
}

bool write_text(net::stream_socket fd, std::string_view text) {
  while (!text.empty()) {
    auto n = net::write(fd, as_bytes(std::span{text}));
    if (n <= 0)
      return false;
    text.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

bool reply_ok(net::socket_guard<net::stream_socket> peer, timespan delay) {
  if (read_request(peer.get()).empty())
    return false;
  std::this_thread::sleep_for(delay);
  return write_text(peer.get(), ok);
}

actor_system_config& init(actor_system_config& cfg) {
  cfg.set("caf.scheduler.max-threads", 2);
  cfg.load<net::middleman>();
  return cfg;
}

struct fixture {
  actor_system_config cfg;
  actor_system sys;

  fixture() : sys(init(cfg)) {
    // nop
  }

  template <class Connector = socket_connector>
  auto make_sync_client(size_t send_buffer_size = 0) {
    auto& self = test::runnable::current();
    auto [server, client] = self.unbox(net::make_stream_socket_pair());
    auto peer = net::make_socket_guard(server);
    auto fd = net::make_socket_guard(client);
    self.require(net::receive_timeout(server, 5s).empty());
    self.require(net::allow_sigpipe(server, false).empty());
    if (send_buffer_size > 0)
      self.require(net::send_buffer_size(client, send_buffer_size).empty());
    auto builder = net::http::with_v2(sys)
                     .sync()
                     .connect(make_uri("http://example.org/"))
                     .connector(std::make_unique<Connector>(fd.release()));
    return std::pair{std::move(peer), std::move(builder)};
  }

  auto await_response(std::future<expected<net::http::response>>& result) {
    auto& self = test::runnable::current();
    self.require(result.wait_for(3s) == std::future_status::ready);
    return result.get();
  }
};

} // namespace

WITH_FIXTURE(fixture) {

TEST("connection lifetime tracking with outstanding requests") {
  // Create an accept socket with the port chosen by the OS.
  auto acceptor = unbox(net::make_tcp_accept_socket(0));
  auto port = unbox(net::local_port(acceptor));
  auto host = net::is_ipv4(acceptor) ? "127.0.0.1" : "::1";
  // Promise to capture the first request.
  auto prom = std::make_shared<std::promise<net::http::request>>();
  auto fut = std::optional{prom->get_future()};
  // Launch our server with max_connections = 1.
  auto hdl = net::http::with(sys)
               .accept(acceptor)
               .max_connections(1)
               .route("/test", net::http::method::get,
                      [prom](net::http::responder& res) mutable {
                        // Store the first request in the promise and respond
                        // with 200 OK for subsequent requests.
                        if (prom) {
                          prom->set_value(std::move(res).to_request());
                          prom.reset();
                          return;
                        }
                        res.respond(net::http::status::ok);
                      })
               .start();
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  // Helper to send a request and wait for response with timeout.
  auto send_and_receive = [host, port](auto rel_timeout,
                                       bool wait_for_response) {
    auto maybe_fd = net::make_connected_tcp_stream_socket(host, port,
                                                          rel_timeout);
    if (!maybe_fd)
      return false;
    auto fd = *maybe_fd;
    net::socket_guard guard{fd};
    auto request = detail::format("GET /test HTTP/1.1\r\n"
                                  "Host: localhost:{}\r\n\r\n",
                                  port);
    if (net::write(fd, as_bytes(std::span{request}))
        != static_cast<ptrdiff_t>(request.size()))
      return false;
    if (wait_for_response) {
      if (auto err = net::receive_timeout(fd, rel_timeout); err.valid())
        return false;
      byte_buffer buf;
      buf.resize(100);
      return net::read(fd, buf) > 0;
    }
    return true;
  };
  // Connect and send, then close the socket without waiting for a response.
  check(send_and_receive(200ms, false));
  require(fut->wait_for(1s) == std::future_status::ready);
  // Try a second client while the request from the first client is still
  // around. The TCP connection might succeed (kernel backlog), but the HTTP
  // request should timeout because max_connections = 1.
  {
    auto req = fut->get();
    fut = std::nullopt;
    check(!send_and_receive(200ms, true));
    req.respond(net::http::status::ok, "text/plain", "done");
  }
  // No active connection left, so a new connection can be established again.
  check(send_and_receive(200ms, true));
}

TEST("requests become orphaned when the connection is closed") {
  // Create an accept socket with the port chosen by the OS.
  auto acceptor = unbox(net::make_tcp_accept_socket(0));
  auto port = unbox(net::local_port(acceptor));
  auto host = net::is_ipv4(acceptor) ? "127.0.0.1" : "::1";
  // Promise to capture the first request.
  auto prom = std::make_shared<std::promise<net::http::request>>();
  auto fut = std::optional{prom->get_future()};
  // Launch our server with max_connections = 1.
  auto hdl = net::http::with(sys)
               .accept(acceptor)
               .max_connections(1)
               .route("/test", net::http::method::get,
                      [prom](net::http::responder& res) mutable {
                        // Store the first request in the promise and respond
                        // with 200 OK for subsequent requests.
                        if (prom) {
                          prom->set_value(std::move(res).to_request());
                          prom.reset();
                          return;
                        }
                        res.respond(net::http::status::ok);
                      })
               .start();
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  // Helper to send a request and wait for response with timeout.
  auto send_and_receive = [host, port](auto rel_timeout,
                                       bool wait_for_response) {
    auto maybe_fd = net::make_connected_tcp_stream_socket(host, port,
                                                          rel_timeout);
    if (!maybe_fd)
      return false;
    auto fd = *maybe_fd;
    net::socket_guard guard{fd};
    auto request = detail::format("GET /test HTTP/1.1\r\n"
                                  "Host: localhost:{}\r\n\r\n",
                                  port);
    if (net::write(fd, as_bytes(std::span{request}))
        != static_cast<ptrdiff_t>(request.size()))
      return false;
    if (wait_for_response) {
      if (auto err = net::receive_timeout(fd, rel_timeout); err.valid())
        return false;
      byte_buffer buf;
      buf.resize(100);
      return net::read(fd, buf) > 0;
    }
    return true;
  };
  // Connect and send, then close the socket without waiting for a response.
  check(send_and_receive(200ms, false));
  require(fut->wait_for(1s) == std::future_status::ready);
  // The request should become orphaned since the client closed the socket.
  auto req = fut->get();
  auto start = std::chrono::steady_clock::now();
  while (!req.orphaned() && std::chrono::steady_clock::now() - start < 1s) {
    std::this_thread::sleep_for(20ms);
  }
  check(req.orphaned());
}

TEST("requests become orphaned when disposing the server") {
  // Create an accept socket with the port chosen by the OS.
  auto acceptor = unbox(net::make_tcp_accept_socket(0));
  auto port = unbox(net::local_port(acceptor));
  auto host = net::is_ipv4(acceptor) ? "127.0.0.1" : "::1";
  // Promise to capture the first request.
  auto prom = std::make_shared<std::promise<net::http::request>>();
  auto fut = std::optional{prom->get_future()};
  // Launch our server with max_connections = 1.
  auto hdl = net::http::with(sys)
               .accept(acceptor)
               .max_connections(1)
               .route("/test", net::http::method::get,
                      [prom](net::http::responder& res) mutable {
                        // Store the first request in the promise and respond
                        // with 200 OK for subsequent requests.
                        if (prom) {
                          prom->set_value(std::move(res).to_request());
                          prom.reset();
                          return;
                        }
                        res.respond(net::http::status::ok);
                      })
               .start();
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  // Connect to the server.
  auto maybe_fd = net::make_connected_tcp_stream_socket(host, port, 200ms);
  require_has_value(maybe_fd);
  auto fd = *maybe_fd;
  net::socket_guard guard{fd};
  auto request = detail::format("GET /test HTTP/1.1\r\n"
                                "Host: localhost:{}\r\n\r\n",
                                port);
  require_eq(net::write(fd, as_bytes(std::span{request})),
             static_cast<ptrdiff_t>(request.size()));
  // The server should emit the request now.
  require(fut->wait_for(1s) == std::future_status::ready);
  // Disposing the server should cause the request to become orphaned.
  auto req = fut->get();
  hdl->dispose();
  auto start = std::chrono::steady_clock::now();
  while (!req.orphaned() && std::chrono::steady_clock::now() - start < 1s) {
    std::this_thread::sleep_for(20ms);
  }
  check(req.orphaned());
}

TEST("GH-2226 regression") {
  // Create an accept socket with the port chosen by the OS.
  auto acceptor = unbox(net::make_tcp_accept_socket(0));
  auto port = unbox(net::local_port(acceptor));
  auto host = net::is_ipv4(acceptor) ? "127.0.0.1" : "::1";
  // Launch our server.
  auto hdl = net::http::with(sys)
               .accept(acceptor)
               .max_connections(2)
               .route("/status", net::http::method::get,
                      [](net::http::responder& res) {
                        res.respond(net::http::status::no_content);
                      })
               .start();
  require_has_value(hdl);
  // Launch our four clients.
  auto latch = std::make_shared<std::latch>(4);
  auto elog = std::make_shared<error_log>();
  std::thread clients[4];
  // Two clients connect right away, the other two wait on the latch until the
  // first two connections have been established.
  clients[0] = std::thread(test_client, host, port, true, latch, elog);
  clients[1] = std::thread(test_client, host, port, true, latch, elog);
  clients[2] = std::thread(test_client, host, port, false, latch, elog);
  clients[3] = std::thread(test_client, host, port, false, latch, elog);
  // Wait for all clients. At most they will run for about 1 second due to the
  // timeouts in the client code.
  for (auto& client : clients) {
    client.join();
  }
  // Wrap up and print client errors, if any.
  hdl->dispose();
  check_eq(elog->errors(), std::vector<error>{});
}

SCENARIO("a server responds with status 503 on queue overloads") {
  GIVEN("a HTTP server queueing incoming requests asynchronously") {
    auto capacity = defaults::flow::buffer_size;
    auto live_count = size_t{4};
    auto overflow_count = size_t{2};
    auto acceptor = unbox(net::make_tcp_accept_socket(0));
    auto port = unbox(net::local_port(acceptor));
    auto ipv4 = net::is_ipv4(acceptor);
    auto host = ipv4 ? "127.0.0.1" : "::1";
    auto uri_host = ipv4 ? host : "[::1]";
    async::consumer_resource<net::http::request> requests;
    auto hdl = net::http::with(sys)
                 .accept(acceptor)
                 .max_connections(capacity + overflow_count)
                 .start([&requests](auto pull) { requests = std::move(pull); });
    require_has_value(hdl);
    detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
    require(requests.valid());
    auto request_buffer = requests.try_open();
    require(request_buffer != nullptr);
    async::blocking_consumer<net::http::request> consumer{request_buffer};
    auto send_get = [this, uri_host, port](size_t i) {
      uri u;
      auto err = parse(detail::format("http://{}:{}/{}", uri_host, port, i), u);
      require(err.empty());
      return net::http::with_v2(sys)
        .async()
        .connect(std::move(u))
        .connection_timeout(1s)
        .max_retry_count(1)
        .get();
    };
    WHEN("filling the queue capacity") {
      std::vector<async::future<net::http::response>> futures;
      futures.reserve(live_count);
      for (auto i = size_t{0}; i < live_count; ++i)
        futures.push_back(send_get(i));
      // Fill the remaining slots with requests from clients that disconnect
      // after sending, so we don't need two open sockets per queued request.
      for (auto i = live_count; i < capacity; ++i) {
        auto fd = unbox(net::make_connected_tcp_stream_socket(host, port, 1s));
        net::socket_guard guard{fd};
        auto req = detail::format("GET /{} HTTP/1.1\r\nHost: localhost\r\n\r\n",
                                  i);
        require_eq(net::write(fd, as_bytes(std::span{req})),
                   static_cast<ptrdiff_t>(req.size()));
      }
      // Wait until the server has queued all requests (without draining).
      auto deadline = std::chrono::steady_clock::now() + 5s;
      while (request_buffer->available() < capacity
             && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
      }
      require_eq(request_buffer->available(), capacity);
      THEN("the queued futures are pending") {
        for (auto& fut : futures) {
          require(fut.valid());
          check(fut.pending());
        }
      }
      AND_THEN("any subsequent request receives a 503 response") {
        std::vector<async::future<net::http::response>> overflow;
        overflow.reserve(overflow_count);
        for (auto i = size_t{0}; i < overflow_count; ++i)
          overflow.push_back(send_get(capacity + i));
        for (auto& fut : overflow) {
          auto res = fut.get(2s);
          require_has_value(res);
          check_eq(res->code(), net::http::status::service_unavailable);
          check_eq(to_string_view(res->body()),
                   "service unavailable: request could not be queued"sv);
        }
        check_eq(request_buffer->available(), capacity);
      }
      AND_THEN("the remaining clients receive matching responses") {
        // Echo the request path so each future can be matched.
        for (auto i = size_t{0}; i < capacity; ++i) {
          net::http::request req;
          auto result = consumer.pull(async::delay_errors, req, 5s);
          require_eq(result, async::read_result::ok);
          auto echo = std::string{req.header().path()};
          req.respond(net::http::status::ok, "text/plain", echo);
        }
        for (auto i = size_t{0}; i < live_count; ++i) {
          auto res = futures[i].get(5s);
          require_has_value(res);
          check_eq(res->code(), net::http::status::ok);
          check_eq(to_string_view(res->body()), detail::format("/{}", i));
        }
        check_eq(request_buffer->available(), 0u);
      }
    }
  }
}

TEST("canceling a request consumer releases the buffer and rejects requests") {
  auto acceptor = unbox(net::make_tcp_accept_socket(0));
  auto port = unbox(net::local_port(acceptor));
  auto host = net::is_ipv4(acceptor) ? "127.0.0.1" : "[::1]";
  async::consumer_resource<net::http::request> requests;
  auto hdl = net::http::with(sys).accept(acceptor).start(
    [&requests](auto pull) { requests = std::move(pull); });
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  auto request_buffer = requests.try_open();
  require(request_buffer != nullptr);
  check_eq(request_buffer->capacity(), defaults::flow::buffer_size);
  auto endpoint
    = unbox(make_uri(detail::format("http://{}:{}/test", host, port)));
  auto send_get = [this, &endpoint] {
    return net::http::with_v2(sys)
      .async()
      .connect(endpoint)
      .connection_timeout(1s)
      .max_retry_count(1)
      .get();
  };
  auto pending = send_get();
  {
    async::blocking_consumer<net::http::request> consumer{request_buffer};
    // Cancel with an outstanding request to verify that the queue releases it.
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!request_buffer->has_data()
           && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(10ms);
    }
    require_eq(request_buffer->available(), 1u);
    check(pending.pending());
    request_buffer.reset();
  }
  // The pending request receives an error when its response promise breaks.
  auto abandoned = pending.get(2s);
  require_has_value(abandoned);
  check_eq(abandoned->code(), net::http::status::internal_server_error);
  auto res = send_get().get(2s);
  require_has_value(res);
  check_eq(res->code(), net::http::status::service_unavailable);
}

TEST("disposing an HTTP server closes its request queue") {
  auto [server_fd, client_fd] = unbox(net::make_stream_socket_pair());
  net::socket_guard client_guard{client_fd};
  async::consumer_resource<net::http::request> requests;
  auto hdl = net::http::with(sys).serve(server_fd).start(
    [&requests](auto pull) { requests = std::move(pull); });
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  auto consumer = async::make_blocking_consumer(std::move(requests));
  require_has_value(consumer);
  hdl->dispose();
  net::http::request req;
  check_eq(consumer->pull(async::delay_errors, req, 2s),
           async::read_result::stop);
}

TEST("GH-2309 Host header field in outgoing requests") {
  auto parse_uri = [this](std::string_view sv) {
    uri u;
    auto err = parse(sv, u);
    require(err.empty());
    return u;
  };
  auto [server_fd, client_fd] = unbox(net::make_stream_socket_pair());
  std::promise<std::string> prom;
  auto host_fut = prom.get_future();
  auto hdl
    = net::http::with(sys)
        .serve(server_fd)
        .route("/host-check", net::http::method::get,
               [prom = std::move(prom)](net::http::responder& res) mutable {
                 prom.set_value(std::string{res.header().field("Host")});
                 res.respond(net::http::status::ok, "text/plain", "");
               })
        .start();
  require_has_value(hdl);
  detail::scope_guard hdl_guard{[hdl]() mutable noexcept { hdl->dispose(); }};
  auto assert_request_host_is = [this, &host_fut,
                                 client_fd](const caf::uri& uri,
                                            std::string_view expected_host) {
    auto client_res
      = net::http::with(sys)
          .connect(uri)
          .connector(std::make_unique<socket_connector>(client_fd))
          .connection_timeout(1s)
          .max_retry_count(1)
          .get();
    require_has_value(client_res);
    auto maybe_resp = client_res->first.get(1s);
    require_has_value(maybe_resp);
    require(host_fut.wait_for(1s) == std::future_status::ready);
    check_eq(host_fut.get(), expected_host);
  };

  SECTION("http IPv4 with non-default port") {
    assert_request_host_is(parse_uri("http://127.0.0.1:8080/host-check"),
                           "127.0.0.1:8080");
  }
  SECTION("http IPv4 omitted port") {
    assert_request_host_is(parse_uri("http://127.0.0.1/host-check"),
                           "127.0.0.1");
  }
  SECTION("http IPv4 explicit default port") {
    assert_request_host_is(parse_uri("http://127.0.0.1:80/host-check"),
                           "127.0.0.1");
  }
  SECTION("http hostname with non-default port") {
    assert_request_host_is(parse_uri("http://api.example.org:3000/host-check"),
                           "api.example.org:3000");
  }
  SECTION("http IPv6 with non-default port") {
    assert_request_host_is(parse_uri("http://[::1]:9090/host-check"),
                           "[::1]:9090");
  }
  SECTION("http IPv6 omitted port") {
    assert_request_host_is(parse_uri("http://[::1]/host-check"), "[::1]");
  }
  SECTION("http IPv6 explicit default port") {
    assert_request_host_is(parse_uri("http://[::1]:80/host-check"), "[::1]");
  }
}

TEST("synchronous HTTP requests can outlast the connection timeout") {
  auto [peer, client] = make_sync_client();
  auto server = std::async(std::launch::async, reply_ok, std::move(peer),
                           200ms);
  SECTION("the request timeout defaults to infinite") {
    require_has_value(std::move(client).connection_timeout(50ms).get());
  }
  SECTION("a large finite timeout does not overflow the clock") {
    auto res = std::move(client)
                 .connection_timeout(50ms)
                 .request_timeout(infinite - 1ns)
                 .get();
    require_has_value(res);
  }
  check(server.get());
}

TEST("the request timeout starts after connecting") {
  struct delayed_connector : socket_connector {
    using socket_connector::socket_connector;

    expected<net::stream_socket> connect(const std::string& host, uint16_t port,
                                         timespan timeout, size_t retries,
                                         timespan delay) override {
      std::this_thread::sleep_for(1100ms);
      return socket_connector::connect(host, port, timeout, retries, delay);
    }
  };
  auto [peer, client] = make_sync_client<delayed_connector>();
  auto server = std::async(std::launch::async, reply_ok, std::move(peer), 0ms);
  auto res = std::move(client).connection_timeout(5s).request_timeout(1s).get();
  require_has_value(res);
  check(server.get());
}

TEST("negative request timeouts fail before connecting") {
  struct unexpected_connector : detail::connector {
    expected<net::stream_socket> connect(const std::string&, uint16_t, timespan,
                                         size_t, timespan) override {
      test::runnable::current().fail("unexpected connection attempt");
    }
  };
  auto res = net::http::with_v2(sys)
               .sync()
               .connect(make_uri("http://example.org/"))
               .connector(std::make_unique<unexpected_connector>())
               .request_timeout(-1ns)
               .get();
  require(!res);
  check_eq(res.error(), sec::invalid_argument);
}

TEST("expired request deadlines close the connection before sending") {
  auto read_byte = [](auto fd) {
    auto buf = byte_buffer(1);
    return net::read(fd.get(), buf);
  };
  for (auto timeout : {0ns, 1ns}) {
    auto [peer, client] = make_sync_client();
    auto server = std::async(std::launch::async, read_byte, std::move(peer));
    auto res = std::move(client).request_timeout(timeout).post(
      byte_buffer(1024ul * 1024));
    require(!res);
    check_eq(res.error(), sec::request_timeout);
    check_eq(server.get(), 0);
  }
}

TEST("the request timeout covers the entire HTTP response") {
  std::future<expected<net::http::response>> result;
  auto [peer, client] = make_sync_client();
  auto get_with_timeout = [&](timespan timeout) {
    result = std::async(std::launch::async, [client = std::move(client),
                                             timeout]() mutable {
      return std::move(client).request_timeout(timeout).get();
    });
    require(read_request(peer.get()).starts_with("GET / HTTP/1.1\r\n"));
  };
  auto expect_timeout = [&] {
    auto res = await_response(result);
    require(!res);
    check_eq(res.error(), sec::request_timeout);
    auto buf = byte_buffer(1);
    check_eq(net::read(peer.get(), buf), 0);
  };
  SECTION("the server sends no response") {
    get_with_timeout(500ms);
    expect_timeout();
  }
  SECTION("103 Early Hints leaves the deadline active") {
    get_with_timeout(500ms);
    require(write_text(peer.get(), "HTTP/1.1 103 Early Hints\r\n\r\n"sv));
    expect_timeout();
  }
  SECTION("body fragments do not restart the timer") {
    get_with_timeout(500ms);
    require(write_text(peer.get(),
                       "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n"sv));
    // An idle timeout would allow all ten bytes to arrive.
    auto fragments = 0;
    while (fragments < 10 && write_text(peer.get(), "x"sv)) {
      ++fragments;
      if (result.wait_for(100ms) == std::future_status::ready)
        break;
    }
    check_gt(fragments, 0);
    check_lt(fragments, 10);
    auto res = await_response(result);
    require(!res);
    check_eq(res.error(), sec::request_timeout);
  }
  SECTION("the client returns HTTP 408 as a server response") {
    get_with_timeout(10s);
    require(write_text(peer.get(), "HTTP/1.1 408 Request Timeout\r\n"
                                   "Content-Length: 4\r\n\r\nlate"sv));
    auto res = await_response(result);
    require_has_value(res);
    check_eq(res->code(), net::http::status::request_timeout);
    check_eq(to_string_view(res->body()), "late"sv);
  }
  SECTION("101 Switching Protocols completes the exchange") {
    get_with_timeout(10s);
    require(write_text(peer.get(),
                       "HTTP/1.1 101 Switching Protocols\r\n"
                       "Connection: Upgrade\r\nUpgrade: example\r\n\r\n"sv));
    auto res = await_response(result);
    require_has_value(res);
    check_eq(res->code(), net::http::status::switching_protocols);
  }
}

TEST("request timeouts interrupt blocked HTTP uploads") {
  constexpr auto upload_size = 1024ul * 1024;
  // Close the peer before joining the worker if an assertion fails.
  std::future<expected<net::http::response>> result;
  auto [peer, client] = make_sync_client(4096);
  auto post_with_timeout = [&](timespan timeout) {
    result = std::async(std::launch::async, [client = std::move(client),
                                             timeout]() mutable {
      return std::move(client).request_timeout(timeout).post(
        byte_buffer(upload_size));
    });
  };
  SECTION("the upload times out when the server stops reading") {
    post_with_timeout(100ms);
    auto res = await_response(result);
    require(!res);
    check_eq(res.error(), sec::request_timeout);
  }
  SECTION("an early response ends the upload") {
    post_with_timeout(10s);
    require(read_request(peer.get()).starts_with("POST "));
    require(write_text(peer.get(), "HTTP/1.1 413 Payload Too Large\r\n"
                                   "Content-Length: 0\r\n\r\n"sv));
    auto res = await_response(result);
    require_has_value(res);
    check_eq(res->code(), net::http::status::payload_too_large);
  }
  SECTION("a malformed response aborts the upload") {
    post_with_timeout(10s);
    require(read_request(peer.get()).starts_with("POST "));
    require(write_text(peer.get(), "INVALID\r\n\r\n"sv));
    auto res = await_response(result);
    require(!res);
    check_eq(res.error(), sec::protocol_error);
  }
  SECTION("an interim response does not interrupt the upload") {
    post_with_timeout(10s);
    auto request = read_request(peer.get());
    auto [header, body] = split_by(request, "\r\n\r\n");
    require(header.starts_with("POST "));
    require(write_text(peer.get(), "HTTP/1.1 100 Continue\r\n\r\n"sv));
    auto buf = byte_buffer(64ul * 1024);
    for (auto received = body.size(); received < upload_size;) {
      auto n = net::read(peer.get(), buf);
      require_gt(n, 0);
      received += static_cast<size_t>(n);
    }
    require(write_text(peer.get(), ok));
    auto res = await_response(result);
    require_has_value(res);
    check_eq(res->code(), net::http::status::ok);
  }
}

} // WITH_FIXTURE(fixture)
