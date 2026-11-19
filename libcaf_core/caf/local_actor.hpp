// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#pragma once

#include "caf/abstract_actor.hpp"
#include "caf/actor.hpp"
#include "caf/actor_cast.hpp"
#include "caf/actor_clock.hpp"
#include "caf/actor_config.hpp"
#include "caf/actor_system.hpp"
#include "caf/behavior.hpp"
#include "caf/caf_deprecated.hpp"
#include "caf/detail/assert.hpp"
#include "caf/detail/core_export.hpp"
#include "caf/detail/monitor_action.hpp"
#include "caf/detail/send_type_check.hpp"
#include "caf/detail/typed_actor_util.hpp"
#include "caf/detail/unique_function.hpp"
#include "caf/disposable.hpp"
#include "caf/error.hpp"
#include "caf/fwd.hpp"
#include "caf/mailbox_element.hpp"
#include "caf/message.hpp"
#include "caf/message_id.hpp"
#include "caf/message_priority.hpp"
#include "caf/response_promise.hpp"
#include "caf/response_type.hpp"
#include "caf/send.hpp"
#include "caf/spawn_options.hpp"
#include "caf/telemetry/actor_metrics.hpp"
#include "caf/timespan.hpp"

#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>

namespace caf {

/// Base class for actors running on this node, either
/// living in an own thread or cooperatively scheduled.
class CAF_CORE_EXPORT local_actor : public abstract_actor {
public:
  // -- friends ----------------------------------------------------------------

  friend class mail_cache;

  // -- member types -----------------------------------------------------------

  /// Defines a monotonic clock suitable for measuring intervals.
  using clock_type = std::chrono::steady_clock;

  /// Result of consume.
  enum class consume_result {
    /// The actor consumed the message.
    consumed,
    /// The actor terminated and `consume` may no longer be called.
    terminated,
    /// The actor found no matching handler for the message.
    skipped,
  };

  // -- constructors, destructors, and assignment operators --------------------

  explicit local_actor(actor_config& cfg);

  void on_cleanup(const error&) override;

  // -- pure virtual modifiers -------------------------------------------------

  virtual bool launch_delayed() = 0;

  virtual void launch(detail::private_thread* worker, scheduler* ctx) = 0;

  // -- time -------------------------------------------------------------------

  /// Returns the current time.
  clock_type::time_point now() const noexcept;

  // -- timeout management -----------------------------------------------------

  /// Requests a new timeout for `mid`.
  /// @pre `mid.is_request()`
  disposable request_response_timeout(timespan d, message_id mid);

  // -- printing ---------------------------------------------------------------

  /// Adds a new line to stdout.
  template <class... Args>
  void println(std::string_view fmt, Args&&... args) {
    system().println(fmt, std::forward<Args>(args)...);
  }

  /// Adds a new line to stdout.
  template <class... Args>
  void println(term color, std::string_view fmt, Args&&... args) {
    system().println(color, fmt, std::forward<Args>(args)...);
  }

  // -- spawn functions --------------------------------------------------------

  template <class T, spawn_options Os = no_spawn_options, class... Ts>
  infer_handle_from_class_t<T> spawn(Ts&&... xs) {
    actor_config cfg{Os, context(), this};
    cfg.mbox_factory = system().mailbox_factory();
    return eval_opts(Os, system().spawn_class<T>(cfg, std::forward<Ts>(xs)...));
  }

  template <spawn_options Options = no_spawn_options, class CustomSpawn,
            class... Args>
  typename CustomSpawn::handle_type spawn(CustomSpawn, Args&&... args) {
    actor_config cfg{Options, context(), this};
    cfg.mbox_factory = system().mailbox_factory();
    return eval_opts(Options, CustomSpawn::do_spawn(
                                system(), cfg, std::forward<Args>(args)...));
  }

  template <spawn_options Os = no_spawn_options, class F, class... Ts>
  infer_handle_from_fun_t<F> spawn(F fun, Ts&&... xs) {
    using impl = infer_impl_from_fun_t<F>;
    static constexpr bool spawnable = detail::spawnable<F, impl, Ts...>();
    static_assert(spawnable,
                  "cannot spawn function-based actor with given arguments");
    actor_config cfg{Os, context(), this};
    cfg.mbox_factory = system().mailbox_factory();
    std::bool_constant<spawnable> enabled;
    return eval_opts(Os, system().spawn_functor(enabled, cfg, fun,
                                                std::forward<Ts>(xs)...));
  }

  /// Spawns a function-based actor with the given name.
  template <spawn_options Os = no_spawn_options, class F, class... Ts>
    requires(!detail::is_actor_from_state<std::decay_t<F>>)
  auto spawn_named(std::string_view name, F fun, Ts&&... xs) {
    using impl = infer_impl_from_fun_t<F>;
    static constexpr bool spawnable = detail::spawnable<F, impl, Ts...>();
    static_assert(spawnable,
                  "cannot spawn function-based actor with given arguments");
    actor_config cfg{Os, context(), this};
    cfg.name = name;
    cfg.mbox_factory = system().mailbox_factory();
    return eval_opts(Os,
                     system().spawn_functor(std::bool_constant<spawnable>{},
                                            cfg, fun, std::forward<Ts>(xs)...));
  }

  /// Spawns an actor from state with the given name.
  template <spawn_options Options = no_spawn_options, class State,
            class... Args>
  typename actor_from_state_t<State>::handle_type
  spawn_named(std::string_view name, actor_from_state_t<State>,
              Args&&... args) {
    actor_config cfg{Options, context(), this};
    cfg.name = name;
    cfg.mbox_factory = system().mailbox_factory();
    return eval_opts(Options, actor_from_state_t<State>::do_spawn(
                                system(), cfg, std::forward<Args>(args)...));
  }

  // -- sending asynchronous messages ------------------------------------------

  /// Sends an exit message to `receiver`.
  void send_exit(const strong_actor_ptr& receiver, error reason);

  /// Sends an exit message to `receiver`.
  template <class Handle>
  void send_exit(const Handle& receiver, error reason) {
    if (receiver)
      receiver->enqueue(
        make_mailbox_element({ctrl(), add_ref}, make_message_id(),
                             exit_msg{address(), std::move(reason)}),
        context());
  }

  template <message_priority Priority = message_priority::normal, class Handle,
            class T, class... Ts>
  CAF_DEPRECATED("use anon_mail instead")
  void anon_send(const Handle& receiver, T&& arg, Ts&&... args) {
    detail::send_type_check<none_t, Handle, T, Ts...>();
    do_anon_send(actor_cast<abstract_actor*>(receiver), Priority,
                 make_message(std::forward<T>(arg), std::forward<Ts>(args)...));
  }

  template <message_priority Priority = message_priority::normal, class Handle,
            class T, class... Ts>
  CAF_DEPRECATED("use anon_mail instead")
  disposable
    scheduled_anon_send(const Handle& receiver, actor_clock::time_point timeout,
                        T&& arg, Ts&&... args) {
    detail::send_type_check<none_t, Handle, T, Ts...>();
    return do_scheduled_anon_send(
      actor_cast<strong_actor_ptr>(receiver), Priority, timeout,
      make_message(std::forward<T>(arg), std::forward<Ts>(args)...));
  }

  template <message_priority Priority = message_priority::normal, class Handle,
            class T, class... Ts>
  CAF_DEPRECATED("use anon_mail instead")
  disposable delayed_anon_send(const Handle& receiver,
                               actor_clock::duration_type timeout, T&& arg,
                               Ts&&... args) {
    return scheduled_anon_send(receiver, clock().now() + timeout,
                               std::forward<T>(arg), std::forward<Ts>(args)...);
  }

  // -- miscellaneous actor operations -----------------------------------------

  /// Returns the execution unit currently used by this actor.
  scheduler* context() const noexcept {
    return context_;
  }

  /// Sets the execution unit for this actor.
  void context(scheduler* x) noexcept {
    context_ = x;
  }

  /// Returns the hosting actor system.
  actor_system& system() const noexcept {
    return home_system();
  }

  /// Returns the config of the hosting actor system.
  const actor_system_config& config() const noexcept {
    return system().config();
  }

  /// Returns the clock of the actor system.
  actor_clock& clock() const noexcept {
    return home_system().clock();
  }

  /// Returns a pointer to the sender of the current message.
  /// @pre `current_mailbox_element() != nullptr`
  strong_actor_ptr& current_sender() noexcept {
    CAF_ASSERT(current_element_);
    return current_element_->sender;
  }

  /// Returns the ID of the current message.
  message_id current_message_id() noexcept {
    CAF_ASSERT(current_element_);
    return current_element_->mid;
  }

  /// Returns the ID of the current message and marks the ID stored in the
  /// current mailbox element as answered.
  message_id take_current_message_id() noexcept {
    CAF_ASSERT(current_element_);
    auto result = current_element_->mid;
    current_element_->mid.mark_as_answered();
    return result;
  }

  /// Marks the current message ID as answered.
  void drop_current_message_id() noexcept {
    CAF_ASSERT(current_element_);
    current_element_->mid.mark_as_answered();
  }

  /// Returns a pointer to the currently processed mailbox element.
  mailbox_element* current_mailbox_element() noexcept {
    return current_element_;
  }

  /// Returns a pointer to the currently processed mailbox element.
  /// @private
  void current_mailbox_element(mailbox_element* ptr) noexcept {
    current_element_ = ptr;
  }

  /// Adds a unidirectional `monitor` to `node`.
  /// @note Each call to `monitor` creates a new, independent monitor.
  void monitor(const node_id& node);

  /// Removes a monitor from `node`.
  void demonitor(const node_id& node);

  /// Can be overridden to perform cleanup code after an actor
  /// finished execution.
  virtual void on_exit();

  /// Creates a `typed_response_promise` to respond to a request later on.
  /// `make_response_promise<typed_response_promise<int, int>>()`
  /// is equivalent to `make_response_promise<int, int>()`.
  template <class... Ts>
  detail::response_promise_t<Ts...> make_response_promise() {
    using result_t = detail::make_response_promise_helper_t<Ts...>;
    if (current_element_ != nullptr && !current_element_->mid.is_answered()) {
      auto result = result_t{this, *current_element_};
      current_element_->mid.mark_as_answered();
      return result;
    } else {
      return {};
    }
  }

  /// Creates a `response_promise` to respond to a request later on.
  response_promise make_response_promise() {
    return make_response_promise<response_promise>();
  }

  const char* name() const final;

  /// Returns the currently defined fail state. If this reason is not
  /// `none` then the actor will terminate with this error after executing
  /// the current message handler.
  const error& fail_state() const noexcept {
    return fail_state_;
  }

  // -- here be dragons: end of public interface -------------------------------

  /// @cond

  /// Returns a pointer to this actor as a resumable if this actor implements
  /// the resumable interface. Returns `nullptr` otherwise.
  virtual resumable* as_resumable() noexcept;

  auto& builtin_metrics() noexcept {
    return metrics_;
  }

  bool has_metrics_enabled() const noexcept {
    // Either all fields are null or none is.
    return metrics_.processing_time != nullptr;
  }

  template <class ActorHandle>
  ActorHandle eval_opts(spawn_options opts, ActorHandle res) {
    if (has_link_flag(opts)) {
      link_to(res);
    }
    return res;
  }

  // Send an error message to the sender of the current message as a result of a
  // delegate operation that failed.
  void do_delegate_error();

  // Get the sender and message ID for the current message and mark the message
  // ID as answered.
  template <message_priority Priority>
  std::pair<message_id, strong_actor_ptr> do_delegate() {
    auto& mid = current_element_->mid;
    if (mid.is_response() || mid.is_answered())
      return {make_message_id(Priority), std::move(current_element_->sender)};
    message_id result;
    if constexpr (Priority == message_priority::high) {
      result = mid.with_high_priority();
    } else {
      result = mid;
    }
    mid.mark_as_answered();
    return {result, std::move(current_element_->sender)};
  }

  virtual bool initialize(scheduler* sched) = 0;

  /// Tries to consume `what`.
  /// @pre `what != nullptr`
  /// @post `what` remains non-null if the result is `skipped`
  virtual consume_result consume(mailbox_element_ptr& what) = 0;

  template <class T>
  void respond(T& x) {
    response_promise::respond_to(this, current_mailbox_element(), x);
  }

  /// @endcond

protected:
  // -- send functions ---------------------------------------------------------

  /// Sends `msg` as an asynchronous message to `receiver` without sender
  /// information.
  /// @param receiver The receiver for the message.
  /// @param priority The priority for sending the message.
  /// @param msg The message to send.
  void do_anon_send(abstract_actor* receiver, message_priority priority,
                    message&& msg);

  /// Sends `msg` as an asynchronous message to `receiver` after the timeout
  /// without sender information.
  /// @param receiver The receiver for the message.
  /// @param priority The priority for sending the message.
  /// @param timeout The timeout for sending the message.
  /// @param msg The message to send.
  disposable
  do_scheduled_anon_send(strong_actor_ptr receiver, message_priority priority,
                         actor_clock::time_point timeout, message&& msg);

  // -- functions for sub-types ------------------------------------------------

  virtual void do_monitor(abstract_actor* ptr, message_priority prio);

  virtual void do_demonitor(const strong_actor_ptr& whom);

  // -- member variables -------------------------------------------------------

  // identifies the execution unit this actor is currently executed by
  scheduler* context_;

  // pointer to the sender of the currently processed message
  mailbox_element* current_element_;

  /// Factory function for returning initial behavior in function-based actors.
  detail::unique_function<behavior(local_actor*)> initial_behavior_fac_;

  /// The name assigned to this actor. Initialized in the constructor and then
  /// remains constant.
  std::string name_;

  /// Stores the metrics for this actor.
  telemetry::actor_metrics metrics_;

private:
  virtual void do_unstash(mailbox_element_ptr ptr) = 0;
};

} // namespace caf
