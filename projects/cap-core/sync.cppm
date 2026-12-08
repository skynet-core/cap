module;

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

export module cap.core.sync;

/// Lock-free synchronization primitives for cap production modules, frozen by
/// ADR-0027 for the Linux PM release goal. Every shared atomic documents its
/// memory ordering and reason here in source. Tests, fixtures and benchmark
/// harnesses are exempt from the module's lock-free rule; production code is
/// not.
export namespace cap::core {

/// Fixed-capacity single-producer/single-consumer ring buffer.
///
/// One thread calls \c try_push (the producer) and one (possibly different)
/// thread calls \c try_pop (the consumer); any other sharing is outside the
/// contract and is not detected at runtime. Capacity elements are held at
/// most; the ring owns fixed storage, so no dynamic allocation or memory
/// reclamation is involved. Values move into the ring on push and move out
/// on pop; on a successful push the ring owns the moved value, and a failed
/// push leaves the value with the caller.
///
/// Ordering: the write index is stored release after the slot payload is
/// written, and the read index is stored release after the slot payload is
/// moved out and destroyed. The producer acquire-loads the read index before
/// writing a slot (so a slot is never overwritten while the consumer still
/// owns it) and the consumer acquire-loads the write index before reading a
/// slot (so a slot is never read before its payload is published). Counters
/// are monotonic \c std::size_t; unsigned wraparound keeps the occupancy
/// comparison exact.
///
/// @tparam T Element type. Must be a non-reference object type that is
///         move-constructible, move-assignable and destructible.
/// @tparam Capacity Ring capacity in elements. Must be at least 1 and a
///         power of two.
template <typename T, std::size_t Capacity>
  requires(std::is_object_v<T> && Capacity >= 1 &&
           (Capacity & (Capacity - 1)) == 0 &&
           std::is_move_constructible_v<T> &&
           std::is_move_assignable_v<T> && std::is_destructible_v<T>)
class SpscRing {
  /// Capacity must index the power-of-two mask without division.
  static_assert(Capacity >= 1 && (Capacity & (Capacity - 1)) == 0,
                "SpscRing Capacity must be a power of two >= 1");
  /// The ring's lock-free guarantee is compile-time, not platform-conditional.
  static_assert(std::atomic<std::size_t>::is_always_lock_free,
                "SpscRing indices must be lock-free");

public:
  /// Default-constructs an empty ring. No allocation occurs.
  SpscRing() noexcept = default;

  /// Copying a ring is not meaningful (atomics and owned storage are
  /// non-copyable); the type is non-copyable and non-movable by deletion.
  SpscRing(const SpscRing &) = delete;
  /// Copy assignment is deleted with the copy constructor.
  SpscRing &operator=(const SpscRing &) = delete;

  /// Destroys every element still held in the ring.
  ///
  /// @note Contract: the caller guarantees no thread is pushing or popping;
  ///       the destructor reads the counters relaxed and touches slots
  ///       directly. There is no returned value; the effect is that live
  ///       elements are destroyed exactly once.
  ~SpscRing() {
    const std::size_t first = read_.load(std::memory_order_relaxed);
    const std::size_t last = write_.load(std::memory_order_relaxed);
    for (std::size_t index = first; index != last; ++index) {
      auto *slot =
          std::launder(reinterpret_cast<T *>(&storage_[index & kMask][0]));
      slot->~T();
    }
  }

  /// Moves \p value into the ring. Callable from the producer thread only.
  /// @param[in] value Element to move into the ring. On success the ring
  ///            owns the moved value; on failure the caller retains it.
  /// @return bool \c true when the element was stored; \c false when the
  ///         ring was full (the call never blocks and never throws).
  bool try_push(T value) {
    const std::size_t write = write_.load(std::memory_order_relaxed);
    const std::size_t read = read_.load(std::memory_order_acquire);
    if (write - read == Capacity)
      return false;
    auto *slot =
        std::launder(reinterpret_cast<T *>(&storage_[write & kMask][0]));
    ::new (static_cast<void *>(slot)) T(std::move(value));
    write_.store(write + 1, std::memory_order_release);
    return true;
  }

  /// Moves the oldest element out of the ring. Callable from the consumer
  /// thread only.
  /// @param[out] out Destination; on success it holds the moved element and
  ///              its previous value is overwritten.
  /// @return bool \c true when an element was moved out and its slot
  ///         destroyed; \c false when the ring was empty (never blocks,
  ///         never throws).
  bool try_pop(T &out) {
    const std::size_t read = read_.load(std::memory_order_relaxed);
    const std::size_t write = write_.load(std::memory_order_acquire);
    if (read == write)
      return false;
    auto *slot =
        std::launder(reinterpret_cast<T *>(&storage_[read & kMask][0]));
    out = std::move(*slot);
    slot->~T();
    read_.store(read + 1, std::memory_order_release);
    return true;
  }

private:
  /// Power-of-two index mask.
  static constexpr std::size_t kMask = Capacity - 1;

  /// Producer-owned write counter; release-stored after each slot payload
  /// publication, so a consumer that acquire-loads it sees the payload.
  std::atomic<std::size_t> write_{0};

  /// Consumer-owned read counter; release-stored after each slot is moved
  /// out and destroyed, so the producer's acquire-load never overwrites a
  /// slot the consumer still owns.
  std::atomic<std::size_t> read_{0};

  /// Ring-owned element storage. \c alignas(T) plus the struct padding rule
  /// (sizeof(T) is a multiple of alignof(T)) keeps every row correctly
  /// aligned for T.
  alignas(alignof(T)) std::byte storage_[Capacity][sizeof(T)];
};

/// CAS-protected state machine over caller-defined \c uint32_t states.
///
/// Intended for action lifecycles such as pending → running →
/// succeeded/failed/cancelled. Data published before a transition is ordered
/// with consumers of that transition by the acquire-release compare-exchange:
/// a consumer that acquire-loads the state observes everything the
/// transitioning thread released before the CAS.
class AtomicState {
  /// The state representation is a plain lock-free atomic word.
  static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
                "AtomicState must be lock-free");

public:
  /// State identifier type owned by the caller's enum mapping.
  using State = std::uint32_t;

  /// Constructs the state machine in \p initial state.
  /// @param[in] initial Initial state value.
  explicit AtomicState(State initial) noexcept : state_(initial) {}

  /// Reads the current state.
  /// @return State Current state, acquire-loaded so that data published with
  ///         a preceding transition is visible.
  State load() const noexcept {
    return state_.load(std::memory_order_acquire);
  }

  /// Applies \p desired only if the current state equals \p expected.
  /// @param[in,out] expected On return, the observed current state when the
  ///                   transition failed; unchanged on success.
  /// @param[in] desired State to install on success.
  /// @return bool \c true when the transition was applied (acquire-release
  ///         ordering publishes prior writes to observers of \p desired);
  ///         \c false otherwise. Never blocks, never throws.
  bool transition(State &expected, State desired) noexcept {
    return state_.compare_exchange_strong(
        expected, desired, std::memory_order_acq_rel,
        std::memory_order_acquire);
  }

private:
  /// The protected state word; acquire-loaded by \c load, acq_rel CAS by
  /// \c transition.
  std::atomic<State> state_;
};

/// Single-slot coroutine park/unpark handoff with a consume-on-resume
/// sequence counter.
///
/// An awaiting coroutine suspends until \c notify() runs at or after the
/// awaiter was created. Notifications with no parked waiter are absorbed by
/// the sticky sequence counter: several notifications arriving while the
/// consumer runs coalesce into one pending wakeup (the scheduler pattern —
/// the queue or another condition source is authoritative; the flag only
/// says "something changed"). At most one waiter is parked at a time; two
/// concurrent parks are a contract violation — memory-safe, but the second
/// awaiter resumes immediately without a notification and no handle is lost.
///
/// Usage contract: create the awaiter (\c flag.await()) BEFORE checking the
/// condition it guards, then \c co_await the same awaiter in the consumer
/// loop. The snapshot is taken at creation, so any notification after the
/// snapshot — including one racing a condition check made before the await —
/// is observed by \c await_ready or by the park recheck. Each await cycle
/// consumes notifications up to its resume point (\c await_resume
/// re-snapshots), so one awaiter is reusable across cycles.
///
/// Race protocol (seq_cst on the increment, the slot exchange, the park CAS
/// and the park recheck, giving one total order): the parking side stores its
/// handle and rechecks the sequence; the notifying side increments the
/// sequence and exchanges the handle slot. If the exchange observes the
/// handle, the notifier resumes it and the parker's recheck sees the sequence
/// change, fails to reclaim the slot and returns true (suspends) — exactly
/// one resume. If the exchange observes no handle, the parker's recheck
/// observes the sequence change, reclaims the slot with a CAS and returns
/// false (continues synchronously) — exactly one continuation. No lost
/// wakeup, no double resume.
class EventFlag {
  /// The sequence and handle slot are pointer/word-sized atomics.
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                "EventFlag sequence must be lock-free");
  /// A parked handle is one pointer; the slot is lock-free on every supported
  /// ABI.
  static_assert(std::atomic<std::coroutine_handle<>>::is_always_lock_free,
                "EventFlag waiter slot must be lock-free");

public:
  /// Constructs a flag with sequence zero and no parked waiter.
  EventFlag() noexcept = default;

  /// Copying a flag would duplicate the parked-handle slot; deleted.
  EventFlag(const EventFlag &) = delete;
  /// Copy assignment is deleted with the copy constructor.
  EventFlag &operator=(const EventFlag &) = delete;

  /// Notify one parked waiter, or record a sticky notification for the next
  /// await cycle. Callable from any thread.
  ///
  /// @note There is no returned value. The sequence increment is seq_cst and
  ///       precedes the handle-slot exchange (seq_cst), per the class race
  ///       protocol. If a waiter was parked it is resumed on the notifying
  ///       thread; the resumed coroutine must not let exceptions escape its
  ///       body (cap rule: no unchecked exceptions across module
  ///       boundaries), otherwise this \c noexcept function terminates.
  void notify() noexcept {
    sequence_.fetch_add(1, std::memory_order_seq_cst);
    auto waiter = waiter_.exchange(nullptr, std::memory_order_seq_cst);
    if (waiter != nullptr)
      waiter.resume();
  }

  /// Awaiter object returned by \c await(); suspended by the compiler via
  /// the standard awaitable protocol. Construct it only through
  /// \c EventFlag::await.
  struct Awaiter {
    /// The flag being awaited; reference-owned, must outlive the awaiter.
    EventFlag &flag_;
    /// Sequence snapshot. The await completes when the flag's sequence
    /// differs from this value; \c await_resume re-snapshots it so the next
    /// await cycle waits only for later notifications.
    std::uint64_t seen_;

    /// Constructs an awaiter bound to \p flag with the given sequence
    /// snapshot. Called by \c EventFlag::await; not part of the supported
    /// user-facing surface.
    /// @param[in] flag Flag to await.
    /// @param[in] seen Sequence snapshot at await creation.
    Awaiter(EventFlag &flag, std::uint64_t seen) noexcept
        : flag_(flag), seen_(seen) {}

    /// Ready when the flag was notified since this awaiter was created.
    /// @return bool \c true when \c await_resume may run immediately.
    bool await_ready() const noexcept {
      return flag_.sequence_.load(std::memory_order_acquire) != seen_;
    }

    /// Parks this coroutine unless the flag is already notified since the
    /// snapshot or the single park slot is taken.
    /// @param[in] handle The suspended coroutine's handle.
    /// @return bool \c true when the coroutine parks with \p handle stored
    ///         in the slot (the next \c notify resumes it); \c false when it
    ///         continues synchronously (the notification raced the park and
    ///         the handle was reclaimed, or the single park slot was taken —
    ///         contract violation path, memory-safe and notification-free).
    /// @note Never blocks and never throws. All slot operations are seq_cst
    ///       per the class race protocol.
    bool await_suspend(std::coroutine_handle<> handle) noexcept {
      auto empty = std::coroutine_handle<>{};
      if (!flag_.waiter_.compare_exchange_strong(empty, handle,
                                                 std::memory_order_seq_cst))
        return false;
      if (flag_.sequence_.load(std::memory_order_seq_cst) != seen_) {
        auto owned = handle;
        if (flag_.waiter_.compare_exchange_strong(owned, empty,
                                                  std::memory_order_seq_cst))
          return false;
      }
      return true;
    }

    /// Completes the await and consumes the notifications up to the resume
    /// point by re-snapshotting the sequence, so the same awaiter can be
    /// co_awaited again and waits only for later notifications.
    /// @note There is no returned value.
    void await_resume() noexcept {
      seen_ = flag_.sequence_.load(std::memory_order_acquire);
    }
  };

  /// Creates an awaiter snapshotted at this call. Call it before checking
  /// the condition the awaiter guards, then co_await the returned awaiter in
  /// the consumer loop.
  /// @return Awaiter Snapshot-bound awaiter for \c co_await.
  [[nodiscard]] Awaiter await() noexcept {
    return Awaiter{*this, sequence_.load(std::memory_order_seq_cst)};
  }

private:
  /// Sticky notification counter; seq_cst on both the increment (notify) and
  /// every read (park recheck, await_ready, await snapshot) so the park and
  /// notify sides share one total order.
  std::atomic<std::uint64_t> sequence_{0};

  /// The single park slot; seq_cst exchange (notify) and CAS (park) per the
  /// class race protocol. Holds \c nullptr when no waiter is parked.
  std::atomic<std::coroutine_handle<>> waiter_{nullptr};
};

} // namespace cap::core
