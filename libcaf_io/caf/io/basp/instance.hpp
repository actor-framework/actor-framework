// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#pragma once

#include "caf/io/basp/connection_state.hpp"
#include "caf/io/basp/header.hpp"
#include "caf/io/basp/message_queue.hpp"
#include "caf/io/basp/message_type.hpp"
#include "caf/io/basp/routing_table.hpp"
#include "caf/io/basp/worker.hpp"
#include "caf/io/middleman.hpp"

#include "caf/actor_system_config.hpp"
#include "caf/byte_buffer.hpp"
#include "caf/callback.hpp"
#include "caf/detail/io_export.hpp"
#include "caf/detail/worker_hub.hpp"
#include "caf/error.hpp"
#include "caf/proxy_registry.hpp"

#include <limits>

namespace caf::io::basp {

/// @addtogroup BASP
/// @{

/// Describes a protocol instance managing multiple connections.
class CAF_IO_EXPORT instance {
public:
  /// Provides a callback-based interface for certain BASP events.
  class CAF_IO_EXPORT callee {
  public:
    // -- constructors, destructors, and assignment operators ------------------

    explicit callee(actor_system& sys, proxy_registry::backend& backend);

    virtual ~callee();

    // -- pure virtual functions -----------------------------------------------

    /// Called if a server handshake was received and
    /// the connection to `nid` is established.
    virtual void finalize_handshake(const node_id& nid, actor_id aid,
                                    std::set<std::string>& sigs) = 0;

    /// Called whenever a direct connection was closed or a
    /// node became unreachable for other reasons *before*
    /// this node gets erased from the routing table.
    /// @warning The implementing class must not modify the
    ///          routing table from this callback.
    virtual void purge_state(const node_id& nid) = 0;

    /// Called whenever a remote node created a proxy
    /// for one of our local actors.
    virtual void proxy_announced(const node_id& nid, actor_id aid) = 0;

    /// Called whenever BASP learns the ID of a remote node
    /// to which it does not have a direct connection.
    virtual void learned_new_node_directly(const node_id& nid,
                                           bool was_known_indirectly) = 0;

    /// Called whenever BASP learns the ID of a remote node
    /// to which it does not have a direct connection.
    virtual void learned_new_node_indirectly(const node_id& nid) = 0;

    /// Called if a heartbeat was received from `nid`
    virtual void handle_heartbeat() = 0;

    /// Returns the current CAF scheduler context.
    virtual scheduler* current_scheduler() = 0;

    /// Returns the actor namespace associated to this BASP protocol instance.
    proxy_registry& proxies() {
      return namespace_;
    }

    /// Returns a reference to the sent buffer.
    virtual byte_buffer& get_buffer(connection_handle hdl) = 0;

    /// Flushes the underlying write buffer of `hdl`.
    virtual void flush(connection_handle hdl) = 0;

    /// Returns a handle to the callee actor.
    virtual strong_actor_ptr this_actor() = 0;

  protected:
    proxy_registry namespace_;
  };

  /// Describes a function object responsible for writing
  /// the payload for a BASP message.
  using payload_writer = callback<bool(binary_serializer&)>;

  /// Describes a callback function object for `remove_published_actor`.
  using removed_published_actor
    = callback<void(const strong_actor_ptr&, uint16_t)>;

  instance(abstract_broker* parent, callee& lstnr);

  /// Handles received data and returns a config for receiving the
  /// next data or `none` if an error occurred.
  connection_state handle(scheduler* ctx, new_data_msg& dm, header& hdr,
                          bool is_payload);

  /// Sends heartbeat messages to all valid nodes those are directly connected.
  void handle_heartbeat(scheduler* ctx);

  /// Returns a route to `target` or `none` on error.
  std::optional<routing_table::route> lookup(const node_id& target);

  /// Flushes the underlying buffer of `path`.
  void flush(const routing_table::route& path);

  /// Sends a BASP message and implicitly flushes the output buffer of `r`.
  /// This function will update `hdr.payload_len` if a payload was written.
  void write(scheduler* ctx, const routing_table::route& r, header& hdr,
             payload_writer* writer = nullptr);

  /// Adds a new actor to the map of published actors.
  void add_published_actor(uint16_t port, strong_actor_ptr published_actor,
                           std::set<std::string> published_interface);

  /// Removes the actor currently assigned to `port`.
  size_t remove_published_actor(uint16_t port,
                                removed_published_actor* cb = nullptr);

  /// Removes `whom` if it is still assigned to `port` or from all of its
  /// current ports if `port == 0`.
  size_t remove_published_actor(const actor_addr& whom, uint16_t port,
                                removed_published_actor* cb = nullptr);

  /// Delivers `msg` to `dest_node`. Returns `true` when the message was written
  /// to the output buffer, or `false` when there is no route or the message was
  /// dropped locally because it could not be serialized or exceeded
  /// `max_payload_size`. For a dropped response, a bounded error is sent on the
  /// same id before returning.
  bool dispatch(scheduler* ctx, const strong_actor_ptr& sender,
                const node_id& dest_node, uint64_t dest_actor, uint8_t flags,
                message_id mid, const message& msg);

  /// Serializes `msg` to the route for `dest_node` and flushes it. Unlike
  /// `dispatch`, performs no error fallback, so it never recurses. Named
  /// `emit_message` rather than `emit` to avoid clashing with Qt's `emit`
  /// macro in consumers that include Qt headers before `caf/io/all.hpp`.
  bool emit_message(scheduler* ctx, const strong_actor_ptr& sender,
                    const node_id& dest_node, uint64_t dest_actor,
                    uint8_t flags, message_id mid, const message& msg);

  /// Returns the actor namespace associated to this BASP protocol instance.
  proxy_registry& proxies() {
    return callee_.proxies();
  }

  /// Returns the routing table of this BASP instance.
  routing_table& tbl() {
    return tbl_;
  }

  /// Stores the address of a published actor along with its publicly
  /// visible messaging interface.
  using published_actor = std::pair<strong_actor_ptr, std::set<std::string>>;

  /// Maps ports to addresses and interfaces of published actors.
  using published_actor_map = std::unordered_map<uint16_t, published_actor>;

  /// Returns the current mapping of ports to addresses
  /// and interfaces of published actors.
  const published_actor_map& published_actors() const {
    return published_actors_;
  }

  /// Writes a header and optional payload into `buf`. Returns `false` if the
  /// message was dropped (serialization error, or payload over
  /// `max_payload_size`).
  static bool write(actor_system& sys, scheduler* ctx, byte_buffer& buf,
                    header& hdr, payload_writer* pw = nullptr);

  /// Writes the server handshake containing the information of the
  /// actor published at `port` to `buf`. If `port == none` or
  /// if no actor is published at this port then a standard handshake is
  /// written (e.g. used when establishing direct connections on-the-fly).
  /// Returns `false` if the handshake could not be serialized (see `write`).
  bool write_server_handshake(scheduler* ctx, byte_buffer& out_buf,
                              std::optional<uint16_t> port);

  /// Writes the client handshake to `buf`. Returns `false` if the handshake
  /// could not be serialized (see `write`).
  bool write_client_handshake(scheduler* ctx, byte_buffer& buf);

  /// Writes an `announce_proxy` to `buf`.
  void write_monitor_message(scheduler* ctx, byte_buffer& buf,
                             const node_id& dest_node, actor_id aid);

  /// Writes a `kill_proxy` to `buf`.
  void write_down_message(scheduler* ctx, byte_buffer& buf,
                          const node_id& dest_node, actor_id aid,
                          const error& rsn);

  /// Writes a `heartbeat` to `buf`.
  void write_heartbeat(scheduler* ctx, byte_buffer& buf);

  const node_id& this_node() const {
    return this_node_;
  }

  detail::worker_hub<worker>& hub() {
    return hub_;
  }

  message_queue& queue() {
    return queue_;
  }

  actor_system& system() {
    return callee_.proxies().system();
  }

  const actor_system_config& config() {
    return system().config();
  }

  connection_state handle(scheduler* ctx, connection_handle hdl, header& hdr,
                          byte_buffer* payload);

private:
  void forward(scheduler* ctx, const node_id& dest_node, const header& hdr,
               byte_buffer& payload);

  actor_system* sys_;
  routing_table tbl_;
  published_actor_map published_actors_;
  node_id this_node_;
  callee& callee_;
  message_queue queue_;
  detail::worker_hub<worker> hub_;
};

/// @}

} // namespace caf::io::basp
