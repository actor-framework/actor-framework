// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/io/basp/instance.hpp"

#include "caf/test/test.hpp"

#include "caf/io/basp/connection_state.hpp"
#include "caf/io/basp/header.hpp"
#include "caf/io/broker.hpp"
#include "caf/io/middleman.hpp"
#include "caf/io/system_messages.hpp"

#include "caf/actor_system.hpp"
#include "caf/actor_system_config.hpp"
#include "caf/behavior.hpp"
#include "caf/binary_serializer.hpp"
#include "caf/byte_buffer.hpp"
#include "caf/callback.hpp"
#include "caf/message.hpp"
#include "caf/message_id.hpp"
#include "caf/node_id.hpp"
#include "caf/proxy_registry.hpp"
#include "caf/sec.hpp"

#include <future>
#include <map>
#include <optional>
#include <set>
#include <string>

using namespace caf;
using namespace caf::io;
using namespace caf::io::basp;

namespace {

// A proxy backend that creates no proxies; the instance under test never needs
// a working namespace for the send paths we exercise.
struct test_backend : proxy_registry::backend {
  strong_actor_ptr make_proxy(node_id, actor_id) override {
    return {};
  }
  void set_last_hop(node_id*) override {
    // nop
  }
};

// Records the buffers handed out and how often the instance flushed, so tests
// can assert what was written and that the output was handed to the transport.
struct test_callee : instance::callee {
  test_callee(actor_system& sys, proxy_registry::backend& backend)
    : callee(sys, backend) {
    // nop
  }
  void finalize_handshake(const node_id&, actor_id,
                          std::set<std::string>&) override {
  }
  void purge_state(const node_id&) override {
  }
  void proxy_announced(const node_id&, actor_id) override {
  }
  void learned_new_node_directly(const node_id&, bool) override {
  }
  void learned_new_node_indirectly(const node_id&) override {
  }
  void handle_heartbeat() override {
  }
  scheduler* current_scheduler() override {
    return nullptr;
  }
  byte_buffer& get_buffer(connection_handle hdl) override {
    return buffers[hdl];
  }
  void flush(connection_handle) override {
    ++flushes;
  }
  strong_actor_ptr this_actor() override {
    return {};
  }
  std::map<connection_handle, byte_buffer> buffers;
  int flushes = 0;
};

struct fixture {
  actor_system_config cfg;
  actor_system sys;
  test_backend backend;
  std::optional<test_callee> callee;
  actor broker_hdl;
  std::optional<instance> inst;
  node_id remote;
  connection_handle hdl = connection_handle::from_int(1);

  fixture() : sys(load()) {
    callee.emplace(sys, backend);
    // A BASP instance needs an abstract_broker as parent (for the actor system
    // and the routing table). Spawn an idle broker and capture its pointer.
    std::promise<abstract_broker*> parent_promise;
    broker_hdl
      = sys.middleman().spawn_broker([&parent_promise](caf::io::broker* self) {
          parent_promise.set_value(self);
          return behavior{[](int) {}};
        });
    auto* parent = parent_promise.get_future().get();
    inst.emplace(parent, *callee);
    remote
      = make_node_id(42, "0102030405060708090a0b0c0d0e0f1011121314").value();
    inst->tbl().add_direct(hdl, remote);
  }

  actor_system_config& load() {
    cfg.load<io::middleman>();
    return cfg;
  }

  byte_buffer& out() {
    return callee->buffers[hdl];
  }

  std::string oversized() {
    return std::string(static_cast<size_t>(max_payload_size) + 1, 'x');
  }
};

} // namespace

WITH_FIXTURE(fixture) {

// -- instance::write (static, no routing needed) ------------------------------

TEST("write serializes a regular payload and reports success") {
  byte_buffer buf;
  header hdr{message_type::direct_message, 0, 0, 0, 0, 42};
  std::string payload(16, 'x');
  auto writer = make_callback(
    [&](binary_serializer& sink) { return sink.apply(payload); });
  check(instance::write(sys, nullptr, buf, hdr, &writer));
  check_gt(buf.size(), header_size);
}

TEST("write drops a payload above the maximum size and rewinds the buffer") {
  byte_buffer buf;
  header hdr{message_type::direct_message, 0, 0, 0, 0, 42};
  auto payload = oversized();
  auto writer = make_callback(
    [&](binary_serializer& sink) { return sink.apply(payload); });
  check(!instance::write(sys, nullptr, buf, hdr, &writer));
  check(buf.empty());
}

TEST("write serializes a header-only message without a payload") {
  byte_buffer buf;
  header hdr{message_type::heartbeat, 0, 0, 0, 0, 0};
  check(instance::write(sys, nullptr, buf, hdr));
  check_eq(buf.size(), header_size);
}

TEST("write rewinds the buffer when the payload writer fails") {
  byte_buffer buf;
  header hdr{message_type::direct_message, 0, 0, 0, 0, 42};
  auto writer = make_callback([&](binary_serializer&) { return false; });
  check(!instance::write(sys, nullptr, buf, hdr, &writer));
  check(buf.empty());
}

// -- instance::dispatch -------------------------------------------------------

TEST("dispatch delivers a regular message over a direct route") {
  check(inst->dispatch(nullptr, strong_actor_ptr{}, remote, 1u, 0,
                       make_message_id(1u), make_message(int{7})));
  check(!out().empty());
  check_gt(callee->flushes, 0);
}

TEST("dispatch reports failure when there is no route to the destination") {
  auto unknown
    = make_node_id(43, "1112131415161718191a1b1c1d1e1f2021222324").value();
  check(!inst->dispatch(nullptr, strong_actor_ptr{}, unknown, 1u, 0,
                        make_message_id(1u), make_message(int{7})));
}

TEST("dispatch drops an oversized request without a fallback") {
  check(!inst->dispatch(nullptr, strong_actor_ptr{}, remote, 1u, 0,
                        make_message_id(1u), make_message(oversized())));
  check(out().empty());
}

TEST("dispatch answers an oversized response with a bounded error") {
  auto resp = make_message_id(1u).response_id();
  check(resp.is_response());
  check(!inst->dispatch(nullptr, strong_actor_ptr{}, remote, 1u, 0, resp,
                        make_message(oversized())));
  // The oversized reply is dropped, but a small fallback error is written on
  // the same id so the remote requester is not left waiting.
  check(!out().empty());
}

TEST("handle keeps the route when rejecting an oversized header") {
  // Regression: rejecting an oversized header must not erase the route here,
  // so the broker's connection_cleanup can still recover the node id and emit
  // the node-down notification to observers.
  header hdr{message_type::direct_message, 0, max_payload_size + 1, 0, 1, 42};
  byte_buffer wire;
  binary_serializer sink{sys, wire};
  check(sink.apply(hdr));
  new_data_msg dm{hdl, std::move(wire)};
  header parsed;
  auto state = inst->handle(nullptr, dm, parsed, false);
  check(state == malformed_message);
  check(inst->tbl().lookup_direct(hdl) == remote);
}

// -- instance::write_down_message --------------------------------------------

TEST("write_down_message serializes a down notification") {
  byte_buffer buf;
  inst->write_down_message(nullptr, buf, remote, 7u,
                           make_error(sec::runtime_error));
  check(!buf.empty());
}

TEST("write_down_message falls back when the reason is too large") {
  byte_buffer buf;
  inst->write_down_message(nullptr, buf, remote, 7u,
                           make_error(sec::runtime_error, oversized()));
  check(!buf.empty());
}

// -- handshakes ---------------------------------------------------------------

TEST("write_server_handshake succeeds for a normal configuration") {
  byte_buffer buf;
  check(inst->write_server_handshake(nullptr, buf, std::nullopt));
  check(!buf.empty());
}

TEST("write_client_handshake succeeds for a normal configuration") {
  byte_buffer buf;
  check(inst->write_client_handshake(nullptr, buf));
  check(!buf.empty());
}

} // WITH_FIXTURE(fixture)
