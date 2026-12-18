// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/flow/op/group_by.hpp"

#include "caf/test/fixture/flow.hpp"
#include "caf/test/scenario.hpp"

#include "caf/cow_tuple.hpp"
#include "caf/disposable.hpp"
#include "caf/error.hpp"
#include "caf/error_code.hpp"
#include "caf/flow/multicaster.hpp"
#include "caf/flow/observable.hpp"
#include "caf/flow/observable_builder.hpp"
#include "caf/flow/op/ucast.hpp"
#include "caf/sec.hpp"

#include <cstddef>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

using namespace caf;

namespace {

using int_source = flow::multicaster<int>;
using group_type = cow_tuple<int, flow::observable<int>>;

constexpr auto modulo(int n) {
  return [n](int x) { return x % n; };
}

constexpr auto parity = modulo(2);

// The passive observer cancels on completion or error. Check disposal first,
// since checking after run_flows() would miss a late disposal.
template <class T>
class terminal_observer : public test::fixture::flow::passive_observer<T> {
public:
  using super = test::fixture::flow::passive_observer<T>;
  using super::super;

  void on_complete() override {
    disposed_on_terminal = handle.valid() && handle.disposed();
    super::on_complete();
  }

  void on_error(const error& what) override {
    disposed_on_terminal = handle.valid() && handle.disposed();
    super::on_error(what);
  }

  disposable handle;
  bool disposed_on_terminal = false;
};

} // namespace

WITH_FIXTURE(test::fixture::flow) {

SCENARIO("group_by publishes the declared groups before requesting items") {
  GIVEN("a range from 1 to 5 grouped by parity") {
    auto even = make_auto_observer<int>();
    auto odd = make_auto_observer<int>();
    auto keys = std::vector<int>{};
    WHEN("an observer subscribes to each group as it appears") {
      range(1, 5).group_by(parity, {0, 1}).for_each([&](const group_type& x) {
        auto [key, child] = x.data();
        keys.push_back(key);
        child.subscribe((key == 0 ? even : odd)->as_observer());
      });
      run_flows();
      THEN("groups follow declaration order and items keep source order") {
        check_eq(keys, std::vector{0, 1});
        check_eq(even->buf, std::vector{2, 4});
        check_eq(odd->buf, std::vector{1, 3, 5});
        check(even->completed());
        check(odd->completed());
      }
    }
  }
  GIVEN("a subscriber that requests only the first group") {
    auto source = int_source{coordinator()};
    auto out = make_passive_observer<group_type>();
    auto keys = std::vector{1, 0};
    source.as_observable().group_by(parity, keys).subscribe(out->as_observer());
    run_flows();
    check(out->buf.empty());
    check_eq(source.demand(), 0u);
    out->request(1);
    run_flows();
    require_eq(out->buf.size(), 1u);
    check_eq(caf::get<0>(out->buf.front()), 1);
    check_eq(source.demand(), 0u);
    WHEN("the source completes before the last group is requested") {
      source.close();
      run_flows();
      require(out->request(1));
      run_flows();
      THEN("the subscriber can still request the remaining empty group") {
        require_eq(out->buf.size(), 2u);
        auto [key, child] = out->buf.back().data();
        check_eq(key, 0);
        check_eq(collect(child), std::vector<int>{});
        check(out->completed());
      }
    }
  }
  GIVEN("the odd group is declared before the even group") {
    auto source = int_source{coordinator()};
    auto groups = source.as_observable().group_by(parity, {1, 0});
    WHEN("the subscriber cancels as soon as it receives the odd group") {
      auto out = make_canceling_observer<group_type>(true);
      groups.subscribe(out->as_observer());
      run_flows();
      THEN("the odd group closes and the even group is never published") {
        require_eq(out->buf.size(), 1u);
        auto [key, odd] = out->buf.front().data();
        check_eq(key, 1);
        check_eq(collect(odd), std::vector<int>{});
      }
      AND_THEN("the source stops without notifying the canceled subscriber") {
        check(!source.has_observers());
        check_eq(out->on_complete_calls, 0);
        check_eq(out->on_error_calls, 0);
      }
    }
    WHEN("the subscriber cancels after both groups have subscribers") {
      auto out = make_auto_observer<group_type>();
      groups.subscribe(out->as_observer());
      run_flows();
      require_eq(out->buf.size(), 2u);
      auto odd_group = caf::get<1>(out->buf.front());
      auto even_group = caf::get<1>(out->buf.back());
      auto odd = make_auto_observer<int>();
      auto even = make_auto_observer<int>();
      odd_group.subscribe(odd->as_observer());
      even_group.subscribe(even->as_observer());
      run_flows();
      require_eq(source.demand(), 1u);
      out->unsubscribe();
      run_flows();
      THEN("both groups complete and the source stops") {
        check(odd->completed());
        check(even->completed());
        check(!source.has_observers());
      }
    }
  }
}

SCENARIO("group_by pulls one item at a time to satisfy group demand") {
  auto source = int_source{coordinator()};
  auto out = make_auto_observer<group_type>();
  auto groups = source.as_observable().group_by(parity, {1, 0}, 2);
  auto sub = groups.subscribe(out->as_observer());
  run_flows();
  require_eq(out->buf.size(), 2u);
  auto odd_group = caf::get<1>(out->buf.front());
  auto even_group = caf::get<1>(out->buf.back());
  auto odd = make_passive_observer<int>();
  auto even = make_passive_observer<int>();
  odd_group.subscribe(odd->as_observer());
  odd->request(1);
  run_flows();
  auto emit = [&](std::initializer_list<int> items) {
    for (auto item : items) {
      // Without demand the multicaster would buffer the item itself.
      require_eq(source.demand(), 1u);
      source.push(item);
      run_flows();
    }
  };
  GIVEN("a subscriber waiting for one odd number") {
    WHEN("a subscriber joins the even group after the first even item") {
      emit({2});
      even_group.subscribe(even->as_observer());
      emit({4, 6, 3});
      THEN("only later even items are buffered") {
        check_eq(odd->buf, std::vector{3});
        check(even->buf.empty());
        check_eq(source.demand(), 0u);
      }
      AND_THEN("the even group drains its buffer before pulling more") {
        even->request(1);
        run_flows();
        check_eq(even->buf, std::vector{4});
        check_eq(source.demand(), 0u);
        even->request(2);
        run_flows();
        check_eq(even->buf, std::vector{4, 6});
        emit({8});
        check_eq(even->buf, std::vector{4, 6, 8});
        check_eq(source.demand(), 0u);
      }
    }
    WHEN("the odd subscriber cancels with a request in flight") {
      odd->request(std::numeric_limits<size_t>::max() - 1);
      emit({3});
      require_eq(odd->buf, std::vector{3});
      odd->unsubscribe();
      emit({5});
      THEN("the odd group stays closed") {
        check_eq(source.demand(), 0u);
        check_eq(out->buf.size(), 2u);
        check_eq(collect(odd_group), std::vector<int>{});
      }
      AND_THEN("the even subscriber can still request items") {
        even_group.subscribe(even->as_observer());
        even->request(1);
        run_flows();
        emit({7, 8});
        check_eq(even->buf, std::vector{8});
      }
      AND_THEN("canceling the last group stops the source") {
        even->unsubscribe();
        run_flows();
        check(!source.has_observers());
        check(out->completed());
      }
    }
  }
  GIVEN("one request for an odd number and two for even numbers") {
    auto even_sub = even_group.subscribe(even->as_observer());
    even->request(1);
    even->request(1);
    WHEN("a second observer subscribes to the odd group") {
      auto extra = make_auto_observer<int>();
      odd_group.subscribe(extra->as_observer());
      run_flows();
      THEN("the second subscription fails without affecting demand") {
        check_eq(extra->err, sec::too_many_observers);
        emit({4, 3, 6});
        check_eq(odd->buf, std::vector{3});
        check_eq(even->buf, std::vector{4, 6});
        check(extra->buf.empty());
        check_eq(source.demand(), 0u);
      }
    }
    WHEN("the even subscription is disposed") {
      even_sub.dispose();
      run_flows();
      THEN("the source runs until the odd request is satisfied") {
        check_eq(even->err, sec::disposed);
        emit({4, 3});
        check_eq(odd->buf, std::vector{3});
        check_eq(source.demand(), 0u);
      }
    }
  }
  GIVEN("two requests to a group with one buffered item") {
    even_group.subscribe(even->as_observer());
    emit({4, 3});
    require_eq(source.demand(), 0u);
    even->request(1);
    even->request(std::numeric_limits<size_t>::max() - 1);
    require(even->buf.empty());
    WHEN("the even subscriber waits for delivery") {
      run_flows();
      THEN("the group delivers the buffered item and requests more") {
        check_eq(even->buf, std::vector{4});
        check_eq(source.demand(), 1u);
      }
    }
    WHEN("the even subscriber cancels before delivery") {
      even->unsubscribe();
      run_flows();
      THEN("no item is delivered or requested") {
        check(even->buf.empty());
        check(even->idle());
        check_eq(source.demand(), 0u);
        check(source.has_observers());
      }
    }
  }
  GIVEN("an even group with room for two items") {
    even_group.subscribe(even->as_observer());
    emit({4});
    auto check_failure = [&](sec reason) {
      check_eq(out->err, reason);
      check_eq(odd->err, reason);
      check_eq(even->err, reason);
      check(even->buf.empty());
      check(!source.has_observers());
    };
    WHEN("a third even item arrives without demand") {
      emit({6, 8});
      THEN("the flow fails and discards queued items") {
        check_failure(sec::backpressure_overflow);
      }
    }
    WHEN("the subscription to the group stream is disposed") {
      sub.dispose();
      run_flows();
      THEN("all subscribers receive the disposal error") {
        check_failure(sec::disposed);
      }
    }
  }
  source.close();
  run_flows();
}

SCENARIO("group_by handles cancellation and completion during item delivery") {
  GIVEN("a source with a single group") {
    auto source
      = coordinator()->add_child(std::in_place_type<caf::flow::op::ucast<int>>);
    auto out = make_auto_observer<group_type>();
    auto close_source = false;
    auto select = [&](int x) {
      if (close_source)
        source->close();
      return x;
    };
    auto groups = caf::flow::observable<int>{source}.group_by(select, {1});
    groups.subscribe(out->as_observer());
    run_flows();
    require_eq(out->buf.size(), 1u);
    auto child = caf::get<1>(out->buf.front());
    auto send_one_to = [&](const auto& observer) {
      child.subscribe(observer->as_observer());
      run_flows();
      require_eq(source->demand(), 1u);
      source->push(1);
      run_flows();
    };
    WHEN("the key selector completes the source") {
      auto inner = make_auto_observer<int>();
      close_source = true;
      send_one_to(inner);
      THEN("the group receives the current item before completion") {
        check_eq(inner->buf, std::vector{1});
        check(inner->completed());
        check(out->completed());
      }
    }
    WHEN("the group's subscriber cancels during delivery") {
      auto inner = make_canceling_observer<int>(true);
      send_one_to(inner);
      THEN("the group stream completes and cancels the source") {
        check_eq(inner->buf, std::vector{1});
        check_eq(inner->on_complete_calls, 0);
        check_eq(inner->on_error_calls, 0);
        check(out->completed());
        check(source->disposed());
      }
    }
  }
}

SCENARIO("group_by validates keys and capacity") {
  GIVEN("a source that records subscriptions") {
    auto subscribed = false;
    auto source = make_observable().defer([&] {
      subscribed = true;
      return just(1);
    });
    WHEN("the keys are empty or repeated, or capacity is zero") {
      THEN("the operator rejects the configuration before subscribing") {
        auto err = error_code{sec::invalid_argument};
        check_eq(collect(source.group_by(parity, {})), err);
        check_eq(collect(source.group_by(parity, {0, 0})), err);
        check_eq(collect(source.group_by(parity, {0, 1}, 0)), err);
        check(!subscribed);
      }
    }
  }
  GIVEN("only the odd key is declared") {
    auto source = int_source{coordinator()};
    auto out = make_auto_observer<group_type>();
    source.as_observable().group_by(parity, {1}).subscribe(out->as_observer());
    run_flows();
    require_eq(out->buf.size(), 1u);
    auto odd = caf::get<1>(out->buf.front());
    auto inner = make_auto_observer<int>();
    odd.subscribe(inner->as_observer());
    run_flows();
    WHEN("an even item arrives") {
      require_eq(source.demand(), 1u);
      source.push(2);
      run_flows();
      THEN("the source stops and both streams report the missing key") {
        check(!source.has_observers());
        check_eq(out->buf.size(), 1u);
        check_eq(out->err, sec::no_such_key);
        check_eq(inner->err, sec::no_such_key);
      }
    }
  }
}

SCENARIO("group_by delivers buffered items before completion or error") {
  GIVEN("one active group, one buffering group and one without a subscriber") {
    auto source = int_source{coordinator()};
    auto out = coordinator()->add_child(
      std::in_place_type<terminal_observer<group_type>>);
    auto groups = source.as_observable().group_by(modulo(3), {0, 1, 2});
    out->handle = groups.subscribe(out->as_observer());
    out->request(3);
    run_flows();
    require_eq(out->buf.size(), 3u);
    check_eq(source.demand(), 0u);
    auto group = [&](size_t key) { return caf::get<1>(out->buf[key]); };
    auto active = make_auto_observer<int>();
    auto buffered
      = coordinator()->add_child(std::in_place_type<terminal_observer<int>>);
    auto late = make_auto_observer<int>();
    group(0).subscribe(active->as_observer());
    buffered->handle = group(1).subscribe(buffered->as_observer());
    run_flows();
    for (int item : {1, 2}) {
      require_eq(source.demand(), 1u);
      source.push(item);
      run_flows();
    }
    auto subscribe_late_and_drain = [&] {
      check(out->disposed_on_terminal);
      check(buffered->buf.empty());
      check(!buffered->handle.disposed());
      group(2).subscribe(late->as_observer());
      buffered->request(1);
      run_flows();
      check(late->buf.empty());
      check_eq(buffered->buf, std::vector{1});
      check(buffered->disposed_on_terminal);
    };
    WHEN("the source completes") {
      source.close();
      run_flows();
      THEN("only the buffering group delays completion") {
        check(out->completed());
        check(active->completed());
        subscribe_late_and_drain();
        check(buffered->completed());
        check(late->completed());
      }
    }
    WHEN("the source fails") {
      source.abort(make_error(sec::runtime_error));
      run_flows();
      THEN("only the buffering group delays the error") {
        check_eq(out->err, sec::runtime_error);
        check_eq(active->err, sec::runtime_error);
        subscribe_late_and_drain();
        check_eq(buffered->err, sec::runtime_error);
        check_eq(late->err, sec::runtime_error);
      }
    }
  }
}

} // WITH_FIXTURE(test::fixture::flow)
