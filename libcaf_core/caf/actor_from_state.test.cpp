// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#include "caf/actor_from_state.hpp"

#include "caf/test/fixture/deterministic.hpp"
#include "caf/test/test.hpp"

#include "caf/event_based_actor.hpp"
#include "caf/typed_actor.hpp"

using namespace caf;

namespace {

behavior dummy_impl() {
  return {
    [](int) { return; },
    [](uint64_t) { return; },
  };
}

struct cell_state {
  static constexpr std::string_view name = "default-cell";

  cell_state() = default;

  explicit cell_state(int init) : value(init) {
    // nop
  }

  behavior make_behavior() {
    return {
      [this](get_atom) { return value; },
      [this](put_atom, int new_value) { value = new_value; },
    };
  }

  int value = 0;
};

using typed_cell_actor
  = typed_actor<result<int>(get_atom), result<void>(put_atom, int)>;

struct typed_cell_state {
  typed_cell_state() = default;

  explicit typed_cell_state(int init) : value(init) {
    // nop
  }

  typed_cell_actor::behavior_type make_behavior() {
    return {
      [this](get_atom) { return value; },
      [this](put_atom, int new_value) { value = new_value; },
    };
  }

  int value = 0;
};

} // namespace

WITH_FIXTURE(test::fixture::deterministic) {

TEST("named spawns set names and forward actor arguments") {
  auto dummy = sys.spawn(dummy_impl);
  auto check_name = [this](const auto& hdl, std::string_view expected) {
    auto* ptr = actor_cast<abstract_actor*>(hdl);
    check_eq(std::string_view{ptr->name()}, expected);
  };
  auto fun = [](event_based_actor*, int value) -> behavior {
    return {[value](get_atom) { return value; }};
  };
  SECTION("actor system spawns a function") {
    auto uut = sys.spawn_named("function", fun, 42);
    check_name(uut, "function");
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
  }
  SECTION("actor system spawns from state") {
    auto uut = sys.spawn_named(std::string_view{"cell-extra", 4},
                               actor_from_state<cell_state>, 42);
    check_name(uut, "cell");
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
  }
  SECTION("actor system spawns from typed state") {
    auto uut = sys.spawn_named("typed", actor_from_state<typed_cell_state>, 42);
    static_assert(std::is_same_v<decltype(uut), typed_cell_actor>);
    check_name(uut, "typed");
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
  }
  SECTION("parent spawns a function") {
    auto [parent, run_parent] = sys.spawn_inactive();
    auto uut = parent->spawn_named("child-function", fun, 42);
    check_name(uut, "child-function");
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
  }
  SECTION("parent spawns linked state") {
    auto [parent, run_parent] = sys.spawn_inactive();
    auto uut = parent->spawn_named<linked>("child-cell",
                                           actor_from_state<cell_state>, 42);
    check_name(uut, "child-cell");
    run_parent();
    expect<exit_msg>().to(uut);
  }
}

TEST("a default-constructed cell has value 0") {
  auto dummy = sys.spawn(dummy_impl);
  SECTION("dynamically typed") {
    auto uut = sys.spawn(actor_from_state<cell_state>);
    static_assert(std::is_same_v<decltype(uut), actor>);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(0).from(uut).to(dummy);
    inject().with(put_atom_v, 23).from(dummy).to(uut);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(23).from(uut).to(dummy);
  }
  SECTION("statically typed") {
    auto uut = sys.spawn(actor_from_state<typed_cell_state>);
    static_assert(std::is_same_v<decltype(uut), typed_cell_actor>);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(0).from(uut).to(dummy);
    inject().with(put_atom_v, 23).from(dummy).to(uut);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(23).from(uut).to(dummy);
  }
}

TEST("passing a value to the cell constructor overrides the default value") {
  auto dummy = sys.spawn(dummy_impl);
  SECTION("dynamically typed") {
    auto uut = sys.spawn(actor_from_state<cell_state>, 42);
    static_assert(std::is_same_v<decltype(uut), actor>);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
    inject().with(put_atom_v, 23).from(dummy).to(uut);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(23).from(uut).to(dummy);
  }
  SECTION("statically typed") {
    auto uut = sys.spawn(actor_from_state<typed_cell_state>, 42);
    static_assert(std::is_same_v<decltype(uut), typed_cell_actor>);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
    inject().with(put_atom_v, 23).from(dummy).to(uut);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(23).from(uut).to(dummy);
  }
}

TEST("actors can spawn stateful actors as children") {
  auto dummy = sys.spawn(dummy_impl);
  auto [parent, run_parent] = sys.spawn_inactive();
  SECTION("no flags") {
    auto uut = parent->spawn(actor_from_state<cell_state>, 42);
    static_assert(std::is_same_v<decltype(uut), actor>);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(42).from(uut).to(dummy);
    inject().with(put_atom_v, 23).from(dummy).to(uut);
    inject().with(get_atom_v).from(dummy).to(uut);
    expect<int>().with(23).from(uut).to(dummy);
  }
  SECTION("linked") {
    auto uut = parent->spawn<linked>(actor_from_state<cell_state>, 42);
    static_assert(std::is_same_v<decltype(uut), actor>);
    run_parent();
    check_eq(mail_count(), 1u);
    expect<exit_msg>().to(uut);
  }
}

namespace {

struct id_cell_state {
  explicit id_cell_state(event_based_actor* selfptr, uint64_t offset_init = 0)
    : self(selfptr), offset(offset_init) {
    // nop
  }

  behavior make_behavior() {
    return {
      [this](get_atom) { return self->id() + offset; },
    };
  }

  event_based_actor* self;
  uint64_t offset;
};

using typed_id_cell_actor = typed_actor<result<uint64_t>(get_atom)>;

struct typed_id_cell_state {
  explicit typed_id_cell_state(typed_id_cell_actor::pointer selfptr,
                               uint64_t offset_init = 0)
    : self(selfptr), offset(offset_init) {
    // nop
  }

  typed_id_cell_actor::behavior_type make_behavior() {
    return {
      [this](get_atom) { return self->id() + offset; },
    };
  }

  typed_id_cell_actor::pointer self;
  uint64_t offset;
};

} // namespace

TEST("the state may take the self pointer as constructor argument") {
  auto dummy = sys.spawn(dummy_impl);
  SECTION("no additional constructor argument") {
    SECTION("dynamically typed") {
      auto uut = sys.spawn(actor_from_state<id_cell_state>);
      static_assert(std::is_same_v<decltype(uut), actor>);
      inject().with(get_atom_v).from(dummy).to(uut);
      expect<uint64_t>().with(uut->id()).from(uut).to(dummy);
    }
    SECTION("statically typed") {
      auto uut = sys.spawn(actor_from_state<typed_id_cell_state>);
      static_assert(std::is_same_v<decltype(uut), typed_id_cell_actor>);
      inject().with(get_atom_v).from(dummy).to(uut);
      expect<uint64_t>().with(uut->id()).from(uut).to(dummy);
    }
  }
  SECTION("with offset constructor argument") {
    SECTION("dynamically typed") {
      auto uut = sys.spawn(actor_from_state<id_cell_state>, 2u);
      static_assert(std::is_same_v<decltype(uut), actor>);
      inject().with(get_atom_v).from(dummy).to(uut);
      expect<uint64_t>().with(uut->id() + 2).from(uut).to(dummy);
    }
    SECTION("statically typed") {
      auto uut = sys.spawn(actor_from_state<typed_id_cell_state>, 2u);
      static_assert(std::is_same_v<decltype(uut), typed_id_cell_actor>);
      inject().with(get_atom_v).from(dummy).to(uut);
      expect<uint64_t>().with(uut->id() + 2).from(uut).to(dummy);
    }
  }
}

TEST("the state destructor may send messages") {
  struct state {
    state(event_based_actor* selfptr, actor buddy_hdl,
          std::shared_ptr<bool> is_destroyed_flag)
      : self(selfptr),
        buddy(std::move(buddy_hdl)),
        is_destroyed(std::move(is_destroyed_flag)) {
      // nop
    }

    ~state() {
      // CAF must guarantee that we have a strong reference to `self` here, even
      // if the actor terminates because it became unreachable.
      runnable::current().check_ge(self->ctrl()->strong_reference_count(), 1u);
      self->mail(42).send(buddy);
      *is_destroyed = true;
    }

    behavior make_behavior() {
      return {
        [](get_atom) { return 42; },
      };
    }

    event_based_actor* self;
    actor buddy;
    std::shared_ptr<bool> is_destroyed;
  };
  auto dummy = sys.spawn(dummy_impl);
  auto is_destroyed = std::make_shared<bool>(false);
  auto uut = sys.spawn(actor_from_state<state>, dummy, is_destroyed);
  check(!*is_destroyed);
  uut = nullptr;
  check(*is_destroyed);
  expect<int>().with(42).to(dummy);
}

} // WITH_FIXTURE(test::fixture::deterministic)
