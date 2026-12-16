// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/response_promise.hpp"

#include "caf/test/fixture/deterministic.hpp"
#include "caf/test/scenario.hpp"
#include "caf/test/test.hpp"

#include "caf/event_based_actor.hpp"
#include "caf/scoped_actor.hpp"
#include "caf/sec.hpp"

using namespace caf;
using namespace std::literals;

namespace {

behavior adder() {
  return {
    [](int x, int y) { return x + y; },
    [](ok_atom) {},
  };
}

behavior delegator(event_based_actor* self, actor worker) {
  return {
    [=](int x, int y) {
      auto promise = self->make_response_promise();
      return promise.mail(x, y).delegate(worker);
    },
    [=](ok_atom) {
      auto promise = self->make_response_promise();
      return promise.mail(ok_atom_v).delegate(worker);
    },
  };
}

behavior requester_v1(event_based_actor* self, actor worker) {
  return {
    [=](int x, int y) {
      auto rp = self->make_response_promise();
      self->request(worker, infinite, x, y)
        .then(
          [rp](int result) mutable {
            test::runnable::current().check(rp.pending());
            rp.deliver(result);
          },
          [rp](error err) mutable {
            test::runnable::current().check(rp.pending());
            rp.deliver(std::move(err));
          });
      return rp;
    },
    [=](ok_atom) {
      auto rp = self->make_response_promise();
      self->request(worker, infinite, ok_atom_v)
        .then(
          [rp]() mutable {
            test::runnable::current().check(rp.pending());
            rp.deliver();
          },
          [rp](error err) mutable {
            test::runnable::current().check(rp.pending());
            rp.deliver(std::move(err));
          });
      return rp;
    },
  };
}

behavior nullary_adder() {
  return {
    [] { return 42; },
  };
}

behavior nullary_delegator(event_based_actor* self, actor worker) {
  return {
    [=](ok_atom) {
      auto promise = self->make_response_promise();
      return promise.mail().delegate(worker);
    },
  };
}

behavior urgent_delegator(event_based_actor* self, actor worker) {
  return {
    [=](int x, int y) {
      auto promise = self->make_response_promise();
      return promise.mail(x, y).urgent().delegate(worker);
    },
  };
}

behavior invalid_delegator(event_based_actor* self) {
  return {
    [=](int x) {
      auto promise = self->make_response_promise();
      return promise.mail(x).delegate(actor{});
    },
  };
}

behavior deferred_delegator(event_based_actor* self, actor worker) {
  return {
    [=](int x, int y) {
      auto msg = self->make_response_promise().mail(x, y);
      return std::move(msg).delegate(worker);
    },
  };
}

behavior requester_v2(event_based_actor* self, actor worker) {
  return {
    [=](int x, int y) {
      auto rp = self->make_response_promise();
      auto deliver = [rp](expected<int> x) mutable {
        test::runnable::current().check(rp.pending());
        rp.deliver(std::move(x));
      };
      self->request(worker, infinite, x, y)
        .then([deliver](int result) mutable { deliver(result); },
              [deliver](error err) mutable {
                deliver(expected<int>{unexpect, std::move(err)});
              });
      return rp;
    },
    [=](ok_atom) {
      auto rp = self->make_response_promise();
      auto deliver = [rp](expected<void> x) mutable {
        test::runnable::current().check(rp.pending());
        rp.deliver(std::move(x));
      };
      self->request(worker, infinite, ok_atom_v)
        .then([deliver]() mutable { deliver({}); },
              [deliver](error err) mutable {
                deliver(expected<void>{unexpect, std::move(err)});
              });
      return rp;
    },
  };
}

} // namespace

WITH_FIXTURE(test::fixture::deterministic) {

SCENARIO("response promises allow delaying of response messages") {
  auto adder_hdl = sys.spawn(adder);
  std::map<std::string, actor> impls;
  impls["with a value or an error"] = sys.spawn(requester_v1, adder_hdl);
  impls["with an expected<T>"] = sys.spawn(requester_v2, adder_hdl);
  scoped_actor self{sys};
  for (auto& [desc, hdl] : impls) {
    GIVEN("a dispatcher that calls deliver " + desc + "on its promise") {
      WHEN("sending a request with two integers to the dispatcher") {
        inject().with(3, 4).from(self).to(hdl);
        THEN("clients receive the response from the dispatcher") {
          expect<int, int>().with(3, 4).from(hdl).to(adder_hdl);
          expect<int>().with(7).from(adder_hdl).to(hdl);
          auto received = std::make_shared<bool>(false);
          self->receive([this, received](int received_int) {
            *received = true;
            check_eq(received_int, 7);
          });
          check(*received);
          dispatch_messages();
        }
      }
      WHEN("sending ok_atom to the dispatcher synchronously") {
        auto res = self->mail(ok_atom_v).request(hdl, infinite);
        auto fetch_result = [&] {
          message result;
          std::move(res).receive([] {}, // void result
                                 [&](const error& reason) {
                                   result = make_message(reason);
                                 });
          return result;
        };
        THEN("clients receive an empty response from the dispatcher") {
          expect<ok_atom>().from(self).to(hdl);
          expect<ok_atom>().from(hdl).to(adder_hdl);
          dispatch_message();
          check(fetch_result().empty());
        }
      }
      WHEN("sending ok_atom to the dispatcher asynchronously") {
        THEN("clients receive no response from the dispatcher") {
          inject().with(ok_atom_v).from(self).to(hdl);
          expect<ok_atom>().from(hdl).to(adder_hdl);
          dispatch_message();
          check(self->mailbox().empty());
        }
      }
    }
  }
}

SCENARIO("response promises send errors when broken") {
  auto adder_hdl = sys.spawn(adder);
  auto hdl = sys.spawn(requester_v1, adder_hdl);
  scoped_actor self{sys};
  GIVEN("a dispatcher, and adder and a client") {
    WHEN("the dispatcher terminates before calling deliver on its promise") {
      inject().with(3, 4).from(self).to(hdl);
      inject().with(exit_msg{hdl.address(), exit_reason::kill}).to(hdl);
      THEN("clients receive a broken_promise error") {
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](error e) {
          *received = true;
          check_eq(e, sec::broken_promise);
        });
        check(*received);
      }
    }
  }
}

SCENARIO("response promises allow delegation") {
  GIVEN("a dispatcher that calls delegate on its promise") {
    scoped_actor self{sys};
    auto adder_hdl = sys.spawn(adder);
    auto hdl = sys.spawn(delegator, adder_hdl);
    WHEN("sending a request to the dispatcher") {
      inject().with(3, 4).from(self).to(hdl);
      THEN("clients receive the response from the adder") {
        expect<int, int>().with(3, 4).from(self).to(adder_hdl);
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](int received_int) {
          *received = true;
          check_eq(received_int, 7);
        });
        check(*received);
      }
    }
    WHEN("sending ok_atom to the dispatcher synchronously") {
      auto res = self->mail(ok_atom_v).request(hdl, infinite);
      auto fetch_result = [&] {
        message result;
        std::move(res).receive([] {}, // void result
                               [&](const error& reason) {
                                 result = make_message(reason);
                               });
        return result;
      };
      THEN("clients receive an empty response from the adder") {
        expect<ok_atom>().from(self).to(hdl);
        expect<ok_atom>().from(self).to(adder_hdl);
        dispatch_message();
        check(fetch_result().empty());
      }
    }
  }
}

SCENARIO("response promises allow delegation without arguments") {
  GIVEN("a dispatcher that delegates an empty message") {
    scoped_actor self{sys};
    auto adder_hdl = sys.spawn(nullary_adder);
    auto hdl = sys.spawn(nullary_delegator, adder_hdl);
    WHEN("sending a request to the dispatcher") {
      inject().with(ok_atom_v).from(self).to(hdl);
      THEN("clients receive the response from the nullary adder") {
        expect<>().from(self).to(adder_hdl);
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](int received_int) {
          *received = true;
          check_eq(received_int, 42);
        });
        check(*received);
      }
    }
  }
}

SCENARIO("response promises allow urgent delegation") {
  GIVEN("a dispatcher that delegates with high priority") {
    scoped_actor self{sys};
    auto adder_hdl = sys.spawn(adder);
    auto hdl = sys.spawn(urgent_delegator, adder_hdl);
    WHEN("sending a request to the dispatcher") {
      inject().with(3, 4).from(self).to(hdl);
      THEN("the delegated message inherits the high priority") {
        expect<int, int>()
          .with(3, 4)
          .priority(message_priority::high)
          .from(self)
          .to(adder_hdl);
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](int received_int) {
          *received = true;
          check_eq(received_int, 7);
        });
        check(*received);
      }
    }
  }
}

SCENARIO("response promises report invalid delegation targets") {
  GIVEN("a dispatcher that delegates to an invalid actor") {
    scoped_actor self{sys};
    auto hdl = sys.spawn(invalid_delegator);
    WHEN("sending a request to the dispatcher") {
      inject().with(42).from(self).to(hdl);
      THEN("the client receives an invalid_delegate error") {
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](const error& reason) {
          *received = true;
          check_eq(reason, sec::invalid_delegate);
        });
        check(*received);
      }
    }
  }
}

SCENARIO("response promises allow deferred delegation") {
  GIVEN("a dispatcher that stores the mail proxy before delegating") {
    scoped_actor self{sys};
    auto adder_hdl = sys.spawn(adder);
    auto hdl = sys.spawn(deferred_delegator, adder_hdl);
    WHEN("sending a request to the dispatcher") {
      inject().with(3, 4).from(self).to(hdl);
      THEN("clients receive the response from the adder") {
        expect<int, int>().with(3, 4).from(self).to(adder_hdl);
        auto received = std::make_shared<bool>(false);
        self->receive([this, received](int received_int) {
          *received = true;
          check_eq(received_int, 7);
        });
        check(*received);
        // The dispatcher created its mail proxy from a temporary promise. The
        // proxy must keep the shared state of the promise alive, otherwise the
        // client would have received a broken_promise error.
        check(self->mailbox().empty());
      }
    }
  }
}

TEST("a promise and its mail proxy share completion state") {
  auto client = sys.spawn([] { return behavior{[](int) {}}; });
  auto worker = sys.spawn(adder);
  auto dispatcher = sys.spawn([this, worker](event_based_actor* self) {
    return behavior{[this, self, worker](bool delegate_first) {
      auto promise = self->make_response_promise();
      auto mail = promise.mail(3, 4);
      if (delegate_first) {
        auto result = std::move(mail).delegate(worker);
        check(!promise.pending());
        promise.deliver(42);
        return result;
      } else {
        promise.deliver(42);
        return std::move(mail).delegate(worker);
      }
    }};
  });
  SECTION("delegating prevents a subsequent delivery") {
    inject().with(true).from(client).to(dispatcher);
    expect<int, int>().with(3, 4).from(client).to(worker);
    expect<int>().with(7).from(worker).to(client);
    check_eq(mail_count(), 0u);
  }
  SECTION("delivering prevents a subsequent delegation") {
    inject().with(false).from(client).to(dispatcher);
    expect<int>().with(42).from(dispatcher).to(client);
    check_eq(mail_count(), 0u);
  }
}

TEST("completed promises do not keep actors alive") {
  auto promise = std::make_shared<response_promise>();
  auto client = sys.spawn([] { return behavior{[](int) {}, [](error&) {}}; });
  auto worker = sys.spawn(adder);
  auto dispatcher = sys.spawn([promise, worker](event_based_actor* self) {
    return behavior{[promise, worker, self](int mode) {
      *promise = self->make_response_promise();
      if (mode == 0)
        return promise->mail(3, 4).delegate(worker);
      if (mode == 1)
        return promise->mail(3, 4).delegate(actor{});
      auto copy = *promise;
      copy.deliver(42);
      return delegated<message>{};
    }};
  });
  auto weak_dispatcher = actor_cast<weak_actor_ptr>(dispatcher);
  auto weak_client = actor_cast<weak_actor_ptr>(client);
  SECTION("delegation") {
    inject().with(0).from(client).to(dispatcher);
    expect<int, int>().with(3, 4).from(client).to(worker);
    expect<int>().with(7).from(worker).to(client);
  }
  SECTION("invalid delegation") {
    inject().with(1).from(client).to(dispatcher);
    expect<error>()
      .with(make_error(sec::invalid_delegate))
      .from(dispatcher)
      .to(client);
  }
  SECTION("delivery through a copy") {
    inject().with(2).from(client).to(dispatcher);
    expect<int>().with(42).from(dispatcher).to(client);
  }
  check(!promise->pending());
  dispatcher = nullptr;
  client = nullptr;
  check_eq(weak_dispatcher.ctrl()->strong_reference_count(), 0u);
  check_eq(weak_client.ctrl()->strong_reference_count(), 0u);
  *promise = {};
}

} // WITH_FIXTURE(test::fixture::deterministic)

TEST("GH - 1306 regression") {
  actor_system_config cfg;
  cfg.set("caf.scheduler.max-threads", 1u);
  actor_system sys{cfg};
  auto aut = sys.spawn([](caf::event_based_actor* self) -> behavior {
    return {
      [self](int32_t x) {
        auto rp = self->make_response_promise();
        self->run_delayed(1h, [rp, x]() mutable { rp.deliver(x + x); });
        return rp;
      },
    };
  });
  scoped_actor self{sys};
  self->mail(21).send(aut);
  self->send_exit(aut, exit_reason::kill);
  aut = nullptr;
  // Destroying the now obsolete action now destroys the promise. If the promise
  // access the self pointer this triggers a heap-use-after-free since the AUT
  // has been destroyed at this point.
}
