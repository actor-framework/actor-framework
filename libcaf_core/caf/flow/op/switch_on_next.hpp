// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#pragma once

#include "caf/defaults.hpp"
#include "caf/detail/assert.hpp"
#include "caf/detail/atomic_ref_count.hpp"
#include "caf/detail/scope_guard.hpp"
#include "caf/disposable.hpp"
#include "caf/error.hpp"
#include "caf/flow/coordinator.hpp"
#include "caf/flow/fwd.hpp"
#include "caf/flow/observable_decl.hpp"
#include "caf/flow/observer.hpp"
#include "caf/flow/op/cold.hpp"
#include "caf/flow/subscription.hpp"
#include "caf/intrusive_ptr.hpp"
#include "caf/sec.hpp"

#include <cstddef>
#include <optional>
#include <utility>

namespace caf::flow::op {

template <class T, class Input, class F>
class switch_on_next_sub : public subscription::impl_base,
                           public observer_impl<Input> {
public:
  // -- constructors, destructors, and assignment operators --------------------

  switch_on_next_sub(coordinator* parent, observer<T> out, const F& mapper)
    : parent_(parent), out_(std::move(out)), mapper_(mapper) {
    // nop
  }

  // -- implementation of subscription ----------------------------------------

  coordinator* parent() const noexcept override {
    return parent_;
  }

  bool disposed() const noexcept override {
    return !out_;
  }

  void request(size_t n) override {
    if (!out_)
      return;
    demand_ += n;
    pull_inner();
  }

  // -- implementation of observer_impl ---------------------------------------

  void on_subscribe(subscription sub) override {
    if (!out_ || outer_ || outer_done_) {
      sub.cancel();
      return;
    }
    outer_ = std::move(sub);
    request_outer_batch();
  }

  void on_next(const Input& input) override {
    if (!outer_)
      return;
    auto last_in_batch = --outer_batch_remaining_ == 0;
    auto key = ++next_key_;
    if (!replace_inner(key))
      return;
    auto mapped = mapper_(input);
    if (current_key_ != key)
      return;
    auto next = mapped.valid() ? std::move(mapped).as_observable()
                               : observable<T>{};
    using fwd_t = forwarder<T, switch_on_next_sub, size_t>;
    next.subscribe(parent_->add_child_hdl(std::in_place_type<fwd_t>,
                                          intrusive_ptr{this, add_ref}, key));
    // Let the last input queue its first emission before the outer refill.
    if (last_in_batch) {
      parent_->delay_fn([self = intrusive_ptr{this, add_ref}] {
        if (self->outer_)
          self->request_outer_batch();
      });
    }
  }

  void on_complete() override {
    if (outer_done_)
      return;
    outer_done_ = true;
    outer_.release_later();
    finish();
  }

  void on_error(const error& what) override {
    if (outer_done_)
      return;
    outer_.release_later();
    abort(what);
  }

  // -- callbacks for the forwarders ------------------------------------------

  void fwd_on_subscribe(size_t key, subscription sub) {
    if (current_key_ != key || inner_) {
      sub.cancel();
      return;
    }
    inner_ = std::move(sub);
    start_inner_batch();
  }

  void fwd_on_next(size_t key, const T& item) {
    if (current_key_ != key || !inner_request_pending_)
      return;
    CAF_ASSERT(demand_ > 0);
    inner_request_pending_ = false;
    --demand_;
    --inner_batch_remaining_;
    {
      emitting_ = true;
      auto guard
        = detail::scope_guard{[this]() noexcept { emitting_ = false; }};
      // Switching during on_next may clear the source's buffer.
      auto copy = item;
      out_.on_next(copy);
    }
    continue_inner(key);
    finish();
  }

  void fwd_on_complete(size_t key) {
    if (current_key_ != key)
      return;
    current_key_.reset();
    inner_request_pending_ = false;
    inner_.release_later();
    finish();
  }

  void fwd_on_error(size_t key, const error& what) {
    if (current_key_ != key)
      return;
    current_key_.reset();
    inner_.release_later();
    abort(what);
  }

  // -- reference counting ----------------------------------------------------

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
  void pull_inner() {
    if (emitting_ || pulling_)
      return;
    // Synchronous sources may call on_next from request.
    pulling_ = true;
    auto guard = detail::scope_guard{[this]() noexcept { pulling_ = false; }};
    while (inner_ && demand_ > 0 && inner_batch_remaining_ > 0
           && !inner_request_pending_) {
      inner_request_pending_ = true;
      inner_.request(1);
    }
  }

  void request_outer_batch() {
    outer_batch_remaining_ = defaults::flow::buffer_size;
    outer_.request(outer_batch_remaining_);
  }

  void start_inner_batch() {
    inner_batch_remaining_ = defaults::flow::buffer_size;
    pull_inner();
  }

  void continue_inner(size_t key) {
    if (inner_batch_remaining_ > 0) {
      pull_inner();
      return;
    }
    // Let queued switches and cancellations run even if demand never runs out.
    parent_->delay_fn([self = intrusive_ptr{this, add_ref}, key] {
      if (self->current_key_ == key)
        self->start_inner_batch();
    });
  }

  bool replace_inner(std::optional<size_t> next) {
    current_key_ = next;
    inner_request_pending_ = false;
    inner_.cancel();
    return current_key_ == next;
  }

  void cancel_inputs() {
    outer_done_ = true;
    auto outer = std::move(outer_);
    replace_inner(std::nullopt);
    outer.cancel();
  }

  void abort(const error& what) {
    err_ = what;
    cancel_inputs();
    finish();
  }

  void finish() {
    if (!out_ || !outer_done_ || current_key_ || emitting_)
      return;
    if (err_.valid())
      out_.on_error(err_);
    else
      out_.on_complete();
  }

  void do_dispose(bool from_external) override {
    if (!out_)
      return;
    if (from_external) {
      abort(make_error(sec::disposed));
    } else {
      out_.release_later();
      cancel_inputs();
    }
  }

  mutable detail::atomic_ref_count ref_count_;
  coordinator* parent_;
  observer<T> out_;
  F mapper_;
  subscription outer_;
  bool outer_done_ = false;
  subscription inner_;
  size_t outer_batch_remaining_ = 0;
  size_t inner_batch_remaining_ = 0;
  size_t demand_ = 0;
  size_t next_key_ = 0;
  // The current input may still be waiting for on_subscribe.
  std::optional<size_t> current_key_;
  bool inner_request_pending_ = false;
  bool emitting_ = false;
  bool pulling_ = false;
  error err_;
};

/// Forwards items from the latest inner observable.
template <class T, class Input, class F>
class switch_on_next : public cold<T> {
public:
  using super = cold<T>;

  switch_on_next(coordinator* parent, observable<Input> inputs, F mapper)
    : super(parent), inputs_(std::move(inputs)), mapper_(std::move(mapper)) {
    // nop
  }

  disposable subscribe(observer<T> out) override {
    using sub_t = switch_on_next_sub<T, Input, F>;
    auto sub = super::parent_->add_child(std::in_place_type<sub_t>, out,
                                         mapper_);
    out.on_subscribe(subscription{sub});
    if (!sub->disposed())
      inputs_.subscribe(sub->as_observer());
    return sub->as_disposable();
  }

private:
  observable<Input> inputs_;
  F mapper_;
};

} // namespace caf::flow::op
