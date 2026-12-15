// This example simulates a client that launches a request every 10-300 ms.
// A coordinator delegates each request to one of ten HTTP workers.
// Press Ctrl+C to shut down the actors.
//
// Communication pattern:
//
//        client_job       coordinator         worker
//          |                  |                  |
//          | ----(read)-----> |                  |
//          |                  | --(forward)----> |
//          |                  | <---(finished)-- |
//          | <-------------(reply)-------------- |
//          X

#include "caf/net/http/status.hpp"
#include "caf/net/http/with_v2.hpp"
#include "caf/net/middleman.hpp"

#include "caf/actor_from_state.hpp"
#include "caf/actor_system.hpp"
#include "caf/byte_span.hpp"
#include "caf/caf_main.hpp"
#include "caf/event_based_actor.hpp"
#include "caf/mail_cache.hpp"
#include "caf/scoped_actor.hpp"
#include "caf/uri.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

CAF_BEGIN_TYPE_ID_BLOCK(http_fuse, first_custom_type_id)

  CAF_ADD_TYPE_ID(http_fuse, (std::vector<char>) )

  CAF_ADD_ATOM(http_fuse, read_atom)
  CAF_ADD_ATOM(http_fuse, fail_atom)
  CAF_ADD_ATOM(http_fuse, next_atom)
  CAF_ADD_ATOM(http_fuse, reply_atom)
  CAF_ADD_ATOM(http_fuse, finished_atom)

CAF_END_TYPE_ID_BLOCK(http_fuse)

namespace http = caf::net::http;

using namespace std::literals;

using buffer_type = std::vector<char>;

// -- constants ----------------------------------------------------------------

constexpr size_t num_workers = 10;
constexpr int min_req_interval = 10;
constexpr int max_req_interval = 300;

// Set by the signal handler to request shutdown.
std::atomic<bool> shutdown_flag;

// -- actor states -------------------------------------------------------------

// Prints a message when an actor starts or stops.
struct base_state {
  explicit base_state(caf::event_based_actor* selfptr) : self(selfptr) {
    // nop
  }

  virtual ~base_state() {
    self->println(color, "{}[{}]: done", self->name(), self->id());
  }

  void init(caf::term new_color) {
    color = new_color;
    self->println(color, "{}[{}]: started", self->name(), self->id());
  }

  caf::event_based_actor* self;
  caf::term color = caf::term::reset;
};

// Sends a single read request and waits for the worker's reply.
struct client_job_state : base_state {
  client_job_state(caf::event_based_actor* self, caf::actor parent)
    : base_state(self), parent(std::move(parent)) {
    // nop
  }

  caf::behavior make_behavior() {
    init(caf::term::blue);
    self
      ->mail(read_atom_v, "http://www.example.com/index.html", uint64_t{0},
             uint64_t{4095})
      .send(parent);
    return {
      [this](reply_atom, const buffer_type& buf) {
        self->println(color, "{}[{}]: successfully received {} bytes",
                      self->name(), self->id(), buf.size());
        self->quit();
      },
      [this](fail_atom) {
        self->println(color, "{}[{}]: failure", self->name(), self->id());
        self->quit();
      },
    };
  }

  caf::actor parent;
  static constexpr const char* name = "http.client-job";
};

// Spawns a new client job at random intervals.
struct client_state : base_state {
  client_state(caf::event_based_actor* self, caf::actor parent)
    : base_state(self),
      parent(std::move(parent)),
      re(std::random_device{}()),
      dist(min_req_interval, max_req_interval) {
    // nop
  }

  caf::behavior make_behavior() {
    self->link_to(parent);
    init(caf::term::green);
    self->mail(next_atom_v).send(self);
    return {
      [this](next_atom) {
        self->println(color, "{}[{}]: spawn new client_job (nr. {})",
                      self->name(), self->id(), ++count);
        self->spawn<caf::detached + caf::linked>(
          caf::actor_from_state<client_job_state>, parent);
        // Schedule the next job.
        auto delay = dist(re);
        self->mail(next_atom_v)
          .delay(std::chrono::milliseconds(delay))
          .send(self);
      },
    };
  }

  caf::actor parent;
  size_t count = 0;
  std::default_random_engine re;
  std::uniform_int_distribution<int> dist;
  static constexpr const char* name = "http.client";
};

// Runs synchronous HTTP requests on a dedicated thread.
struct worker_state : base_state {
  worker_state(caf::event_based_actor* self, caf::actor parent)
    : base_state(self), parent(std::move(parent)) {
    // nop
  }

  caf::behavior make_behavior() {
    init(caf::term::yellow);
    return {
      [this](read_atom, const std::string& fname, uint64_t offset,
             uint64_t range) -> caf::message {
        self->println(color, "{}[{}]: start reading {} at offset {}",
                      self->name(), self->id(), fname, offset);
        auto bytes = "bytes=" + std::to_string(offset) + "-"
                     + std::to_string(range);
        auto res = http::with_v2(self->system())
                     .sync()
                     .connect(caf::make_uri(fname))
                     .retry_delay(100ms)
                     .max_retry_count(5)
                     .connection_timeout(250ms)
                     .add_header_field("Range", std::move(bytes))
                     .get();
        // Notify the coordinator even if the request failed.
        self->mail(finished_atom_v).send(parent);
        if (!res) {
          self->println(color, "{}[{}]: HTTP request failed: {}", self->name(),
                        self->id(), res.error());
          return caf::make_message(fail_atom_v);
        }
        auto code = static_cast<uint16_t>(res->code());
        switch (res->code()) {
          case http::status::ok:
          case http::status::partial_content: {
            auto body = caf::to_string_view(res->body());
            self->println(color, "{}[{}]: received {} bytes with HTTP code {}",
                          self->name(), self->id(), body.size(), code);
            return caf::make_message(reply_atom_v,
                                     buffer_type{body.begin(), body.end()});
          }
          case http::status::not_found:
            self->println(color,
                          "{}[{}]: download failed with HTTP code 404 "
                          "(file does not exist)",
                          self->name(), self->id());
            break;
          default:
            self->println(color, "{}[{}]: download failed with HTTP code {}",
                          self->name(), self->id(), code);
        }
        return caf::make_message(fail_atom_v);
      },
    };
  }

  caf::actor parent;
  static constexpr const char* name = "http.worker";
};

// Delegates read requests to idle workers and caches them when all are busy.
struct coordinator_state : base_state {
  explicit coordinator_state(caf::event_based_actor* self)
    : base_state(self), cache(self, 10) {
    // nop
  }

  caf::behavior make_behavior() {
    init(caf::term::magenta);
    // Spawn the workers.
    for (size_t i = 0; i < num_workers; ++i) {
      auto fn = caf::actor_from_state<worker_state>;
      idle.push_back(self->spawn<caf::detached + caf::linked>(fn, self));
    }
    self->println(color, "{}[{}]: spawned {} worker(s)", self->name(),
                  self->id(), idle.size());
    return {
      [this](read_atom rd, std::string str, uint64_t x, uint64_t y) {
        self->println(color, "{}[{}]: received {{'read'}}", self->name(),
                      self->id());
        // Assign the job to an idle worker.
        auto worker = idle.back();
        idle.pop_back();
        busy.push_back(worker);
        self->println(color, "{}[{}]: scheduled new work -> {} active jobs",
                      self->name(), self->id(), busy.size());
        if (idle.empty()) {
          // Cache incoming requests until a worker finishes its job.
          self->become(
            caf::keep_behavior,
            [this](finished_atom) {
              finished();
              self->unbecome();
              cache.unstash();
            },
            [this](caf::message msg) -> caf::message {
              if (cache.full())
                return caf::make_message(fail_atom_v);
              cache.stash(std::move(msg));
              return {};
            });
        }
        return self->mail(rd, std::move(str), x, y).delegate(worker);
      },
      [this](finished_atom) { finished(); },
    };
  }

  // Move the worker that sent the completion message back to the idle pool.
  void finished() {
    auto sender = self->current_sender();
    auto last = busy.end();
    auto i = std::find(busy.begin(), last, sender);
    if (i == last)
      return;
    idle.push_back(*i);
    busy.erase(i);
    self->println(color, "{}[{}]: worker finished -> {} active jobs",
                  self->name(), self->id(), busy.size());
  }

  std::vector<caf::actor> idle;
  std::vector<caf::actor> busy;
  caf::mail_cache cache;
  static constexpr const char* name = "http.coordinator";
};

// -- main ---------------------------------------------------------------------

void caf_main(caf::actor_system& sys) {
  // Shut down the actors on Ctrl+C.
  std::signal(SIGINT, [](int) { shutdown_flag = true; });
  caf::scoped_actor self{sys};
  // Spawn the client and coordinator.
  using caf::actor_from_state;
  using caf::detached;
  auto coordinator = self->spawn<detached>(actor_from_state<coordinator_state>);
  self->spawn<detached>(actor_from_state<client_state>, coordinator);
  // Wait for Ctrl+C.
  while (!shutdown_flag)
    std::this_thread::sleep_for(1s);
  sys.println(caf::term::cyan, "received CTRL+C");
  anon_send_exit(coordinator, caf::exit_reason::user_shutdown);
  // Allow a second Ctrl+C to abort while waiting for the workers.
  std::signal(SIGINT, [](int) { std::abort(); });
  sys.println(caf::term::cyan, "await HTTP workers; this may take a while "
                               "(press CTRL+C again to abort)");
  self->await_all_other_actors_done();
}

CAF_MAIN(caf::id_block::http_fuse, caf::net::middleman)
