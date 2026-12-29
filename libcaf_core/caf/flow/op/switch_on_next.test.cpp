// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/flow/op/switch_on_next.hpp"

#include "caf/test/fixture/flow.hpp"
#include "caf/test/scenario.hpp"
#include "caf/test/test.hpp"

#include "caf/defaults.hpp"
#include "caf/error.hpp"
#include "caf/error_code.hpp"
#include "caf/flow/multicaster.hpp"
#include "caf/flow/observable.hpp"
#include "caf/flow/observer.hpp"
#include "caf/flow/op/cold.hpp"
#include "caf/flow/op/mcast.hpp"
#include "caf/flow/single.hpp"
#include "caf/flow/subscription.hpp"
#include "caf/sec.hpp"

#include <memory>
#include <tuple>
#include <utility>
#include <vector>

using namespace caf;

using flow::multicaster;
using flow::observable;

namespace {

class delayed_input : public flow::op::cold<int> {
public:
  using cold::cold;

  disposable subscribe(flow::observer<int> out) override {
    pending = std::move(out);
    return {};
  }

  flow::observer<int> pending;
};

struct synchronous_inputs : flow::op::mcast<observable<int>> {
  using mcast::mcast;

  void on_demand_changed(state_type* state) override {
    while (state->demand > 0 && pos < items.size())
      std::ignore = push(items[pos++]);
    if (pos == items.size())
      close();
  }

  std::vector<observable<int>> items;
  size_t pos = 0;
};

struct synchronous_sub : test::fixture::flow::counting_sub {
  using counting_sub::counting_sub;

  void request(size_t n) override {
    if (requesting) {
      recursive = true;
      return;
    }
    requesting = true;
    counting_sub::request(n);
    out.on_next(++value);
    requesting = false;
  }

  flow::observer<int> out;
  int value = 0;
  bool requesting = false;
  bool recursive = false;
};

} // namespace

WITH_FIXTURE(test::fixture::flow) {

TEST("switch_on_next operators with empty inputs emit no values") {
  SECTION("blueprint") {
    auto snk = make_passive_observer<int>();
    auto inputs = make_observable().empty<observable<int>>();
    std::move(inputs).switch_on_next().subscribe(snk->as_observer());
    run_flows();
    check(snk->buf.empty());
    check(snk->completed());
  }
  SECTION("observable") {
    auto inputs = std::vector{build(just(1)),
                              build(make_observable().empty<int>())};
    auto xs = make_observable().from_container(inputs).as_observable();
    check_eq(collect(xs.switch_on_next()), std::vector<int>{});
  }
}

TEST("switch_on_next operators with error inputs forward the error") {
  SECTION("blueprint") {
    check_eq(collect(just(obs_error()).switch_on_next()),
             error_code{sec::runtime_error});
  }
  SECTION("observable") {
    auto src = make_observable().empty<observable<int>>().publish();
    auto connection = src.connect();
    run_flows();
    check_eq(collect(src.as_observable().switch_on_next()),
             error_code{sec::disposed});
  }
}

TEST("switch_on_next operators forward values from the latest input") {
  SECTION("blueprint") {
    using single = caf::flow::single<int>;
    auto first = single{build(just(1)).pimpl()};
    auto second = single{build(just(2)).pimpl()};
    auto xs = make_observable()
                .from_container(std::vector{first, second})
                .as_observable()
                .take(2)
                .switch_on_next();
    check_eq(collect(xs), std::vector{2});
  }
  SECTION("observable") {
    auto inputs = std::vector{build(range(1, 2)), build(range(3, 2))};
    auto xs = make_observable().from_container(inputs).as_observable();
    check_eq(collect(xs.switch_on_next()), std::vector{3, 4});
  }
}

SCENARIO("the switch_on_next operator requests one item at a time") {
  GIVEN("an observer that has received two of four requested items") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto first = multicaster<int>{coordinator()};
    auto snk = make_passive_observer<int>();
    inputs.as_observable().switch_on_next().subscribe(snk->as_observer());
    inputs.push(first.as_observable());
    snk->request(2);
    snk->request(2);
    require_eq(first.demand(), 1u);
    first.push({1, 2});
    require_eq(first.demand(), 1u);
    WHEN("the same input is selected again") {
      inputs.push(first.as_observable());
      run_flows();
      THEN("only one subscription receives the remaining requests") {
        check_eq(first.impl().observer_count(), 1u);
        check_eq(first.demand(), 1u);
        first.push({3, 4});
        check_eq(first.demand(), 0u);
        check_eq(snk->buf, std::vector{1, 2, 3, 4});
      }
    }
    WHEN("a new observer subscribes to the old input after a switch") {
      inputs.push(build(range(10, 2)));
      inputs.close();
      run_flows();
      require(!first.has_observers());
      auto other = make_passive_observer<int>();
      first.subscribe(other->as_observer());
      first.push(3);
      THEN("only the new input receives the outstanding demand") {
        check_eq(snk->buf, std::vector{1, 2, 10, 11});
        check(other->buf.empty());
        other->request(1);
        run_flows();
        check_eq(other->buf, std::vector{3});
      }
    }
    WHEN("two replaced inputs send late callbacks") {
      auto second = multicaster<int>{coordinator()};
      auto last = multicaster<int>{coordinator()};
      auto old_first = first.impl().observers().front()->out;
      inputs.push(second.as_observable());
      require_eq(second.demand(), 1u);
      auto old_second = second.impl().observers().front()->out;
      inputs.push(last.as_observable());
      inputs.close();
      run_flows();
      check(!first.has_observers());
      check(!second.has_observers());
      old_first.on_next(3);
      old_first.on_complete();
      old_second.on_error(sec::runtime_error);
      THEN("only the latest input can emit items and complete the stream") {
        require(snk->subscribed());
        check_eq(last.demand(), 1u);
        last.push(10);
        check_eq(last.demand(), 1u);
        last.push({20, 30});
        check_eq(last.demand(), 0u);
        check_eq(snk->buf, std::vector{1, 2, 10, 20});
        snk->request(1);
        last.close();
        run_flows();
        check_eq(snk->buf, std::vector{1, 2, 10, 20, 30});
        check_eq(snk->completions, 1u);
        check_eq(snk->errors, 0u);
      }
    }
    WHEN("the first input completes and the observer requests another item") {
      first.close();
      require(snk->subscribed());
      snk->request(1);
      inputs.push(build(range(3, 3)));
      inputs.close();
      run_flows();
      THEN("the next input satisfies the outstanding and new requests") {
        check_eq(snk->buf, std::vector{1, 2, 3, 4, 5});
        check(snk->completed());
      }
    }
  }
  GIVEN("an input with a buffered item and no remaining demand") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto first = multicaster<int>{coordinator()};
    auto second = multicaster<int>{coordinator()};
    auto snk = make_passive_observer<int>();
    inputs.as_observable().switch_on_next().subscribe(snk->as_observer());
    inputs.push(first.as_observable());
    snk->request(0);
    check_eq(first.demand(), 0u);
    snk->request(1);
    first.push({1, 2});
    require_eq(first.buffered(), 1u);
    WHEN("the outer observable selects a new input") {
      inputs.push(second.as_observable());
      run_flows();
      THEN("the switch drops the buffered item and waits for demand") {
        check(!first.has_observers());
        check(second.has_observers());
        check_eq(second.demand(), 0u);
        check_eq(snk->buf, std::vector{1});
      }
    }
    AND_WHEN("the new input emits one requested item and completes") {
      snk->request(1);
      second.push(3);
      second.close();
      THEN("the observer receives the item and waits for the outer stream") {
        check_eq(snk->buf, std::vector{1, 3});
        check(snk->subscribed());
        inputs.close();
        check(snk->completed());
      }
    }
  }
}

SCENARIO("the switch_on_next operator stops on error or cancellation") {
  GIVEN("an observable with an active input") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto inner = multicaster<int>{coordinator()};
    auto snk = make_passive_observer<int>();
    auto xs = inputs.as_observable().switch_on_next();
    auto d = xs.subscribe(snk->as_observer());
    inputs.push(inner.as_observable());
    WHEN("the input fails") {
      auto err = make_error(sec::runtime_error, "input failed");
      inner.abort(err);
      run_flows();
      THEN("the switch forwards the error and cancels the outer observable") {
        check_eq(snk->err, err);
        check(!inputs.has_observers());
      }
    }
    WHEN("the outer observable fails while the input has a buffered item") {
      inner.push(1);
      require_eq(inner.buffered(), 1u);
      inputs.abort(sec::runtime_error);
      run_flows();
      THEN("the operator drops the item and forwards the error immediately") {
        check(snk->buf.empty());
        check_eq(snk->err, sec::runtime_error);
        check(!inner.has_observers());
      }
    }
    WHEN("the subscription is disposed externally") {
      d.dispose();
      run_flows();
      THEN("both sources stop and the observer receives a disposed error") {
        check(!inputs.has_observers());
        check(!inner.has_observers());
        check_eq(snk->err, sec::disposed);
      }
    }
  }
  GIVEN("an observer that cancels in on_subscribe") {
    auto subscribed = false;
    auto inputs = make_observable().defer([&] {
      subscribed = true;
      return just(just(1));
    });
    auto snk = make_canceling_observer<int>();
    WHEN("the observer subscribes to the switch") {
      auto d = inputs.switch_on_next().subscribe(snk->as_observer());
      run_flows();
      THEN("the switch never subscribes to the outer observable") {
        check(d.disposed());
        check(!subscribed);
        check_eq(snk->on_complete_calls, 0);
        check_eq(snk->on_error_calls, 0);
      }
    }
  }
  GIVEN("an observer that cancels on the first item") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto inner = multicaster<int>{coordinator()};
    auto snk = make_canceling_observer<int>(true);
    auto xs = inputs.as_observable().switch_on_next();
    auto d = xs.subscribe(snk->as_observer());
    inputs.push(inner.as_observable());
    WHEN("the inner observable emits two items") {
      inner.push({1, 2});
      run_flows();
      THEN("both sources stop without a terminal event") {
        check(d.disposed());
        check(!inputs.has_observers());
        check(!inner.has_observers());
        check_eq(snk->buf, std::vector{1});
        check_eq(snk->on_complete_calls, 0);
        check_eq(snk->on_error_calls, 0);
      }
    }
  }
}

SCENARIO("the switch_on_next operator requests inputs in batches") {
  GIVEN("an outer observable that emits synchronously on request") {
    auto inputs
      = coordinator()->add_child(std::in_place_type<synchronous_inputs>);
    inputs->items.assign(defaults::flow::buffer_size,
                         make_observable().never<int>());
    inputs->items.back() = build(just(1));
    inputs->items.emplace_back(build(just(2)));
    WHEN("the next batch immediately replaces the last input") {
      THEN("the last input of the first batch gets a turn to emit") {
        auto xs = observable<observable<int>>{inputs}.switch_on_next();
        check_eq(collect(xs), std::vector{1, 2});
      }
    }
  }
  GIVEN("an infinite outer observable") {
    WHEN("the observer takes one item") {
      THEN("the current input gets a turn to emit") {
        auto xs = make_observable().repeat(build(just(42))).switch_on_next();
        check_eq(collect(xs.take(1)), std::vector{42});
      }
    }
  }
  GIVEN("an outer observable of singles that has exhausted its demand") {
    using single = caf::flow::single<int>;
    auto inputs = multicaster<single>{coordinator()};
    auto snk = make_passive_observer<int>();
    inputs.as_observable().switch_on_next().subscribe(snk->as_observer());
    snk->request(2);
    constexpr auto n = defaults::flow::buffer_size;
    auto batch = std::vector(n, single{build(just(1)).pimpl()});
    require_eq(inputs.demand(), n);
    inputs.push(batch.begin(), batch.end());
    require_eq(inputs.demand(), 0u);
    WHEN("the coordinator runs the next turn") {
      run_flows();
      THEN("the switch requests another batch and forwards the next input") {
        check_eq(inputs.demand(), n);
        inputs.push(single{build(just(2)).pimpl()});
        inputs.close();
        run_flows();
        check_eq(snk->buf, std::vector{1, 2});
        check(snk->completed());
      }
    }
    WHEN("the observer cancels before the next turn") {
      snk->unsubscribe();
      run_flows();
      THEN("the switch stays disconnected") {
        check(!inputs.has_observers());
        check(snk->idle());
      }
    }
  }
}

SCENARIO("the switch_on_next operator yields between batches of inner items") {
  GIVEN("an inner generator with continuously replenished demand") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto snk = make_auto_observer<int>();
    auto xs = inputs.as_observable().switch_on_next();
    auto sub = xs.subscribe(snk->as_observer());
    constexpr auto n = defaults::flow::buffer_size;
    // Bound the generator so a missing yield fails instead of hanging the test.
    inputs.push(build(make_observable().repeat(1).take(n + 1)));
    WHEN("a replacement is queued behind the generator") {
      coordinator()->delay_fn([&] {
        inputs.push(build(just(2)));
        inputs.close();
      });
      run_flows();
      THEN("the replacement supplies the next item after the first batch") {
        auto expected = std::vector(n, 1);
        expected.push_back(2);
        check_eq(snk->buf, expected);
        check(snk->completed());
      }
    }
    WHEN("disposal is queued behind the generator") {
      sub.dispose();
      run_flows();
      THEN("the generator stops after the first batch") {
        check_eq(snk->buf.size(), n);
        check_eq(snk->err, sec::disposed);
      }
    }
    WHEN("the outer observable completes without a replacement") {
      inputs.close();
      run_flows();
      THEN("the generator resumes and delivers its remaining item") {
        check_eq(snk->buf.size(), n + 1);
        check(snk->completed());
      }
    }
  }
}

SCENARIO("the switch_on_next operator handles delayed subscriptions") {
  GIVEN("an input that has not yet called on_subscribe") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto inner = coordinator()->add_child(std::in_place_type<delayed_input>);
    auto snk = make_passive_observer<int>();
    inputs.as_observable().switch_on_next().subscribe(snk->as_observer());
    snk->request(3);
    inputs.push(observable<int>{inner});
    require(inner->pending.valid());
    WHEN("the subscription answers each request synchronously") {
      auto sub = coordinator()->add_child(std::in_place_type<synchronous_sub>);
      sub->out = std::move(inner->pending);
      sub->out.on_subscribe(caf::flow::subscription{sub});
      THEN("the switch requests all three items without recursion") {
        check(!sub->recursive);
        check_eq(sub->demand, 3u);
        check_eq(snk->buf, std::vector{1, 2, 3});
        inputs.close();
        sub->out.on_complete();
        check(snk->completed());
      }
    }
    WHEN("the observer cancels before the subscription arrives") {
      snk->unsubscribe();
      auto late = make_counting_sub();
      inner->pending.on_subscribe(caf::flow::subscription{late});
      run_flows();
      THEN("the switch cancels the subscription without a terminal event") {
        check(late->disposed());
        check_eq(late->demand, 0u);
        check(!inputs.has_observers());
        check_eq(snk->errors, 0u);
        check_eq(snk->completions, 0u);
      }
    }
    WHEN("the outer observable fails before the subscription arrives") {
      inputs.abort(sec::runtime_error);
      auto late = make_counting_sub();
      inner->pending.on_subscribe(caf::flow::subscription{late});
      inner->pending.on_complete();
      run_flows();
      THEN("the switch cancels the subscription and reports only the error") {
        check(late->disposed());
        check_eq(late->demand, 0u);
        check_eq(snk->err, sec::runtime_error);
        check_eq(snk->errors, 1u);
        check_eq(snk->completions, 0u);
      }
    }
    WHEN("a new input replaces it and the outer observable completes") {
      auto next = coordinator()->add_child(std::in_place_type<delayed_input>);
      inputs.push(observable<int>{next});
      inputs.close();
      require(snk->subscribed());
      snk->request(1);
      auto stale = make_counting_sub();
      auto active = make_counting_sub();
      inner->pending.on_subscribe(caf::flow::subscription{stale});
      require(next->pending.valid());
      next->pending.on_subscribe(caf::flow::subscription{active});
      THEN("the switch waits for the latest input and cancels the old one") {
        check(stale->disposed());
        check_eq(stale->demand, 0u);
        check_eq(active->demand, 1u);
        next->pending.on_next(42);
        check_eq(active->demand, 2u);
        next->pending.on_complete();
        check_eq(snk->buf, std::vector{42});
        check(snk->completed());
      }
    }
  }
}

SCENARIO("the switch_on_next operator serializes observer callbacks") {
  GIVEN("an observable with an active input") {
    auto inputs = multicaster<observable<int>>{coordinator()};
    auto first = multicaster<int>{coordinator()};
    auto xs = inputs.as_observable().switch_on_next();
    WHEN("the observer switches to a new input during on_next") {
      auto second = multicaster<int>{coordinator()};
      auto outputs = std::vector<int>{};
      xs.for_each([&](int item) {
        outputs.push_back(item);
        if (item == 1) {
          inputs.push(second.as_observable());
          second.push(2);
          check_eq(outputs, std::vector{1});
        }
      });
      inputs.push(first.as_observable());
      first.push(1);
      run_flows();
      THEN("the new input delivers its item after the callback returns") {
        check_eq(outputs, std::vector{1, 2});
      }
    }
    WHEN("take(1) cancels after the observer selects a new input") {
      auto second = multicaster<int>{coordinator()};
      auto snk = make_auto_observer<int>();
      xs.take(1)
        .do_on_next([&](int) {
          inputs.push(second.as_observable());
          second.push(2);
        })
        .subscribe(snk->as_observer());
      inputs.push(first.as_observable());
      first.push(1);
      run_flows();
      THEN("the observer receives only the first item and completion") {
        check_eq(snk->buf, std::vector{1});
        check(snk->completed());
        check(!second.has_observers());
      }
    }
    WHEN("the outer observable fails during on_next") {
      auto snk = make_auto_observer<int>();
      auto err = make_error(sec::runtime_error, "outer stream failed");
      xs.do_on_next([&](int) { inputs.abort(err); })
        .subscribe(snk->as_observer());
      inputs.push(first.as_observable());
      first.push(1);
      run_flows();
      THEN("the switch cancels the input and reports the error last") {
        check_eq(snk->buf, std::vector{1});
        check_eq(snk->err, err);
        check_eq(snk->errors, 1u);
        check_eq(snk->completions, 0u);
        check(!first.has_observers());
      }
    }
    WHEN("the observer selects a failing input during on_next") {
      auto returned = false;
      auto err = error{};
      xs.for_each(
        [&](int) {
          inputs.push(obs_error());
          returned = true;
        },
        [&](const error& what) {
          check(returned);
          err = what;
        });
      inputs.push(first.as_observable());
      first.push(1);
      run_flows();
      THEN("the switch reports the error after the callback returns") {
        check_eq(err, sec::runtime_error);
        check(!inputs.has_observers());
        check(!first.has_observers());
      }
    }
  }
  GIVEN("an input that emits again during on_next") {
    using item = std::shared_ptr<int>;
    auto inputs = multicaster<observable<item>>{coordinator()};
    auto first = multicaster<item>{coordinator()};
    auto outputs = std::vector<int>{};
    auto xs = inputs.as_observable().switch_on_next();
    WHEN("the observer switches while handling the buffered item") {
      xs.for_each([&](const item& x) {
        outputs.push_back(*x);
        if (*x == 1) {
          check_eq(first.demand(), 0u);
          first.push(std::make_shared<int>(2));
          check_eq(first.buffered(), 1u);
        } else {
          auto probe = std::weak_ptr{x};
          inputs.push(build(make_observable().empty<item>()));
          check_eq(first.buffered(), 0u);
          check(!probe.expired());
        }
      });
      inputs.push(first.as_observable());
      first.push(std::make_shared<int>(1));
      run_flows();
      inputs.close();
      THEN("the item stays alive even though the old buffer is cleared") {
        check_eq(outputs, std::vector{1, 2});
        check(!first.has_observers());
      }
    }
  }
}

} // WITH_FIXTURE(test::fixture::flow)
