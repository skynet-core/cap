#include <cassert>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <utility>

import cap.core.sync;

namespace {
/// Minimal coroutine task suspending at start and completion; test-only
/// helper following the per-file mock pattern of the cap-core suites.
struct Task {
  /// Promise recording normal completion and controlling suspension.
  struct promise_type {
    /// True once the coroutine body returned normally.
    bool finished = false;
    /// Builds the task handle for the caller.
    /// @return Task Handle to the started (suspended) frame.
    Task get_return_object() {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    /// Starts suspended so the test controls the first resume.
    /// @return std::suspend_always Always suspends at start.
    std::suspend_always initial_suspend() const noexcept { return {}; }
    /// Suspends at completion so the frame stays inspectable.
    /// @return std::suspend_always Always suspends at end.
    std::suspend_always final_suspend() const noexcept { return {}; }
    /// Records normal completion; there is no returned value.
    void return_void() noexcept { finished = true; }
    /// Test coroutines never throw; an escaping exception terminates.
    void unhandled_exception() { std::terminate(); }
  };
  /// Owning handle to the coroutine frame.
  std::coroutine_handle<promise_type> handle;
};

/// Counts live instances to verify ring destruction; test-only helper.
struct Tracked {
  /// Live-instance counter shared by all Tracked values.
  static inline int alive = 0;
  /// Payload value (-1 after a move out).
  int value = -1;

  /// Default-constructs a tracked value (counted live).
  Tracked() { ++alive; }
  /// Constructs a tracked value with payload \p v (counted live).
  /// @param[in] v Payload stored in the value.
  Tracked(int v) : value(v) { ++alive; }
  /// Move-constructs from \p other; the new instance is counted live and
  /// \p other is marked moved-out (still destructible).
  /// @param[in,out] other Source marked with value = -1.
  Tracked(Tracked &&other) noexcept : value(other.value) {
    other.value = -1;
    ++alive;
  }
  /// Move-assigns from \p other; no instance count changes.
  /// @param[in,out] other Source marked with value = -1.
  /// @return Tracked& This instance.
  Tracked &operator=(Tracked &&other) noexcept {
    value = other.value;
    other.value = -1;
    return *this;
  }
  /// Destroys the instance and updates the live counter.
  ~Tracked() { --alive; }
};

/// Awaits \p awaiter twice, counting each completed cycle; test-only
/// coroutine for the consume-on-resume contract.
/// @param[in,out] awaiter Reusable EventFlag awaiter awaited in both cycles.
/// @param[in,out] wakeups Incremented after each completed cycle.
Task two_cycles(cap::core::EventFlag::Awaiter &awaiter, int &wakeups) {
  co_await awaiter;
  ++wakeups;
  co_await awaiter;
  ++wakeups;
}
} // namespace

int main() {
  // SpscRing: empty, full, FIFO order, failed push keeps the caller value.
  {
    cap::core::SpscRing<int, 4> ring;
    int out = -1;
    assert(!ring.try_pop(out));
    for (int i = 0; i < 4; ++i)
      assert(ring.try_push(i));
    assert(!ring.try_push(99));
    int kept = 7;
    assert(!ring.try_push(kept));
    assert(kept == 7);
    for (int i = 0; i < 4; ++i) {
      assert(ring.try_pop(out));
      assert(out == i);
    }
    assert(!ring.try_pop(out));
  }

  // SpscRing: counter wraparound over many cycles with a move-only type.
  {
    Tracked::alive = 0;
    cap::core::SpscRing<Tracked, 2> ring;
    Tracked out;
    for (int round = 0; round < 1000; ++round) {
      assert(ring.try_push(Tracked{round}));
      assert(ring.try_push(Tracked{round + 1000}));
      assert(ring.try_pop(out));
      assert(out.value == round);
      assert(ring.try_pop(out));
      assert(out.value == round + 1000);
    }
    assert(Tracked::alive == 1); // only `out` stays live here
  }

  // SpscRing: the destructor destroys every still-held element exactly once.
  {
    Tracked::alive = 0;
    {
      cap::core::SpscRing<Tracked, 4> ring;
      assert(ring.try_push(Tracked{1}));
      assert(ring.try_push(Tracked{2}));
      assert(ring.try_push(Tracked{3}));
      assert(Tracked::alive == 3);
    }
    assert(Tracked::alive == 0);
  }

  // AtomicState: success, failure updates `expected`, data publication.
  {
    cap::core::AtomicState state{0};
    int published = 0;
    published = 42;
    assert(state.load() == 0);
    cap::core::AtomicState::State from = 0;
    assert(state.transition(from, 1));
    assert(state.load() == 1);
    assert(published == 42);
    cap::core::AtomicState::State observed = 0;
    assert(!state.transition(observed, 2));
    assert(observed == 1); // CAS failure reports the current state
    assert(state.load() == 1);
  }

  // EventFlag: snapshot semantics — notifies before awaiter creation are
  // stale for that awaiter; a notify after creation makes it ready.
  {
    cap::core::EventFlag flag;
    auto stale = flag.await();
    assert(!stale.await_ready());
    flag.notify();
    assert(stale.await_ready());

    cap::core::EventFlag other;
    other.notify();
    other.notify();
    auto absorbed = other.await(); // snapshot includes both notifies
    assert(!absorbed.await_ready());
    other.notify();
    assert(absorbed.await_ready());
  }

  // EventFlag: park, notify-resume, consume-on-resume across two cycles.
  {
    cap::core::EventFlag flag;
    auto awaiter = flag.await();
    int wakeups = 0;
    auto task = two_cycles(awaiter, wakeups);
    task.handle.resume(); // runs to the first co_await and parks
    assert(wakeups == 0);
    flag.notify(); // resumes cycle 1 synchronously inside notify
    assert(wakeups == 1);
    assert(!task.handle.promise().finished);
    flag.notify(); // cycle 2 needed a fresh notification (consume-on-resume)
    assert(wakeups == 2);
    assert(task.handle.promise().finished);
    task.handle.destroy();
  }

  std::printf("cap-core sync: all checks passed\n");
  return 0;
}
