// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/test/fixture/flow.hpp"
#include "caf/test/scenario.hpp"
#include "caf/test/test.hpp"

#include "caf/defaults.hpp"
#include "caf/error.hpp"
#include "caf/flow/multicaster.hpp"
#include "caf/flow/observable.hpp"
#include "caf/flow/op/ucast.hpp"
#include "caf/flow/single.hpp"
#include "caf/sec.hpp"

#include <vector>

using namespace caf;

WITH_FIXTURE(test::fixture::flow) {

SCENARIO("switch_map forwards values from the latest observable") {
  GIVEN("a generation") {
    WHEN("mapping one more item than fits in an outer batch") {
      THEN("each emitted value matches the most recently mapped input") {
        constexpr auto n = defaults::flow::buffer_size;
        auto latest = size_t{0};
        auto xs = range(size_t{1}, n + 1).switch_map([&](size_t x) {
          latest = x;
          return just(x);
        });
        auto outputs = std::vector<size_t>{};
        xs.for_each([&](size_t x) {
          check_eq(x, latest);
          outputs.push_back(x);
        });
        run_flows();
        check_eq(outputs, std::vector{n, n + 1});
      }
    }
    WHEN("mapping its output to ranges via switch_map") {
      THEN("each input is mapped once and only the last range is emitted") {
        auto inputs = std::vector<int>{1, 2, 3};
        auto calls = std::vector<int>{};
        auto xs = make_observable().from_container(inputs).switch_map(
          [this, &calls](int x) {
            calls.emplace_back(x);
            return range(x * 10, 3).as_observable().take(2);
          });
        check(calls.empty());
        auto outputs = collect(xs);
        check_eq(calls, inputs);
        check_eq(outputs, std::vector{30, 31});
      }
    }
  }
  GIVEN("a transformation") {
    WHEN("the mapper returns an invalid blueprint") {
      THEN("the observer receives an invalid observable error") {
        auto outputs = std::vector<int>{};
        auto err = error{};
        make_observable()
          .just(1)
          .as_observable()
          .take(1)
          .switch_map([](int) { return caf::flow::observable<int>{}.take(1); })
          .for_each([&outputs](int x) { outputs.emplace_back(x); },
                    [&err](const error& what) { err = what; });
        run_flows();
        check(outputs.empty());
        check_eq(err, sec::invalid_observable);
      }
    }
  }
  GIVEN("an observable that the mapper closes while mapping the final item") {
    using input_t = caf::flow::op::ucast<int>;
    auto inputs = coordinator()->add_child(std::in_place_type<input_t>);
    auto snk = make_auto_observer<int>();
    caf::flow::observable<int>{inputs}
      .switch_map([this, &inputs](int x) {
        if (x == 2)
          inputs->close();
        return just(x);
      })
      .subscribe(snk->as_observer());
    WHEN("the final item is the only input") {
      inputs->push(2);
      run_flows();
      THEN("the observer receives the mapped value before completion") {
        check_eq(snk->buf, std::vector{2});
        check(snk->completed());
      }
    }
    WHEN("the previous source still has a pending emission") {
      inputs->push(1);
      inputs->push(2);
      run_flows();
      THEN("the observer receives only the final mapped value") {
        check_eq(snk->buf, std::vector{2});
        check(snk->completed());
      }
    }
  }
  GIVEN("an observable") {
    WHEN("mapping each running sum to a single via switch_map") {
      THEN("each subscription receives only its own final sum") {
        auto inputs = std::vector<int>{1, 2, 3};
        auto xs
          = make_observable().from_container(inputs).as_observable().switch_map(
            [this, sum = 0](int x) mutable {
              sum += x;
              return caf::flow::single<int>{build(just(sum)).pimpl()};
            });
        auto first = collect(xs);
        auto second = collect(xs);
        check_eq(first, std::vector{6});
        check_eq(second, std::vector{6});
      }
    }
    WHEN("the mapper triggers another input before returning") {
      THEN("the observer receives only the newer result") {
        auto inputs = caf::flow::multicaster<int>{coordinator()};
        auto outputs = std::vector<int>{};
        inputs.as_observable()
          .switch_map([this, &inputs](int x) {
            if (x == 1)
              inputs.push(2);
            return just(x);
          })
          .for_each([&outputs](int x) { outputs.emplace_back(x); });
        inputs.push(1);
        inputs.close();
        run_flows();
        check_eq(outputs, std::vector{2});
      }
    }
  }
}

} // WITH_FIXTURE(test::fixture::flow)
