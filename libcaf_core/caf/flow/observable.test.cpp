// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/flow/observable.hpp"

#include "caf/test/fixture/flow.hpp"
#include "caf/test/nil.hpp"
#include "caf/test/scenario.hpp"
#include "caf/test/test.hpp"

#include "caf/error_code.hpp"
#include "caf/flow/multicaster.hpp"

using caf::test::nil;
using std::vector;

using namespace caf;

WITH_FIXTURE(test::fixture::flow) {

// Note: we always double the checks for the operator-under-test by calling it
//       once on a blueprint and once on an actual observable. This ensures that
//       the blueprint and the observable both offer the same functionality.

TEST("do_finally(fn) executes the passed function before exit") {
  auto x = std::make_shared<int>(0);
  auto fn = [x]() { ++(*x); };
  SECTION("do_finally(fn) invokes fn for completed observables") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).do_finally(fn)), vector{1});
      check_eq(*x, 1);
      check_eq(collect(range(1, 2).do_finally(fn)), vector{1, 2});
      check_eq(*x, 2);
      check_eq(collect(range(1, 3).do_finally(fn)), vector{1, 2, 3});
      check_eq(*x, 3);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).do_finally(fn)), vector{1});
      check_eq(*x, 1);
      check_eq(collect(build(range(1, 2)).do_finally(fn)), vector{1, 2});
      check_eq(*x, 2);
      check_eq(collect(build(range(1, 3)).do_finally(fn)), vector{1, 2, 3});
      check_eq(*x, 3);
    }
  }
  SECTION("do_finally(fn) invokes fn on error") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().do_finally(fn)),
               error_code{sec::runtime_error});
      check_eq(*x, 1);
      check_eq(collect(range(1, 3).concat(obs_error()).do_finally(fn)),
               error_code{sec::runtime_error});
      check_eq(*x, 2);
      check_eq(
        collect(
          range(1, 3).concat(obs_error()).concat(range(1, 2)).do_finally(fn)),
        error_code{sec::runtime_error});
      check_eq(*x, 3);
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).do_finally(fn)),
               error_code{sec::runtime_error});
      check_eq(*x, 1);
      check_eq(collect(build(range(1, 3).concat(obs_error())).do_finally(fn)),
               error_code{sec::runtime_error});
      check_eq(*x, 2);
      check_eq(collect(
                 build(range(1, 3).concat(obs_error()).concat(range(1, 2)))
                   .do_finally(fn)),
               error_code{sec::runtime_error});
      check_eq(*x, 3);
    }
  }
  SECTION("do_finally(fn) runs only once despite a late completion") {
    auto src = make_counted<caf::flow::op::ucast<int>>(coordinator());
    auto xs = caf::flow::observable<int>{src};
    auto snk = make_auto_observer<int>();
    SECTION("blueprint") {
      xs.take(1).do_finally(fn).subscribe(snk->as_observer());
    }
    SECTION("observable") {
      build(xs.take(1)).do_finally(fn).subscribe(snk->as_observer());
    }
    auto in = src->state().out;
    require(in.valid());
    src->push(42);
    in.on_complete();
    run_flows();
    check_eq(snk->buf, vector{42});
    check(snk->completed());
    check_eq(*x, 1);
  }
}

TEST("element_at(n) only takes the element with index n") {
  SECTION("element_at(0) picks the first element") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).element_at(0)), vector{1});
      check_eq(collect(range(1, 2).element_at(0)), vector{1});
      check_eq(collect(range(1, 3).element_at(0)), vector{1});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).element_at(0)), vector{1});
      check_eq(collect(build(range(1, 2)).element_at(0)), vector{1});
      check_eq(collect(build(range(1, 3)).element_at(0)), vector{1});
    }
  }
  SECTION("element_at(1) picks the second element") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 2).element_at(1)), vector{2});
      check_eq(collect(range(1, 3).element_at(1)), vector{2});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 2)).element_at(1)), vector{2});
      check_eq(collect(build(range(1, 3)).element_at(1)), vector{2});
    }
  }
  SECTION("element_at(n) does not pick any element if n >= m") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).element_at(1)), nil);
      check_eq(collect(range(1, 2).element_at(2)), nil);
      check_eq(collect(range(1, 3).element_at(3)), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).element_at(1)), nil);
      check_eq(collect(build(range(1, 2)).element_at(2)), nil);
      check_eq(collect(build(range(1, 3)).element_at(3)), nil);
    }
  }
  SECTION("element_at(n) propagates errors") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().element_at(1)),
               error_code{sec::runtime_error});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).element_at(1)),
               error_code{sec::runtime_error});
    }
  }
}

TEST("reduce(init, fn) combines all items into one final value using fn") {
  std::plus<int> adder;
  SECTION("reduce(init, fn) emits final value for a range of size m") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).reduce(0, adder)), vector{1});
      check_eq(collect(range(1, 2).reduce(0, adder)), vector{3});
      check_eq(collect(range(1, 3).reduce(0, adder)), vector{6});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).reduce(0, adder)), vector{1});
      check_eq(collect(build(range(1, 2)).reduce(0, adder)), vector{3});
      check_eq(collect(build(range(1, 3)).reduce(0, adder)), vector{6});
    }
  }
  SECTION("reduce(init, fn) emits 0 for a range of size 0") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 0).reduce(0, adder)), vector{0});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 0)).reduce(0, adder)), vector{0});
    }
  }
  SECTION("reduce(init, fn) propagates errors") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).concat(obs_error()).reduce(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(range(1, 3).concat(obs_error()).reduce(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(obs_error().reduce(0, adder)),
               error_code{sec::runtime_error});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1).concat(obs_error())).reduce(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(build(range(1, 3).concat(obs_error())).reduce(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(build(obs_error()).reduce(0, adder)),
               error_code{sec::runtime_error});
    }
  }
}

TEST("scan(init, fn) creates successive reduced values using fn") {
  std::plus<int> adder;
  SECTION("scan(init, fn) emits successive value for a range of size m") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).scan(0, adder)), vector{1});
      check_eq(collect(range(1, 2).scan(0, adder)), vector{1, 3});
      check_eq(collect(range(1, 3).scan(0, adder)), vector{1, 3, 6});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).scan(0, adder)), vector{1});
      check_eq(collect(build(range(1, 2)).scan(0, adder)), vector{1, 3});
      check_eq(collect(build(range(1, 3)).scan(0, adder)), vector{1, 3, 6});
    }
  }
  SECTION("scan(init, fn) emits 0 for a range of size 0") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 0).scan(0, adder)), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 0)).scan(0, adder)), nil);
    }
  }
  SECTION("scan(init, fn) propagates errors") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).concat(obs_error()).scan(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(range(1, 3).concat(obs_error()).scan(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(obs_error().scan(0, adder)),
               error_code{sec::runtime_error});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1).concat(obs_error())).scan(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(build(range(1, 3).concat(obs_error())).scan(0, adder)),
               error_code{sec::runtime_error});
      check_eq(collect(build(obs_error()).scan(0, adder)),
               error_code{sec::runtime_error});
    }
  }
}

TEST("skip(n) skips the first n elements in a range of size m") {
  SECTION("skip(0) does nothing") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 0).skip(0)), nil);
      check_eq(collect(range(1, 1).skip(0)), vector{1});
      check_eq(collect(range(1, 2).skip(0)), vector{1, 2});
      check_eq(collect(range(1, 3).skip(0)), vector{1, 2, 3});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 0)).skip(0)), nil);
      check_eq(collect(build(range(1, 1)).skip(0)), vector{1});
      check_eq(collect(build(range(1, 2)).skip(0)), vector{1, 2});
      check_eq(collect(build(range(1, 3)).skip(0)), vector{1, 2, 3});
    }
  }
  SECTION("skip(n) truncates the first n elements if n < m") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 3).skip(1)), vector{2, 3});
      check_eq(collect(range(1, 3).skip(2)), vector{3});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 3)).skip(1)), vector{2, 3});
      check_eq(collect(build(range(1, 3)).skip(2)), vector{3});
    }
  }
  SECTION("skip(n) drops all elements if n >= m") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 3).skip(3)), nil);
      check_eq(collect(range(1, 3).skip(4)), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 3)).skip(3)), nil);
      check_eq(collect(build(range(1, 3)).skip(4)), nil);
    }
  }
  SECTION("skip(n) stops early when the next operator stops early") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 5).skip(2).take(0)), nil);
      check_eq(collect(range(1, 5).skip(2).take(1)), vector{3});
      check_eq(collect(range(1, 5).skip(2).take(2)), vector{3, 4});
      check_eq(collect(range(1, 5).skip(2).take(3)), vector{3, 4, 5});
      check_eq(collect(range(1, 5).skip(2).take(4)), vector{3, 4, 5});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 5)).skip(2).take(0)), nil);
      check_eq(collect(build(range(1, 5)).skip(2).take(1)), vector{3});
      check_eq(collect(build(range(1, 5)).skip(2).take(2)), vector{3, 4});
      check_eq(collect(build(range(1, 5)).skip(2).take(3)), vector{3, 4, 5});
      check_eq(collect(build(range(1, 5)).skip(2).take(4)), vector{3, 4, 5});
    }
  }
  SECTION("skip(n) forwards errors") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().skip(0)), error_code{sec::runtime_error});
      check_eq(collect(obs_error().skip(1)), error_code{sec::runtime_error});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).skip(0)),
               error_code{sec::runtime_error});
      check_eq(collect(build(obs_error()).skip(1)),
               error_code{sec::runtime_error});
    }
  }
}

TEST("first() returns the first element in a range of size m") {
  SECTION("first() returns the first element in a range of size >= 1") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).first()), vector{1});
      check_eq(collect(range(1, 2).first()), vector{1});
      check_eq(collect(range(1, 3).first()), vector{1});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).first()), vector{1});
      check_eq(collect(build(range(1, 2)).first()), vector{1});
      check_eq(collect(build(range(1, 3)).first()), vector{1});
    }
  }
  SECTION("first() returns an empty range if the input is empty") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 0).first()), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 0)).first()), nil);
    }
  }
}

TEST("last() returns the last element in a range of size m") {
  SECTION("last() returns the last element in a range of size >= 1") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).last()), vector{1});
      check_eq(collect(range(1, 2).last()), vector{2});
      check_eq(collect(range(1, 3).last()), vector{3});
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).last()), vector{1});
      check_eq(collect(build(range(1, 2)).last()), vector{2});
      check_eq(collect(build(range(1, 3)).last()), vector{3});
    }
  }
  SECTION("last() returns an empty range if the input is empty") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 0).last()), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 0)).last()), nil);
    }
  }
}

TEST("on_error_complete() suppresses errors") {
  SECTION("on_error_complete() does nothing if no error occurs") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).on_error_complete()), vector{1});
      check_eq(collect(range(1, 2).on_error_complete()), vector{1, 2});
      check_eq(collect(range(1, 3).on_error_complete()), vector{1, 2, 3});
      check_eq(collect(range(1, 0).on_error_complete()), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).on_error_complete()), vector{1});
      check_eq(collect(build(range(1, 2)).on_error_complete()), vector{1, 2});
      check_eq(collect(build(range(1, 3)).on_error_complete()),
               vector{1, 2, 3});
      check_eq(collect(build(range(1, 0)).on_error_complete()), nil);
    }
  }
  SECTION("on_error_complete() does not propagate errors") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).concat(obs_error()).on_error_complete()),
               vector{1});
      check_eq(collect(range(1, 2).concat(obs_error()).on_error_complete()),
               vector{1, 2});
      check_eq(collect(range(1, 3).concat(obs_error()).on_error_complete()),
               vector{1, 2, 3});
      check_eq(collect(obs_error().on_error_complete()), nil);
    }
    SECTION("observable") {
      check_eq(collect(
                 build(range(1, 1).concat(obs_error())).on_error_complete()),
               vector{1});
      check_eq(collect(
                 build(range(1, 2).concat(obs_error())).on_error_complete()),
               vector{1, 2});
      check_eq(collect(
                 build(range(1, 3).concat(obs_error())).on_error_complete()),
               vector{1, 2, 3});
      check_eq(collect(build(obs_error()).on_error_complete()), nil);
    }
  }
  SECTION("on_error_complete() completes on error") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 2)
                         .concat(obs_error())
                         .concat(range(1, 2))
                         .on_error_complete()),
               vector{1, 2});
      check_eq(collect(range(1, 3)
                         .concat(obs_error())
                         .concat(range(1, 3))
                         .on_error_complete()),
               vector{1, 2, 3});
    }
    SECTION("observable") {
      check_eq(collect(
                 build(range(1, 2).concat(obs_error()).concat(range(1, 2)))
                   .on_error_complete()),
               vector{1, 2});
      check_eq(collect(
                 build(range(1, 3).concat(obs_error()).concat(range(1, 3)))
                   .on_error_complete()),
               vector{1, 2, 3});
    }
  }
}

TEST("on_error_return_item() replaces an error with a value") {
  SECTION("on_error_return_item() waits for demand after an early error") {
    auto xs = obs_error<caf::flow::observable<int>>().merge();
    auto snk = make_passive_observer<int>();
    auto check_fallback = [this, &snk] {
      run_flows();
      require(snk->subscribed());
      check(snk->buf.empty());
      require(snk->request(1));
      run_flows();
      check(snk->completed());
      check_eq(snk->buf, vector{42});
    };
    SECTION("blueprint") {
      xs.take(1).on_error_return_item(42).subscribe(snk->as_observer());
      check_fallback();
    }
    SECTION("observable") {
      build(xs.take(1)).on_error_return_item(42).subscribe(snk->as_observer());
      check_fallback();
    }
  }
  SECTION("on_error_return_item() does nothing if no error occurs") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).on_error_return_item(42)), vector{1});
      check_eq(collect(range(1, 2).on_error_return_item(42)), vector{1, 2});
      check_eq(collect(range(1, 3).on_error_return_item(42)), vector{1, 2, 3});
      check_eq(collect(range(1, 0).on_error_return_item(42)), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).on_error_return_item(42)), vector{1});
      check_eq(collect(build(range(1, 2)).on_error_return_item(42)),
               vector{1, 2});
      check_eq(collect(build(range(1, 3)).on_error_return_item(42)),
               vector{1, 2, 3});
      check_eq(collect(build(range(1, 0)).on_error_return_item(42)), nil);
    }
  }
  SECTION("on_error_return_item() returns the item when an error occurs") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().on_error_return_item(42)), vector{42});
      check_eq(collect(range(1, 2)
                         .concat(obs_error())
                         .concat(range(1, 2))
                         .on_error_return_item(42)),
               vector{1, 2, 42});
      check_eq(collect(range(1, 3)
                         .concat(obs_error())
                         .concat(range(1, 3))
                         .on_error_return_item(42)),
               vector{1, 2, 3, 42});
      check_eq(
        collect(
          range(1, 2).concat(obs_error()).on_error_return_item(42).take(2)),
        vector{1, 2});
      check_eq(
        collect(
          range(1, 3).concat(obs_error()).on_error_return_item(42).take(3)),
        vector{1, 2, 3});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).on_error_return_item(42)),
               vector{42});
      check_eq(collect(
                 build(range(1, 2).concat(obs_error()).concat(range(1, 2)))
                   .on_error_return_item(42)),
               vector{1, 2, 42});
      check_eq(collect(
                 build(range(1, 3).concat(obs_error()).concat(range(1, 3)))
                   .on_error_return_item(42)),
               vector{1, 2, 3, 42});
      check_eq(collect(build(range(1, 2).concat(obs_error()))
                         .on_error_return_item(42)
                         .take(2)),
               vector{1, 2});
      check_eq(collect(build(range(1, 3).concat(obs_error()))
                         .on_error_return_item(42)
                         .take(3)),
               vector{1, 2, 3});
    }
  }
}

TEST("on_error_return() replaces an error with a value") {
  auto return_42 = [](const error&) { return expected<int>{42}; };
  SECTION("on_error_return() does nothing if no error occurs") {
    SECTION("blueprint") {
      check_eq(collect(range(1, 1).on_error_return(return_42)), vector{1});
      check_eq(collect(range(1, 2).on_error_return(return_42)), vector{1, 2});
      check_eq(collect(range(1, 3).on_error_return(return_42)),
               vector{1, 2, 3});
      check_eq(collect(range(1, 0).on_error_return(return_42)), nil);
    }
    SECTION("observable") {
      check_eq(collect(build(range(1, 1)).on_error_return(return_42)),
               vector{1});
      check_eq(collect(build(range(1, 2)).on_error_return(return_42)),
               vector{1, 2});
      check_eq(collect(build(range(1, 3)).on_error_return(return_42)),
               vector{1, 2, 3});
      check_eq(collect(build(range(1, 0)).on_error_return(return_42)), nil);
    }
  }
  SECTION("on_error_return() replaces an error with a value from the handler") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().on_error_return(return_42)), vector{42});
      check_eq(collect(range(1, 2)
                         .concat(obs_error())
                         .concat(range(1, 2))
                         .on_error_return(return_42)),
               vector{1, 2, 42});
      check_eq(collect(range(1, 3)
                         .concat(obs_error())
                         .concat(range(1, 3))
                         .on_error_return(return_42)),
               vector{1, 2, 3, 42});
      check_eq(
        collect(
          range(1, 2).concat(obs_error()).on_error_return(return_42).take(2)),
        vector{1, 2});
      check_eq(
        collect(
          range(1, 3).concat(obs_error()).on_error_return(return_42).take(3)),
        vector{1, 2, 3});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).on_error_return(return_42)),
               vector{42});
      check_eq(collect(
                 build(range(1, 2).concat(obs_error()).concat(range(1, 2)))
                   .on_error_return(return_42)),
               vector{1, 2, 42});
      check_eq(collect(
                 build(range(1, 3).concat(obs_error()).concat(range(1, 3)))
                   .on_error_return(return_42)),
               vector{1, 2, 3, 42});
      check_eq(collect(build(range(1, 2).concat(obs_error()))
                         .on_error_return(return_42)
                         .take(2)),
               vector{1, 2});
      check_eq(collect(build(range(1, 3).concat(obs_error()))
                         .on_error_return(return_42)
                         .take(3)),
               vector{1, 2, 3});
    }
  }
  SECTION("on_error_return() forwards errors from the handler") {
    auto return_unexpected = [](const error&) {
      return expected<int>{unexpect, sec::unexpected_message};
    };
    auto return_err = [](const error& err) {
      return expected<int>{unexpect, err};
    };
    SECTION("blueprint") {
      check_eq(collect(obs_error().on_error_return(return_unexpected)),
               error_code{sec::unexpected_message});
      check_eq(collect(range(1, 2)
                         .concat(obs_error())
                         .concat(range(1, 2))
                         .on_error_return(return_unexpected)),
               error_code{sec::unexpected_message});
      check_eq(collect(range(1, 3)
                         .concat(obs_error())
                         .concat(range(1, 3))
                         .on_error_return(return_err)),
               error_code{sec::runtime_error});
      check_eq(collect(
                 range(1, 2).concat(obs_error()).on_error_return(return_err)),
               error_code{sec::runtime_error});
      check_eq(
        collect(
          range(1, 3).concat(obs_error()).on_error_return(return_unexpected)),
        error_code{sec::unexpected_message});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error()).on_error_return(return_unexpected)),
               error_code{sec::unexpected_message});
      check_eq(collect(
                 build(range(1, 2).concat(obs_error()).concat(range(1, 2)))
                   .on_error_return(return_unexpected)),
               error_code{sec::unexpected_message});
      check_eq(collect(
                 build(range(1, 3).concat(obs_error()).concat(range(1, 3)))
                   .on_error_return(return_err)),
               error_code{sec::runtime_error});
      check_eq(
        collect(
          build(range(1, 2).concat(obs_error())).on_error_return(return_err)),
        error_code{sec::runtime_error});
      check_eq(collect(build(range(1, 3).concat(obs_error()))
                         .on_error_return(return_unexpected)),
               error_code{sec::unexpected_message});
    }
  }
}

TEST("start_with(value) builds observable that emits value first") {
  const auto value = 1;
  SECTION("start_with(value) adds value as first element") {
    SECTION("blueprint") {
      check_eq(collect(range(2, 3).start_with(value)), vector{1, 2, 3, 4});
      check_eq(collect(range(2, 3).start_with(value).take(3)), vector{1, 2, 3});
      check_eq(collect(range(2, 3).start_with(value).first()), vector{1});
      check_eq(collect(range(2, 3).start_with(value).last()), vector{4});
    }
    SECTION("observable") {
      check_eq(collect(build(range(2, 3).start_with(value))),
               vector{1, 2, 3, 4});
      check_eq(collect(build(range(2, 3).start_with(value).take(3))),
               vector{1, 2, 3});
      check_eq(collect(build(range(2, 3).start_with(value).first())),
               vector{1});
      check_eq(collect(build(range(2, 3).start_with(value).last())), vector{4});
    }
  }
  SECTION("start_with(value) adds observable as first element") {
    SECTION("blueprint") {
      check_eq(collect(range(2, 3).start_with(range(1, 2))),
               vector{1, 2, 2, 3, 4});
      check_eq(collect(range(2, 3).start_with(make_observable().empty<int>())),
               vector{2, 3, 4});
      check_eq(collect(range(2, 3).start_with(range(1, 0))), vector{2, 3, 4});
    }
    SECTION("observable") {
      check_eq(collect(build(range(2, 3).start_with(range(1, 2)))),
               vector{1, 2, 2, 3, 4});
      check_eq(collect(
                 build(range(2, 3).start_with(make_observable().empty<int>()))),
               vector{2, 3, 4});
      check_eq(collect(build(range(2, 3).start_with(range(1, 0)))),
               vector{2, 3, 4});
    }
  }
  SECTION("start_with(value) forwards error)") {
    SECTION("blueprint") {
      check_eq(collect(obs_error().start_with(value)),
               error_code{sec::runtime_error});
      check_eq(collect(obs_error().start_with(range(1, 2))),
               error_code{sec::runtime_error});
      check_eq(collect(range(1, 2).start_with(obs_error())),
               error_code{sec::runtime_error});
    }
    SECTION("observable") {
      check_eq(collect(build(obs_error().start_with(value))),
               error_code{sec::runtime_error});
      check_eq(collect(build(obs_error().start_with(range(1, 2)))),
               error_code{sec::runtime_error});
      check_eq(collect(build(range(1, 2).start_with(obs_error()))),
               error_code{sec::runtime_error});
    }
  }
}

TEST("flow transformations handle unexpected upstream signals") {
  auto src = make_counted<caf::flow::op::ucast<int>>(coordinator());
  auto xs = caf::flow::observable<int>{src};
  auto snk = make_passive_observer<int>();
  xs.take(1).subscribe(snk->as_observer());
  auto in = src->state().out;
  require(in.valid());
  SECTION("late errors are ignored") {
    src->push(42);
    in.on_error(sec::runtime_error);
  }
  SECTION("duplicate subscriptions are canceled") {
    auto sub = make_counting_sub();
    in.on_subscribe(caf::flow::subscription{sub});
    check(sub->disposed());
    check_eq(sub->demand, 0u);
    src->push(42);
  }
  require(snk->request(1));
  run_flows();
  check_eq(snk->buf, vector{42});
  check(snk->completed());
}

SCENARIO("auto_connect operators stay connected even without subscribers") {
  GIVEN("a connectable with an input observable") {
    auto src = caf::flow::multicaster<int>{coordinator()};
    auto pub = src.as_observable().publish();
    auto uut = pub.auto_connect(2);
    check(!pub.pimpl()->connected());
    WHEN("two subscribers subscribe and then cancel their subscriptions") {
      auto snk1 = make_auto_observer<int>();
      auto snk2 = make_auto_observer<int>();
      uut.subscribe(snk1->as_observer());
      uut.subscribe(snk2->as_observer());
      check(pub.pimpl()->connected());
      src.push(0);
      run_flows();
      snk1->sub.cancel();
      snk2->sub.cancel();
      THEN("the operator stays connected and new subscribers see new "
           "items") {
        check(pub.pimpl()->connected());
        src.push(1); // lost, because no subscribers exist anymore
        auto snk3 = make_auto_observer<int>();
        uut.subscribe(snk3->as_observer());
        run_flows();
        src.push(2); // arrives at snk3
        run_flows();
        check_eq(snk1->buf, std::vector{0});
        check_eq(snk2->buf, std::vector{0});
        check_eq(snk3->buf, std::vector{2});
      }
    }
    src.close();
  }
}

TEST("calling auto_connect(0) connects immediately") {
  auto src = caf::flow::multicaster<int>{coordinator()};
  auto pub = src.as_observable().publish();
  auto uut = pub.auto_connect(0);
  check(pub.pimpl()->connected());
  src.close();
}

TEST("calling ref_count(0) is an error") {
  auto src = caf::flow::multicaster<int>{coordinator()};
  auto pub = src.as_observable().publish();
  auto uut = pub.ref_count(0);
  auto snk = make_auto_observer<int>();
  uut.subscribe(snk->as_observer());
  run_flows();
  check(snk->aborted());
}

SCENARIO("a ref_count operator disconnects when no subscribers exist") {
  GIVEN("a connectable with an input observable") {
    auto src = caf::flow::multicaster<int>{coordinator()};
    auto pub = src.as_observable().publish();
    auto uut = pub.ref_count(2);
    check(!pub.pimpl()->connected());
    WHEN("two subscribers subscribe and then cancel their subscriptions") {
      auto snk1 = make_auto_observer<int>();
      auto snk2 = make_auto_observer<int>();
      uut.subscribe(snk1->as_observer());
      uut.subscribe(snk2->as_observer());
      check(pub.pimpl()->connected());
      src.push(0);
      run_flows();
      snk1->sub.cancel();
      snk2->sub.cancel();
      THEN("the operator disconnects and re-connects when subscribed "
           "again") {
        check(!pub.pimpl()->connected());
        src.push(1); // lost, because no subscribers exist anymore
        auto snk3 = make_auto_observer<int>();
        check_ne(uut.pimpl(), nullptr);
        uut.subscribe(snk3->as_observer());
        run_flows();
        check(pub.pimpl()->connected());
        src.push(2); // arrives at snk3
        run_flows();
        check_eq(snk1->buf, std::vector{0});
        check_eq(snk2->buf, std::vector{0});
        check_eq(snk3->buf, std::vector{2});
      }
    }
    WHEN("disposing a connection and re-connecting before the on_error "
         "event") {
      auto snk1 = make_auto_observer<int>();
      auto snk2 = make_auto_observer<int>();
      uut.subscribe(snk1->as_observer());
      uut.subscribe(snk2->as_observer());
      run_flows();
      check(pub.pimpl()->connected());
      snk1->sub.cancel();
      snk2->sub.cancel();
      check_ne(pending_actions(),
               0u);                     // pending on_error(ec::disposed) event
      check(!pub.pimpl()->connected()); // conn_ is already disposed
      auto snk3 = make_auto_observer<int>();
      uut.subscribe(snk3->as_observer());
      THEN("the stale on_error event is ignored") {
        check(pub.pimpl()->connected()); // the operator created a fresh conn_
        run_flows(); // calls on_error(ec::disposed) now: must be ignored
        check(pub.pimpl()->connected()); // conn_ must remain valid
      }
    }
    src.close();
  }
}

} // WITH_FIXTURE(test::fixture::flow)
