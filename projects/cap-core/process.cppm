// cap-core process execution contract (M0/T02; awaitable G1 addition).
// argv is executed directly via exec; never shell-expanded. See CONTRACTS.md.
//
// shortcut: POSIX-only adapter (Linux stage-0); descendant termination via
// process-group kill is implemented for the awaitable contract (G1); the
// synchronous run() keeps its M0 direct-child semantics.
//
// shortcut: run_async drives completion on a per-operation detached waiter
// thread (G1); the G3 scheduler replaces it with shared execution.
module;

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

export module cap.core.process;

import cap.core.diagnostic;
import cap.core.stop_token;
import cap.core.sync;

namespace cap::core {

export struct ProcessSpec {
  std::vector<std::string> argv;          // argv[0] = program; no shell
  std::string cwd;                        // empty = inherit
  std::vector<std::string> env_allowlist; // empty = empty environment
  std::vector<std::byte> stdin_bytes;     // written to child stdin, then closed
  std::chrono::milliseconds timeout{0};   // zero = no timeout
};

export struct ProcessResult {
  int exit_code = -1; // negative when terminated by signal (-signum)
  std::string stdout_text;
  std::string stderr_text;
  bool timed_out = false;
  /// True when a stop request terminated the child's process group before
  /// natural or timeout termination (additive G1 contract flag; always
  /// false for synchronous runs).
  bool cancelled = false;
};

export class IProcessRunner {
public:
  virtual ~IProcessRunner() = default;
  // Infrastructure and known exec failures return diagnostics; child exit
  // outcomes return results.
  virtual Result<ProcessResult> run(const ProcessSpec &spec) const = 0;
};

namespace detail {
struct AsyncSession;
} // namespace detail

/// Single-use awaitable yielding the result of one \c run_async operation.
///
/// Completes when the child finishes, is reaped and its output is captured,
/// or when setup failed (immediate diagnostic). The awaiting coroutine may
/// be resumed on the operation's waiter thread; callers must not touch the
/// awaiting coroutine's state until it completes. One awaiter awaits one
/// operation exactly once.
export class AsyncRunAwaiter {
public:
  /// Ready when the operation already completed.
  /// @return bool \c true when \c await_resume may run immediately.
  bool await_ready() const noexcept;

  /// Suspends the coroutine until completion unless the operation already
  /// finished or a notification raced the park (then continues
  /// synchronously).
  /// @param[in] handle The suspended coroutine's handle.
  /// @return bool \c true when the coroutine parks (completion resumes it);
  ///         \c false when it continues synchronously with the result ready.
  /// @note Never blocks and never throws.
  bool await_suspend(std::coroutine_handle<> handle) noexcept;

  /// Completes the await and yields the operation result.
  /// @return Result<ProcessResult> The moved-out result; the awaiter is
  ///         spent afterwards (single use).
  /// @note Never blocks and never throws.
  Result<ProcessResult> await_resume() noexcept;

private:
  /// Owning reference to the operation session; created by runners.
  std::shared_ptr<detail::AsyncSession> session_;

  AsyncRunAwaiter() = default;

  friend class LocalProcessRunner;
};

/// Asynchronous process execution contract (G1, see CONTRACTS.md).
///
/// \c run_async starts the child immediately and returns an awaitable that
/// yields the operation result; completion waiting never blocks scheduler or
/// worker threads. The \c StopToken is observed by reference: the caller
/// guarantees it outlives the operation (the awaitable completes or is
/// destroyed before the token).
export class IAsyncProcessRunner {
public:
  virtual ~IAsyncProcessRunner() = default;
  /// Starts \p spec as a new process group and returns its awaitable.
  /// Validation, infrastructure and exec failures surface as the awaitable's
  /// diagnostic result, never as an exception or a failed start.
  /// @param[in] spec Process request; copied before the call returns.
  /// @param[in] stop Cancellation token; must outlive the operation.
  /// @return AsyncRunAwaiter Single-use awaitable for the operation.
  virtual AsyncRunAwaiter run_async(const ProcessSpec &spec,
                                    const StopToken &stop) const = 0;
};

export class LocalProcessRunner final : public IProcessRunner,
                                        public IAsyncProcessRunner {
public:
  /// Runs the borrowed spec without modifying it; it must remain valid for the
  /// duration of the call. Child exit, signal, and timeout outcomes produce a
  /// result; invalid input, infrastructure failures, and known exec failures
  /// produce diagnostics. Descriptor isolation failure is reported and
  /// prevents exec rather than running without isolation.
  /// Allocation and length errors may escape as exceptions.
  Result<ProcessResult> run(const ProcessSpec &spec) const override;

  /// Starts the borrowed spec (copied immediately) in its own process group
  /// and returns the operation awaitable. Timeout or stop terminates the
  /// whole group, then reaps the direct child; stop sets the additive
  /// \c cancelled result flag. Validation, infrastructure and exec failures
  /// surface through the awaitable's diagnostic result.
  /// @param[in] spec Process request; copied before returning.
  /// @param[in] stop Cancellation token; must outlive the operation.
  /// @return AsyncRunAwaiter Single-use awaitable for the operation.
  /// @note Allocation failures may escape as \c std::bad_alloc while the
  ///       request is copied and registered.
  AsyncRunAwaiter run_async(const ProcessSpec &spec,
                            const StopToken &stop) const override;

private:
  /// Builds an awaiter around \p session; runner-internal factory.
  /// @param[in] session Operation session; ownership moves into the awaiter.
  /// @return AsyncRunAwaiter Awaiter bound to \p session.
  static AsyncRunAwaiter make_awaiter(std::shared_ptr<detail::AsyncSession> session);
};

namespace detail {

// Build the child execve environment from the ambient environment filtered by
// the allowlist before fork so gcov can record the filtering logic.
inline std::vector<char *>
build_envp(const std::vector<std::string> &allowlist) {
  std::vector<char *> envp;
  if (allowlist.empty())
    return envp;
  char **env = ::environ;
  for (; env != nullptr && *env != nullptr; ++env) {
    char *entry = *env;
    const char *eq = std::strchr(entry, '=');
    if (eq == nullptr)
      continue;
    const std::string_view name(entry, static_cast<std::size_t>(eq - entry));
    for (const auto &wanted : allowlist) {
      if (wanted == name) {
        envp.push_back(entry);
        break;
      }
    }
  }
  return envp;
}

inline void report_exec_error(int fd, int error) {
  ssize_t written;
  do {
    written = ::write(fd, &error, sizeof error);
  } while (written < 0 && errno == EINTR);
}

// ---------------------------------------------------------------------------
// Shared execution helpers: the synchronous run() and the asynchronous
// run_async() use the same validation, exec preparation, child creation and
// buffered-output snapshot logic (CONTRACTS.md, G1 awaitable contract).
// ---------------------------------------------------------------------------

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Human-readable detail.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
inline Result<T> process_diagnostic(ErrorCode code, std::string message) {
  Diagnostic d;
  d.code = code;
  d.message = std::move(message);
  return std::unexpected<Diagnostic>(std::move(d));
}

/// Builds a failed status carrying one diagnostic.
/// @param[in] code Diagnostic error code.
/// @param[in] message Human-readable detail.
/// @return Status Failed status carrying the diagnostic.
inline Status make_status_diagnostic(ErrorCode code, std::string message) {
  Diagnostic d;
  d.code = code;
  d.message = std::move(message);
  return std::unexpected<Diagnostic>(std::move(d));
}

/// Maps a child exec-failure report to its diagnostic; shared by both
/// runners so the encoding stays identical.
/// @param[in] program argv[0] of the failed request.
/// @param[in] exec_errno Reported child errno (negative: close_range
///            failure inside the child).
/// @return Result<ProcessResult> The mapped diagnostic result.
inline Result<ProcessResult> exec_failure_diagnostic(const std::string &program,
                                                     int exec_errno) {
  if (exec_errno < 0)
    return process_diagnostic<ProcessResult>(
        ErrorCode::unsupported_capability,
        std::string("close_range: ") + std::strerror(-exec_errno));
  Diagnostic d;
  d.code = exec_errno == ENOENT   ? ErrorCode::missing_resource
           : exec_errno == EACCES ? ErrorCode::unsupported_capability
                                  : ErrorCode::internal;
  d.message = program + ": exec failed: " + std::strerror(exec_errno);
  return std::unexpected<Diagnostic>(std::move(d));
}

/// Owned argv/environment copy plus the pointers prepared for execve.
struct PreparedExec {
  /// Owned argv copy; argv_ptrs points into it and must not outlive it.
  std::vector<std::string> argv;
  /// NUL-terminated argv pointer array for execve.
  std::vector<char *> argv_ptrs;
  /// NUL-terminated environment built from the allowlist.
  std::vector<char *> envp;
  /// execve program path (argv[0]).
  const char *executable = nullptr;
  /// chdir target, or nullptr to inherit.
  const char *cwd = nullptr;
};

/// Validates and prepares the exec request into \p prepared (shared by both
/// runners; \p prepared must outlive the fork that consumes it).
/// @param[in] spec Process request.
/// @param[out] prepared Populated preparation on success.
/// @return Status Success, or invalid_input for empty argv or embedded NUL
///         bytes in argv or cwd.
inline Status prepare_exec(const ProcessSpec &spec, PreparedExec &prepared) {
  if (spec.argv.empty())
    return make_status_diagnostic(ErrorCode::invalid_input, "empty argv");
  for (const auto &arg : spec.argv)
    if (arg.find('\0') != std::string::npos)
      return make_status_diagnostic(ErrorCode::invalid_input, "NUL in argv");
  if (spec.cwd.find('\0') != std::string::npos)
    return make_status_diagnostic(ErrorCode::invalid_input, "NUL in cwd");
  prepared.argv = spec.argv;
  prepared.argv_ptrs.reserve(prepared.argv.size() + 1);
  for (auto &arg : prepared.argv)
    prepared.argv_ptrs.push_back(arg.data());
  prepared.argv_ptrs.push_back(nullptr);
  prepared.envp = build_envp(spec.env_allowlist);
  prepared.envp.push_back(nullptr);
  prepared.executable = prepared.argv[0].c_str();
  prepared.cwd = spec.cwd.empty() ? nullptr : spec.cwd.c_str();
  return {};
}

/// The four pipe/socket pairs used by both execution modes.
struct PipeSet {
  int out[2] = {-1, -1};      ///< child stdout to parent.
  int err[2] = {-1, -1};      ///< child stderr to parent.
  int in[2] = {-1, -1};       ///< parent to child stdin.
  int exec_err[2] = {-1, -1}; ///< child exec-failure errno report.

  /// Closes every descriptor still open and resets them to -1.
  void close_all() {
    for (int *pair : {out, err, in, exec_err}) {
      for (int i = 0; i < 2; ++i) {
        if (pair[i] >= 0)
          ::close(pair[i]);
        pair[i] = -1;
      }
    }
  }
};

/// Creates the pipe/socket pairs and rejects closed parent stdio.
/// @return Result<PipeSet> The pipes, or transient_io diagnostics.
inline Result<PipeSet> create_pipes() {
  PipeSet pipes;
  if (::pipe2(pipes.out, O_CLOEXEC) < 0 || ::pipe2(pipes.err, O_CLOEXEC) < 0 ||
      ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pipes.in) < 0 ||
      ::pipe2(pipes.exec_err, O_CLOEXEC) < 0) {
    const int error = errno;
    pipes.close_all();
    return process_diagnostic<PipeSet>(ErrorCode::transient_io,
                                       std::string("pipe: ") +
                                           std::strerror(error));
  }
  for (const int *pair : {pipes.out, pipes.err, pipes.in, pipes.exec_err}) {
    if (pair[0] < 3 || pair[1] < 3) {
      pipes.close_all();
      return process_diagnostic<PipeSet>(ErrorCode::transient_io,
                                         "parent stdio is closed");
    }
  }
  return pipes;
}

/// Forks the child and performs the documented child-side preparation.
/// @param[in] prepared Validated request; its pointers must outlive the call.
/// @param[in] pipes Pipe pairs; the child closes its unneeded halves.
/// @param[in] own_group True: the child becomes a session and process-group
///            leader before exec so the parent can terminate the whole
///            group. A setsid failure exits with the documented plain code
///            128.
/// @return pid_t Child pid, or -1 with errno set.
inline pid_t fork_child(const PreparedExec &prepared, PipeSet &pipes,
                        bool own_group) {
  const pid_t pid = ::fork();
  if (pid < 0)
    return pid;
  if (pid == 0) { // child
    ::close(pipes.out[0]);
    ::close(pipes.err[0]);
    ::close(pipes.in[1]);
    ::close(pipes.exec_err[0]); // keep the write end for the report
    if (::dup2(pipes.out[1], STDOUT_FILENO) < 0 ||
        ::dup2(pipes.err[1], STDERR_FILENO) < 0 ||
        ::dup2(pipes.in[0], STDIN_FILENO) < 0)
      _exit(125);
    ::close(pipes.out[1]);
    ::close(pipes.err[1]);
    ::close(pipes.in[0]);
    if (prepared.cwd != nullptr && ::chdir(prepared.cwd) < 0)
      _exit(126); // reported as plain exit 126; documented
    if (own_group && ::setsid() < 0)
      _exit(128); // setsid failure; documented plain exit code
    // Mark inherited descriptors close-on-exec; failure must prevent exec.
    if (::close_range(3u, UINT_MAX, CLOSE_RANGE_CLOEXEC) < 0) {
      report_exec_error(pipes.exec_err[1], -errno);
      _exit(125);
    }
    ::execve(prepared.executable, prepared.argv_ptrs.data(),
             prepared.envp.data());
    report_exec_error(pipes.exec_err[1], errno);
    _exit(127);
  }
  return pid;
}

/// Best-effort SIGKILL to the child's process group (child is the leader
/// when started with own_group). ESRCH (already gone) is not an error.
/// @param[in] pid Child pid, used as the group id.
inline void kill_group(pid_t pid) { ::kill(-pid, SIGKILL); }

/// Snapshots bytes buffered in a pipe without waiting for descendants.
/// @param[in] fd Read end; negative is a no-op.
/// @param[in,out] output Appended captured bytes.
/// @return Status Success, or transient_io on ioctl/read failure.
inline Status snapshot_buffered(int fd, std::string &output) {
  if (fd < 0)
    return {};
  int available = 0;
  if (::ioctl(fd, FIONREAD, &available) < 0)
    return make_status_diagnostic(ErrorCode::transient_io,
                                  std::string("ioctl: ") + std::strerror(errno));
  char buffer[16384];
  while (available > 0) {
    const auto amount =
        std::min(static_cast<std::size_t>(available), sizeof buffer);
    const ssize_t n = ::read(fd, buffer, amount);
    if (n > 0) {
      output.append(buffer, static_cast<std::size_t>(n));
      available -= static_cast<int>(n);
    } else if (n < 0 && errno == EINTR)
      continue;
    else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
      return make_status_diagnostic(ErrorCode::transient_io,
                                    std::string("read: ") + std::strerror(errno));
    else
      break;
  }
  return {};
}

/// Stop-observation interval of the async waiter (milliseconds). Bounds
/// stop latency together with the group kill; documented contract value.
inline constexpr int kStopPollMs = 20;

/// One in-flight asynchronous process operation.
///
/// Owned through the shared_ptr held by the runner factory, the waiter
/// thread and the awaiter. The waiter thread exclusively touches the stream
/// buffers and stdin offset. Completion is published as result followed by
/// completed (release) and then flag.notify(); the awaiter consumes the
/// handoff through the lock-free EventFlag protocol.
struct AsyncSession {
  /// Owned copy of the request (argv[0] feeds exec-failure messages).
  ProcessSpec spec;
  /// Borrowed cancellation token; the caller guarantees it outlives the operation.
  const StopToken *stop = nullptr;
  /// Direct child pid; also its process group id (own_group children).
  pid_t pid = -1;
  /// Exit-notification descriptor for the child, or -1.
  int pidfd = -1;
  /// Event-loop descriptor, or -1.
  int epoll_fd = -1;
  /// One-shot timeout descriptor, or -1 without timeout.
  int timer_fd = -1;
  /// Stream pipes.
  PipeSet pipes;
  /// True once \c result holds the final outcome.
  std::atomic<bool> completed{false};
  /// Final outcome; written before \c completed.
  Result<ProcessResult> result;
  /// Completion handoff (lock-free park/unpark).
  cap::core::EventFlag flag;
  /// Set when the timer expired and the group was killed.
  std::atomic<bool> timed_out{false};
  /// Set when a stop request killed the group.
  std::atomic<bool> cancelled{false};
  /// Guard against repeated stop kills.
  std::atomic<bool> stop_sent{false};
  /// Set when an infrastructure failure must override the captured result.
  std::atomic<bool> infra_failure{false};
  /// Infrastructure failure detail (waiter thread only).
  std::string infra_message;
  /// Bytes of spec.stdin_bytes already sent (waiter thread only).
  std::size_t stdin_offset = 0;
  /// Captured stdout (waiter thread only).
  std::string stdout_text;
  /// Captured stderr (waiter thread only).
  std::string stderr_text;
  /// Start time of the operation.
  std::chrono::steady_clock::time_point start;

  /// Waiter-thread body: pumps streams until the child exits, then reaps,
  /// snapshots, publishes and notifies. Never throws.
  void run_waiter() noexcept;

  /// Reaps nothing itself: builds and publishes the final outcome from the
  /// waitpid \p status of the already-reaped direct child.
  /// @param[in] status waitpid status of the direct child.
  void finalize(int status) noexcept;

  /// Closes every descriptor owned by the session and resets them to -1.
  void close_all() noexcept;

  /// Publishes an infrastructure failure: kills the group, reaps the child
  /// and finalizes with a transient_io diagnostic.
  /// @param[in] message Failure detail for the diagnostic.
  void fail_infra(const std::string &message) noexcept;
};

/// Closes every owned descriptor.
inline void AsyncSession::close_all() noexcept {
  pipes.close_all();
  if (pidfd >= 0) {
    ::close(pidfd);
    pidfd = -1;
  }
  if (timer_fd >= 0) {
    ::close(timer_fd);
    timer_fd = -1;
  }
  if (epoll_fd >= 0) {
    ::close(epoll_fd);
    epoll_fd = -1;
  }
}

/// Kills the group, reaps the direct child and publishes the failure.
inline void AsyncSession::fail_infra(const std::string &message) noexcept {
  kill_group(pid);
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  (void)waited;
  infra_failure.store(true, std::memory_order_release);
  infra_message = message;
  finalize(0);
}

/// Builds and publishes the final outcome; called once by the waiter after
/// the direct child was reaped.
inline void AsyncSession::finalize(int status) noexcept {
  const Status snap_out = snapshot_buffered(pipes.out[0], stdout_text);
  const Status snap_err = snapshot_buffered(pipes.err[0], stderr_text);
  int exec_errno = 0;
  ssize_t exec_err_read = 0;
  if (pipes.exec_err[0] >= 0) {
    do {
      exec_err_read = ::read(pipes.exec_err[0], &exec_errno, sizeof exec_errno);
    } while (exec_err_read < 0 && errno == EINTR);
  }
  close_all();
  if (infra_failure.load(std::memory_order_acquire)) {
    result = process_diagnostic<ProcessResult>(ErrorCode::transient_io,
                                               infra_message);
  } else if (snap_out && snap_err) {
    if (exec_err_read == static_cast<ssize_t>(sizeof exec_errno)) {
      result = exec_failure_diagnostic(spec.argv[0], exec_errno);
    } else {
      ProcessResult captured;
      captured.stdout_text = std::move(stdout_text);
      captured.stderr_text = std::move(stderr_text);
      captured.timed_out = timed_out.load(std::memory_order_acquire);
      captured.cancelled = cancelled.load(std::memory_order_acquire);
      if (WIFEXITED(status))
        captured.exit_code = WEXITSTATUS(status);
      else if (WIFSIGNALED(status))
        captured.exit_code = -WTERMSIG(status);
      result = captured;
    }
  } else {
    result = process_diagnostic<ProcessResult>(
        ErrorCode::transient_io, "output snapshot failed");
  }
  completed.store(true, std::memory_order_release);
  flag.notify();
}

/// Waiter-thread body: non-blocking event pump until the child exits, then
/// reap, finalize and publish. Never throws; infrastructure failures are
/// published as diagnostic results.
inline void AsyncSession::run_waiter() noexcept {
  constexpr int kMaxEvents = 8;
  struct epoll_event events[kMaxEvents];
  bool child_exited = false;
  while (!child_exited) {
    const int ready = ::epoll_wait(epoll_fd, events, kMaxEvents, kStopPollMs);
    if (ready < 0 && errno != EINTR) {
      fail_infra(std::string("epoll_wait: ") + std::strerror(errno));
      return;
    }
    for (int i = 0; i < ready; ++i) {
      const int fd = events[i].data.fd;
      if (fd == pidfd) {
        child_exited = true;
        break;
      }
      if (timer_fd >= 0 && fd == timer_fd) {
        uint64_t expirations = 0;
        ssize_t drained;
        do {
          drained = ::read(timer_fd, &expirations, sizeof expirations);
        } while (drained < 0 && errno == EINTR);
        (void)drained;
        timed_out.store(true, std::memory_order_release);
        kill_group(pid);
        continue;
      }
      if (fd == pipes.out[0] || fd == pipes.err[0]) {
        const bool is_out = fd == pipes.out[0];
        std::string &output = is_out ? stdout_text : stderr_text;
        char buffer[16384];
        bool eof = false;
        bool hard = false;
        for (;;) {
          const ssize_t n = ::read(fd, buffer, sizeof buffer);
          if (n > 0) {
            output.append(buffer, static_cast<std::size_t>(n));
            continue;
          }
          if (n < 0 && errno == EINTR)
            continue;
          if (n == 0)
            eof = true;
          else if (errno != EAGAIN && errno != EWOULDBLOCK)
            hard = true;
          break;
        }
        if (hard) {
          fail_infra(std::string("read: ") + std::strerror(errno));
          return;
        }
        if (eof) {
          ::close(fd);
          if (is_out)
            pipes.out[0] = -1;
          else
            pipes.err[0] = -1;
        }
        continue;
      }
      if (pipes.in[1] >= 0 && fd == pipes.in[1]) {
        const ssize_t n =
            ::send(pipes.in[1],
                   spec.stdin_bytes.data() + stdin_offset,
                   spec.stdin_bytes.size() - stdin_offset, MSG_NOSIGNAL);
        if (n > 0)
          stdin_offset += static_cast<std::size_t>(n);
        else if (n < 0 && errno != EINTR && errno != EAGAIN &&
                 errno != EWOULDBLOCK && errno != EPIPE &&
                 errno != ECONNRESET) {
          fail_infra(std::string("send: ") + std::strerror(errno));
          return;
        }
        if (stdin_offset >= spec.stdin_bytes.size()) {
          ::close(pipes.in[1]);
          pipes.in[1] = -1;
        }
      }
    }
    if (stop != nullptr && stop->is_stop_requested() &&
        !stop_sent.exchange(true, std::memory_order_acq_rel)) {
      cancelled.store(true, std::memory_order_release);
      if (!child_exited)
        kill_group(pid);
    }
  }
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  (void)waited;
  finalize(status);
}

} // namespace detail

Result<ProcessResult> LocalProcessRunner::run(const ProcessSpec &spec) const {
  const auto start = std::chrono::steady_clock::now();
  detail::PreparedExec prepared;
  if (const auto validated = detail::prepare_exec(spec, prepared); !validated)
    return std::unexpected<Diagnostic>(validated.error());

  auto pipes_result = detail::create_pipes();
  if (!pipes_result)
    return std::unexpected<Diagnostic>(pipes_result.error());
  detail::PipeSet pipes = std::move(*pipes_result);

  const pid_t pid = detail::fork_child(prepared, pipes, false);
  if (pid < 0) {
    const int error = errno;
    pipes.close_all();
    return detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io, std::string("fork: ") + std::strerror(error));
  }
  // parent
  ::close(pipes.out[1]);
  pipes.out[1] = -1;
  ::close(pipes.err[1]);
  pipes.err[1] = -1;
  ::close(pipes.in[0]);
  pipes.in[0] = -1;
  ::close(pipes.exec_err[1]);
  pipes.exec_err[1] = -1;

  const auto fail = [&](const char *operation, int error,
                        bool terminate) -> Result<ProcessResult> {
    if (terminate) {
      ::kill(pid, SIGKILL);
      pid_t waited;
      do {
        waited = ::waitpid(pid, nullptr, 0);
      } while (waited < 0 && errno == EINTR);
    }
    pipes.close_all();
    return detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io,
        std::string(operation) + ": " + std::strerror(error));
  };
  for (int fd : {pipes.out[0], pipes.err[0], pipes.in[1], pipes.exec_err[0]}) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
      return fail("fcntl", errno, true);
  }
  if (spec.stdin_bytes.empty()) {
    ::close(pipes.in[1]);
    pipes.in[1] = -1;
  }

  ProcessResult result;
  int status = 0;
  std::size_t offset = 0;
  for (;;) {
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid)
      break;
    if (w < 0 && errno != EINTR)
      return fail("waitpid", errno, false);
    const auto now = std::chrono::steady_clock::now();
    if (spec.timeout.count() > 0 && now - start >= spec.timeout) {
      result.timed_out = true;
      ::kill(pid, SIGKILL);
      pid_t waited;
      do {
        waited = ::waitpid(pid, &status, 0);
      } while (waited < 0 && errno == EINTR);
      if (waited < 0)
        return fail("waitpid", errno, false);
      break;
    }
    // Periodically check waitpid even if descendants keep the streams open.
    int delay = 50;
    if (spec.timeout.count() > 0) {
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
                                 spec.timeout - (now - start))
                                 .count();
      if (remaining < delay)
        delay = static_cast<int>(remaining);
    }
    pollfd fds[] = {{pipes.in[1], POLLOUT, 0},
                    {pipes.out[0], POLLIN, 0},
                    {pipes.err[0], POLLIN, 0}};
    if (::poll(fds, 3, delay) < 0) {
      if (errno == EINTR)
        continue;
      return fail("poll", errno, true);
    }
    if (pipes.in[1] >= 0 && fds[0].revents) {
      const ssize_t n = ::send(pipes.in[1], spec.stdin_bytes.data() + offset,
                               spec.stdin_bytes.size() - offset, MSG_NOSIGNAL);
      if (n > 0)
        offset += static_cast<std::size_t>(n);
      else if (n < 0 && errno != EINTR && errno != EAGAIN &&
               errno != EWOULDBLOCK) {
        if (errno != EPIPE && errno != ECONNRESET)
          return fail("send", errno, true);
        ::close(pipes.in[1]);
        pipes.in[1] = -1;
      }
      if (offset == spec.stdin_bytes.size()) {
        ::close(pipes.in[1]);
        pipes.in[1] = -1;
      }
    }
    for (int i = 1; i < 3; ++i) {
      if (!fds[i].revents)
        continue;
      int &fd = i == 1 ? pipes.out[0] : pipes.err[0];
      std::string &output = i == 1 ? result.stdout_text : result.stderr_text;
      char buffer[16384];
      const ssize_t n = ::read(fd, buffer, sizeof buffer);
      if (n > 0)
        output.append(buffer, static_cast<std::size_t>(n));
      else if (n == 0) {
        ::close(fd);
        fd = -1;
      } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
        return fail("read", errno, true);
    }
  }
  // Snapshot each pipe's buffered bytes: descendants may retain or write it.
  if (const Status snap_out =
          detail::snapshot_buffered(pipes.out[0], result.stdout_text);
      !snap_out)
    return std::unexpected<Diagnostic>(snap_out.error());
  if (const Status snap_err =
          detail::snapshot_buffered(pipes.err[0], result.stderr_text);
      !snap_err)
    return std::unexpected<Diagnostic>(snap_err.error());
  int exec_errno = 0;
  ssize_t exec_err_read;
  do {
    exec_err_read = ::read(pipes.exec_err[0], &exec_errno, sizeof exec_errno);
  } while (exec_err_read < 0 && errno == EINTR);
  if (exec_err_read < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
    return fail("read", errno, false);
  pipes.close_all();
  if (exec_err_read == static_cast<ssize_t>(sizeof exec_errno))
    return detail::exec_failure_diagnostic(spec.argv[0], exec_errno);
  if (WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    result.exit_code = -WTERMSIG(status);
  }
  return result;
}

AsyncRunAwaiter LocalProcessRunner::make_awaiter(
    std::shared_ptr<detail::AsyncSession> session) {
  AsyncRunAwaiter awaiter;
  awaiter.session_ = std::move(session);
  return awaiter;
}

AsyncRunAwaiter LocalProcessRunner::run_async(const ProcessSpec &spec,
                                              const StopToken &stop) const {
  using detail::AsyncSession;
  auto session = std::make_shared<AsyncSession>();
  session->spec = spec;
  session->stop = &stop;
  session->start = std::chrono::steady_clock::now();

  // Post-fork abort: kill the group, reap the direct child, close everything.
  auto abort_child = [&session]() {
    detail::kill_group(session->pid);
    int ignored = 0;
    pid_t waited;
    do {
      waited = ::waitpid(session->pid, &ignored, 0);
    } while (waited < 0 && errno == EINTR);
    (void)waited;
    session->close_all();
  };

  detail::PreparedExec prepared;
  if (const auto validated = detail::prepare_exec(spec, prepared); !validated) {
    session->result = std::unexpected<Diagnostic>(validated.error());
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  auto pipes_result = detail::create_pipes();
  if (!pipes_result) {
    session->result = std::unexpected<Diagnostic>(pipes_result.error());
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  session->pipes = std::move(*pipes_result);

  const pid_t pid = detail::fork_child(prepared, session->pipes, true);
  if (pid < 0) {
    const int error = errno;
    session->pipes.close_all();
    session->result = detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io, std::string("fork: ") + std::strerror(error));
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  session->pid = pid;
  ::close(session->pipes.out[1]);
  session->pipes.out[1] = -1;
  ::close(session->pipes.err[1]);
  session->pipes.err[1] = -1;
  ::close(session->pipes.in[0]);
  session->pipes.in[0] = -1;
  ::close(session->pipes.exec_err[1]);
  session->pipes.exec_err[1] = -1;

  for (int fd : {session->pipes.out[0], session->pipes.err[0],
                 session->pipes.in[1], session->pipes.exec_err[0]}) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
      const int error = errno;
      abort_child();
      session->result = detail::process_diagnostic<ProcessResult>(
          ErrorCode::transient_io,
          std::string("fcntl: ") + std::strerror(error));
      session->completed.store(true, std::memory_order_release);
      return make_awaiter(std::move(session));
    }
  }
  if (session->pipes.in[1] >= 0 && spec.stdin_bytes.empty()) {
    ::close(session->pipes.in[1]);
    session->pipes.in[1] = -1;
  }

  const long pidfd_value = ::syscall(SYS_pidfd_open, pid, 0);
  if (pidfd_value < 0) {
    const int error = errno;
    abort_child();
    session->result =
        error == ENOSYS
            ? detail::process_diagnostic<ProcessResult>(
                  ErrorCode::unsupported_capability, "pidfd_open: unsupported")
            : detail::process_diagnostic<ProcessResult>(
                  ErrorCode::transient_io,
                  std::string("pidfd_open: ") + std::strerror(error));
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  session->pidfd = static_cast<int>(pidfd_value);

  session->epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
  if (session->epoll_fd < 0) {
    const int error = errno;
    abort_child();
    session->result = detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io,
        std::string("epoll_create1: ") + std::strerror(error));
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  const auto add_fd = [session](int fd, uint32_t epoll_events) {
    struct epoll_event event {};
    event.events = epoll_events;
    event.data.fd = fd;
    return ::epoll_ctl(session->epoll_fd, EPOLL_CTL_ADD, fd, &event) == 0;
  };
  if (!add_fd(session->pidfd, EPOLLIN) ||
      !add_fd(session->pipes.out[0], EPOLLIN) ||
      !add_fd(session->pipes.err[0], EPOLLIN) ||
      (session->pipes.in[1] >= 0 &&
       !add_fd(session->pipes.in[1], EPOLLOUT))) {
    const int error = errno;
    abort_child();
    session->result = detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io,
        std::string("epoll_ctl: ") + std::strerror(error));
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }

  if (spec.timeout.count() > 0) {
    session->timer_fd =
        ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (session->timer_fd < 0) {
      const int error = errno;
      abort_child();
      session->result = detail::process_diagnostic<ProcessResult>(
          ErrorCode::transient_io,
          std::string("timerfd_create: ") + std::strerror(error));
      session->completed.store(true, std::memory_order_release);
      return make_awaiter(std::move(session));
    }
    const auto milliseconds = spec.timeout.count();
    struct ::itimerspec arm {};
    arm.it_value.tv_sec = milliseconds / 1000;
    arm.it_value.tv_nsec = static_cast<long>((milliseconds % 1000) * 1000000);
    if (::timerfd_settime(session->timer_fd, 0, &arm, nullptr) < 0 ||
        !add_fd(session->timer_fd, EPOLLIN)) {
      const int error = errno;
      abort_child();
      session->result = detail::process_diagnostic<ProcessResult>(
          ErrorCode::transient_io,
          std::string("timerfd: ") + std::strerror(error));
      session->completed.store(true, std::memory_order_release);
      return make_awaiter(std::move(session));
    }
  }

  try {
    std::thread([session] { session->run_waiter(); }).detach();
  } catch (const std::system_error &e) {
    abort_child();
    session->result = detail::process_diagnostic<ProcessResult>(
        ErrorCode::transient_io, std::string("thread: ") + e.what());
    session->completed.store(true, std::memory_order_release);
    return make_awaiter(std::move(session));
  }
  return make_awaiter(std::move(session));
}

bool AsyncRunAwaiter::await_ready() const noexcept {
  return session_ != nullptr &&
         session_->completed.load(std::memory_order_acquire);
}

bool AsyncRunAwaiter::await_suspend(std::coroutine_handle<> handle) noexcept {
  if (session_ == nullptr ||
      session_->completed.load(std::memory_order_acquire))
    return false; // invalid awaiter (outside contract) or already completed
  auto wake = session_->flag.await(); // snapshot before parking
  return wake.await_suspend(handle);  // true = park; false = continue
}

Result<ProcessResult> AsyncRunAwaiter::await_resume() noexcept {
  if (session_ == nullptr)
    return detail::process_diagnostic<ProcessResult>(
        ErrorCode::internal, "invalid awaiter");
  return std::move(session_->result);
}

} // namespace cap::core
