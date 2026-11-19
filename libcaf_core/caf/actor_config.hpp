// This file is part of CAF, the C++ Actor Framework. See the file LICENSE in
// the main distribution directory for license terms and copyright or visit
// https://github.com/actor-framework/actor-framework/blob/main/LICENSE.

#pragma once

#include "caf/detail/core_export.hpp"
#include "caf/detail/unique_function.hpp"
#include "caf/fwd.hpp"
#include "caf/spawn_options.hpp"

#include <string>
#include <string_view>

namespace caf {

/// Stores spawn-time settings and flags.
class CAF_CORE_EXPORT actor_config {
public:
  // -- member types -----------------------------------------------------------

  using init_fun_type = detail::unique_function<behavior(local_actor*)>;

  // -- constructors, destructors, and assignment operators --------------------

  explicit actor_config(spawn_options options, scheduler* sched_ptr = nullptr,
                        local_actor* parent_ptr = nullptr) noexcept
    : sched(sched_ptr), parent(parent_ptr), flags(static_cast<int>(options)) {
    // nop
  }

  actor_control_block* ctrl = nullptr;
  scheduler* sched;
  local_actor* parent;
  int flags = 0;
  detail::unique_function<behavior(local_actor*)> init_fun;
  detail::mailbox_factory* mbox_factory = nullptr;

  /// Name assigned to the actor. An empty name selects the default.
  /// -> could be a string_view, allowing the actor to use something else than
  ///    std::string to store the user-provided name (e.g. inline buffer).
  std::string name;

  /// Overrides `name` if it has not been set yet.
  actor_config& set_default_name(std::string_view x) {
    if (name.empty()) {
      name = x;
    }
    return *this;
  }

  actor_config& add_flag(int x) {
    flags |= x;
    return *this;
  }
};

/// @relates actor_config
CAF_CORE_EXPORT std::string to_string(const actor_config& x);

} // namespace caf
