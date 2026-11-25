#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

import cap.build.actions;
import cap.core.diagnostic;
import cap.core.filesystem;
import cap.compdb;

namespace {
/// Creates a diagnostic for a simulated adapter failure.
/// @param[in] code cap::core::ErrorCode — Failure category.
/// @return cap::core::Diagnostic — Diagnostic with a distinctive message.
/// @throws std::bad_alloc — If message allocation fails.
/// @throws std::length_error — If the message exceeds its maximum size.
auto fault(cap::core::ErrorCode code) -> cap::core::Diagnostic {
  cap::core::Diagnostic result;
  result.code = code;
  result.message = "adapter fault";
  return result;
}

/// Records publication calls and supplies configurable adapter results.
struct Recording final : cap::core::IFileSystem {
  /// int — Number of reads requested.
  mutable int reads = 0;
  /// int — Number of writes requested.
  mutable int writes = 0;
  /// std::string — Most recently requested read path.
  mutable std::string read_path;
  /// std::string — Most recently requested write path.
  mutable std::string write_path;
  /// std::vector<std::byte> — Bytes returned by reads or captured from writes.
  mutable std::vector<std::byte> data;
  /// cap::core::ErrorCode — Diagnostic code for a failed read.
  cap::core::ErrorCode read_error = cap::core::ErrorCode::missing_resource;
  /// bool — Whether reads return data instead of a diagnostic.
  bool read_ok = false;
  /// bool — Whether writes return a diagnostic.
  bool write_error = false;

  /// Records a read and returns configured bytes or a diagnostic.
  /// @param[in] path const std::string& — Requested path.
  /// @return cap::core::Result<std::vector<std::byte>> — Bytes or failure.
  /// @throws std::bad_alloc — If recording or copying allocates unsuccessfully.
  /// @throws std::length_error — If a string or vector exceeds its maximum
  /// size.
  auto read(const std::string &path) const
      -> cap::core::Result<std::vector<std::byte>> override {
    ++reads;
    read_path = path;
    if (!read_ok)
      return std::unexpected(fault(read_error));
    return data;
  }

  /// Records a replacement and captures its complete bytes.
  /// @param[in] path const std::string& — Requested path.
  /// @param[in] bytes std::span<const std::byte> — Replacement bytes.
  /// @return cap::core::Status — Success or configured failure.
  /// @throws std::bad_alloc — If recording allocates unsuccessfully.
  /// @throws std::length_error — If a string or vector exceeds its maximum
  /// size.
  auto write_atomic(const std::string &path,
                    std::span<const std::byte> bytes) const
      -> cap::core::Status override {
    ++writes;
    write_path = path;
    data.assign(bytes.begin(), bytes.end());
    if (write_error)
      return std::unexpected(fault(cap::core::ErrorCode::transient_io));
    return {};
  }

  /// Rejects unexpected enumeration.
  /// @param[in] path const std::string& — Unused path.
  /// @return cap::core::Result<std::vector<std::string>> — Never returns.
  auto enumerate(const std::string & /*path*/) const
      -> cap::core::Result<std::vector<std::string>> override {
    std::abort();
  }

  /// Rejects unexpected canonicalization.
  /// @param[in] path const std::string& — Unused path.
  /// @return cap::core::Result<std::string> — Never returns.
  auto canonicalize(const std::string & /*path*/) const
      -> cap::core::Result<std::string> override {
    std::abort();
  }
};

/// Builds a valid compile action with escaped arguments.
/// @return cap::build::Action — A deterministic projection.
/// @throws std::bad_alloc — If action allocation fails.
/// @throws std::length_error — If a string or vector exceeds its maximum size.
auto action() -> cap::build::Action {
  return {cap::build::ActionKind::compile,
          "/work",
          {"/usr/bin/c++", "-DNAME=\"x\"", "a\\b\n", "-c", "/src/main.cpp"},
          {"/src/main.cpp"},
          {"/work/main.o"}};
}

} // namespace

/// Tests recording-adapter branches and local atomic replacement.
/// @param[in] argc int — Argument count, including program name.
/// @param[in] argv char** — Program name and empty scratch directory.
/// @return int — Zero when all assertions pass.
/// @throws std::exception — Allocation, filesystem, or adapter exceptions
/// escape.
/// @throws std::length_error — If a string or vector exceeds its maximum size.
int main(int argc, char **argv) {
  assert(argc == 2);
  namespace stdfs = std::filesystem;
  const auto scratch = stdfs::canonical(stdfs::path(argv[1]));
  assert(stdfs::is_directory(scratch) && stdfs::is_empty(scratch));
  const std::string path = "/work/compile_commands.json";
  const std::vector<cap::build::Action> actions{action()};
  const std::string expected =
      "[{\"directory\":\"/work\",\"file\":\"/src/main.cpp\","
      "\"arguments\":[\"/usr/bin/c++\",\"-DNAME=\\\"x\\\"\","
      "\"a\\\\b\\n\",\"-c\",\"/src/main.cpp\"],"
      "\"output\":\"/work/main.o\"}]";
  const auto expected_bytes =
      std::as_bytes(std::span{expected.data(), expected.size()});
  Recording fs;
  assert(cap::compdb::publish_json(path, actions, fs));
  assert(fs.reads == 1 && fs.writes == 1);
  assert(fs.read_path == path && fs.write_path == path);
  assert(std::ranges::equal(fs.data, expected_bytes));

  fs.read_ok = true;
  assert(cap::compdb::publish_json(path, actions, fs));
  assert(fs.reads == 2 && fs.writes == 1 && fs.read_path == path);
  fs.data[0] = std::byte{'x'};
  assert(cap::compdb::publish_json(path, actions, fs));
  assert(fs.reads == 3 && fs.writes == 2 && fs.write_path == path);
  assert(std::ranges::equal(fs.data, expected_bytes));

  fs.read_ok = false;
  fs.read_error = cap::core::ErrorCode::transient_io;
  auto read_failure = cap::compdb::publish_json(path, actions, fs);
  assert(!read_failure && read_failure.error().code == fs.read_error);
  assert(read_failure.error().message == "adapter fault");
  assert(fs.reads == 4 && fs.writes == 2 && fs.read_path == path);
  fs.read_error = cap::core::ErrorCode::missing_resource;
  fs.write_error = true;
  auto write_failure = cap::compdb::publish_json(path, actions, fs);
  assert(!write_failure &&
         write_failure.error().code == cap::core::ErrorCode::transient_io);
  assert(write_failure.error().message == "adapter fault");
  assert(fs.reads == 5 && fs.writes == 3 && fs.read_path == path &&
         fs.write_path == path);

  auto malformed = actions;
  malformed[0].inputs.clear();
  auto bad_projection = cap::compdb::publish_json(path, malformed, fs);
  assert(!bad_projection &&
         bad_projection.error().code == cap::core::ErrorCode::invalid_input);
  for (const auto &bad_path :
       {std::string("relative"), std::string("/bad\0path", 9),
        std::string("/bad\xff", 5)}) {
    auto result = cap::compdb::publish_json(bad_path, actions, fs);
    assert(!result &&
           result.error().code == cap::core::ErrorCode::invalid_input);
  }
  assert(fs.reads == 5 && fs.writes == 3);

  const auto target = scratch / "compdb.json";
  const auto link = scratch / "old.json";
  cap::core::LocalFileSystem local;
  assert(cap::compdb::publish_json(target.string(), actions, local));
  stdfs::create_hard_link(target, link);
  const auto old_time =
      stdfs::file_time_type::clock::now() - std::chrono::hours(24);
  stdfs::last_write_time(target, old_time);
  const auto actual_time = stdfs::last_write_time(target);
  assert(cap::compdb::publish_json(target.string(), actions, local));
  assert(stdfs::equivalent(target, link));
  assert(stdfs::last_write_time(target) == actual_time);
  auto changed = actions;
  changed[0].arguments.push_back("-g");
  auto changed_json = cap::compdb::to_json(changed);
  assert(changed_json);
  assert(cap::compdb::publish_json(target.string(), changed, local));
  assert(!stdfs::equivalent(target, link));
  auto new_data = local.read(target.string());
  auto old_data = local.read(link.string());
  assert(new_data && old_data);
  assert(std::ranges::equal(
      *new_data,
      std::as_bytes(std::span{changed_json->data(), changed_json->size()})));
  assert(std::ranges::equal(*old_data, expected_bytes));
  return 0;
}
