// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#pragma once

#include "caf/add_ref.hpp"
#include "caf/cow_tuple.hpp"
#include "caf/detail/atomic_ref_count.hpp"
#include "caf/disposable.hpp"
#include "caf/error.hpp"
#include "caf/flow/coordinator.hpp"
#include "caf/flow/observable_decl.hpp"
#include "caf/flow/observer.hpp"
#include "caf/flow/op/cold.hpp"
#include "caf/flow/op/ucast.hpp"
#include "caf/flow/subscription.hpp"
#include "caf/intrusive_ptr.hpp"
#include "caf/sec.hpp"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace caf::flow::op {

/// Keeps outstanding demand bounded even while ucast is draining its buffer.
template <class T>
class group_by_sink_sub : public ucast_sub<T> {
public:
  using super = ucast_sub<T>;

  group_by_sink_sub(coordinator* parent, ucast_sub_state_ptr<T> state)
    : super(parent, state), state_(state.get()) {
    // nop
  }

  bool disposed() const noexcept override {
    return super::disposed() || !state_->out;
  }

  void request(size_t n) override {
    if (disposed() || n == 0)
      return;
    constexpr auto max = std::numeric_limits<size_t>::max();
    if (state_->is_pulling()) {
      // Wait for ucast to account for the current pull before adding demand.
      if (pending_ == 0)
        this->parent()->delay_fn([self = intrusive_ptr{this, add_ref}] {
          self->request(std::exchange(self->pending_, 0));
        });
      pending_ += std::min(n, max - pending_);
    } else if (state_->demand < max) {
      super::request(std::min(n, max - state_->demand));
    }
  }

private:
  // The base class owns the state until disposal.
  ucast_sub_state<T>* state_;
  size_t pending_ = 0;
};

/// Identifies the group when ucast reports demand or cancellation.
template <class T, class Key, class Owner>
class group_by_sink : public ucast<T>, public ucast_sub_state_listener<T> {
public:
  using state_type = ucast_sub_state<T>;

  group_by_sink(coordinator* parent, Owner* owner, const Key& key)
    : ucast<T>(parent), owner_(owner), key_(key) {
    this->state().listener = this;
  }

  // -- implementation of observable -------------------------------------------

  disposable subscribe(observer<T> out) override {
    auto& state = this->state();
    if (state.closed || state.out)
      return ucast<T>::subscribe(std::move(out));
    state.set_observer(out);
    auto sub = this->parent()->add_child(
      std::in_place_type<group_by_sink_sub<T>>, this->state_ptr());
    out.on_subscribe(subscription{sub});
    return sub->as_disposable();
  }

  // -- implementation of ucast_sub_state_listener -----------------------------

  void on_demand_changed(state_type*) override {
    if (needs_input())
      owner_->activate(key_);
  }

  void on_disposed(state_type* state, bool) override {
    state->closed = true;
    owner_->on_disposed(key_);
  }

  /// Draining reduces demand and buffer size equally.
  [[nodiscard]] bool needs_input() const noexcept {
    return this->demand() > this->buffered();
  }

private:
  // The owner detaches the listener before releasing its sinks.
  Owner* owner_;
  Key key_;
};

/// Publishes the declared groups and routes items to subscribed sinks.
template <class T, class Key, class KeySelector>
class group_by_sub : public subscription::impl_base, public observer_impl<T> {
public:
  // -- member types -----------------------------------------------------------

  using output_type = cow_tuple<Key, observable<T>>;

  using sink_type = group_by_sink<T, Key, group_by_sub>;

  // -- constructors, destructors, and assignment operators --------------------

  group_by_sub(coordinator* parent, observer<output_type> out,
               const KeySelector& key_selector, const std::vector<Key>& keys,
               size_t max_buffered_per_group)
    : parent_(parent),
      out_(std::move(out)),
      key_selector_(key_selector),
      max_buffered_per_group_(max_buffered_per_group) {
    for (const auto& key : keys) {
      auto sink = parent_->add_child(std::in_place_type<sink_type>, this, key);
      groups_.emplace(key, sink);
      pending_.push_back(make_cow_tuple(key, observable<T>{sink}));
    }
  }

  ~group_by_sub() override {
    close_groups({});
  }

  // -- implementation of subscription -----------------------------------------

  coordinator* parent() const noexcept override {
    return parent_;
  }

  bool disposed() const noexcept override {
    return !out_;
  }

  void request(size_t n) override {
    if (out_ && group_demand_ < pending_.size()) {
      group_demand_ += std::min(n, pending_.size() - group_demand_);
      run_later();
    }
  }

  // -- implementation of observer_impl<T> -------------------------------------

  void on_subscribe(subscription sub) override {
    if (upstream_ || src_error_ || !out_) {
      sub.cancel();
      return;
    }
    upstream_ = std::move(sub);
    run_later();
  }

  void on_next(const T& item) override {
    if (!out_ || src_error_)
      return;
    in_flight_ = false;
    auto key = std::invoke(key_selector_, item);
    // The selector may have canceled the subscription.
    if (!out_)
      return;
    auto i = groups_.find(key);
    if (i == groups_.end())
      return stop(make_error(sec::no_such_key));
    // A subscribed sink buffers matching items even while it has no demand.
    if (auto sink = i->second; sink->state().out) {
      if (sink->buffered() == max_buffered_per_group_)
        return stop(make_error(sec::backpressure_overflow));
      sink->push(item);
      // Delivery may have triggered another request or canceled the sink.
      if (!sink->needs_input())
        active_.erase(key);
    }
    run_later();
  }

  void on_error(const error& err) override {
    close(err);
  }

  void on_complete() override {
    close({});
  }

  // -- callbacks from group_by_sink -------------------------------------------

  void activate(const Key& key) {
    if (active_.insert(key).second && !in_flight_)
      run_later();
  }

  void on_disposed(const Key& key) {
    active_.erase(key);
    if (++canceled_ == groups_.size())
      run_later();
  }

  // -- reference counting -----------------------------------------------------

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
  void do_dispose(bool from_external) override {
    stop(from_external ? make_error(sec::disposed) : error{});
  }

  void stop(const error& reason) {
    if (!out_)
      return;
    auto out = std::move(out_);
    upstream_.cancel();
    pending_.clear();
    close_groups(reason, reason.valid());
    if (reason.valid())
      out.on_error(reason);
    else
      out.release_later();
  }

  void close_groups(const error& reason, bool discard = false) {
    auto groups = std::move(groups_);
    active_.clear();
    for (auto& [key, sink] : groups) {
      sink->state().listener = nullptr;
      if (discard)
        sink->state().buf.clear();
      if (reason.valid())
        sink->abort(reason);
      else
        sink->close();
    }
  }

  void run_later() {
    if (scheduled_ || !out_)
      return;
    scheduled_ = true;
    parent_->delay_fn([self = intrusive_ptr{this, add_ref}] {
      self->scheduled_ = false;
      self->do_run();
    });
  }

  void do_run() {
    if (!out_)
      return;
    while (group_demand_ > 0) {
      --group_demand_;
      auto value = std::move(pending_.front());
      pending_.pop_front();
      auto out = out_;
      out.on_next(value);
      if (!out_)
        return;
    }
    if (src_error_) {
      close_groups(*src_error_);
      if (out_ && pending_.empty()) {
        if (src_error_->valid())
          out_.on_error(*src_error_);
        else
          out_.on_complete();
      }
    } else if (canceled_ == groups_.size()) {
      auto out = std::move(out_);
      upstream_.cancel();
      out.on_complete();
    } else if (upstream_ && !in_flight_ && !active_.empty()) {
      // The next item may belong to any group.
      in_flight_ = true;
      upstream_.request(1);
    }
  }

  void close(error err) {
    if (!out_ || src_error_)
      return;
    src_error_ = std::move(err);
    upstream_.release_later();
    run_later();
  }

  // -- member variables -------------------------------------------------------

  mutable detail::atomic_ref_count ref_count_;
  coordinator* parent_;
  observer<output_type> out_;
  KeySelector key_selector_;
  size_t max_buffered_per_group_;
  std::unordered_map<Key, intrusive_ptr<sink_type>> groups_;
  std::deque<output_type> pending_;
  size_t group_demand_ = 0;
  size_t canceled_ = 0;

  /// Keys whose sinks need more items than they have buffered.
  std::unordered_set<Key> active_;
  subscription upstream_;
  std::optional<error> src_error_;
  bool in_flight_ = false;
  bool scheduled_ = false;
};

/// Splits a source into single-subscriber observables by key.
template <class T, class Key, class KeySelector>
class group_by : public cold<cow_tuple<Key, observable<T>>> {
public:
  // -- member types -----------------------------------------------------------

  using output_type = cow_tuple<Key, observable<T>>;

  using super = cold<output_type>;

  using sub_type = group_by_sub<T, Key, KeySelector>;

  // -- constructors, destructors, and assignment operators --------------------

  group_by(coordinator* parent, observable<T> source, KeySelector key_selector,
           std::vector<Key> keys, size_t max_buffered_per_group)
    : super(parent),
      source_(std::move(source)),
      key_selector_(std::move(key_selector)),
      keys_(std::move(keys)),
      max_buffered_per_group_(max_buffered_per_group) {
    // nop
  }

  // -- implementation of observable -------------------------------------------

  disposable subscribe(observer<output_type> out) override {
    auto ptr = super::parent_->add_child(std::in_place_type<sub_type>, out,
                                         key_selector_, keys_,
                                         max_buffered_per_group_);
    out.on_subscribe(subscription{ptr});
    if (!ptr->disposed())
      source_.subscribe(ptr->as_observer());
    return ptr->as_disposable();
  }

private:
  // -- member variables -------------------------------------------------------

  observable<T> source_;
  KeySelector key_selector_;
  std::vector<Key> keys_;
  size_t max_buffered_per_group_;
};

} // namespace caf::flow::op
