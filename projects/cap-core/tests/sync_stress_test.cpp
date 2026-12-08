#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstdio>
#include <exception>
#include <thread>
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

/// Consumer coroutine for the scheduler-pattern stress: creates its awaiter
/// before the first condition check (the EventFlag usage contract), drains
/// the ring, and parks on the flag until stop is set. Runs on whichever
/// thread resumes it; the protocol's seq_cst operations order the handoffs.
/// @param[in,out] ring Shared SPSC ring (producer side: the test thread).
/// @param[in,out] flag Wakeup flag notified by the producer.
/// @param[in,out] stop Set by the producer after the final push.
/// @param[in,out] consumed Counts every item drained.
Task drain_consumer(cap::core::SpscRing<int, 256> &ring,
                    cap::core::EventFlag &flag, std::atomic<bool> &stop,
                    std::atomic<long> &consumed) {
  auto awaiter = flag.await(); // created before the condition check
  for (;;) {
    int value = 0;
    while (ring.try_pop(value))
      consumed.fetch_add(1, std::memory_order_relaxed);
    if (stop.load(std::memory_order_acquire))
      break;
    co_await awaiter;
  }
}
} // namespace

int main() {
  // Ring stress: one producer thread, one consumer thread, exact FIFO order,
  // no lost or duplicated items, across counter wraparound.
  for (int round = 0; round < 20; ++round) {
    cap::core::SpscRing<int, 64> ring;
    std::thread producer([&ring] {
      for (int i = 0; i < 20000; ++i)
        while (!ring.try_push(i))
          std::this_thread::yield();
    });
    std::thread consumer([&ring] {
      int expected = 0;
      int out = -1;
      while (expected < 20000) {
        if (ring.try_pop(out)) {
          assert(out == expected);
          ++expected;
        } else {
          std::this_thread::yield();
        }
      }
    });
    producer.join();
    consumer.join();
  }

  // Scheduler-pattern stress: the producer thread pushes and notifies while
  // the consumer coroutine parks, resumes cross-thread and drains. Every
  // item must be consumed exactly once and the coroutine must finish after
  // the producer's final notification.
  for (int round = 0; round < 20; ++round) {
    cap::core::SpscRing<int, 256> ring;
    cap::core::EventFlag flag;
    std::atomic<bool> stop{false};
    std::atomic<long> consumed{0};
    constexpr long total = 20000;

    auto task = drain_consumer(ring, flag, stop, consumed);
    task.handle.resume(); // runs to the first park
    std::thread producer([&] {
      for (long i = 0; i < total; ++i) {
        while (!ring.try_push(static_cast<int>(i)))
          std::this_thread::yield();
        flag.notify();
      }
      stop.store(true, std::memory_order_release);
      flag.notify(); // final wakeup covers the parked or racing consumer
    });
    producer.join();
    // The final notification (or its sticky bump) completes the consumer
    // before the producer thread returns.
    assert(consumed.load(std::memory_order_seq_cst) == total);
    assert(task.handle.promise().finished);
    task.handle.destroy();
  }

  std::printf("cap-core sync stress: all checks passed\n");
  return 0;
}
