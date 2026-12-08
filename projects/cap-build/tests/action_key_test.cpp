// cap-build action identity test. Ported 2026-12-08 from the M2
// reference action_key_test.cpp (validation boundaries + mutation
// sensitivity verbatim); the v1 golden was verified to reproduce the M2
// bytes exactly before regenerating it for the cap.action-key domain
// rename — see cap-build CONTRACTS.md "Frozen G3 slice — action identity
// + cache lookup".
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

import cap.build.actions;
import cap.build.action_key;
import cap.core.diagnostic;
import cap.core.digest;

namespace {

/// Builds a deterministic digest with ascending byte values from start.
/// @param[in] start std::uint8_t — First byte; the sequence wraps as uint8_t.
/// @return cap::core::Digest — Owned 32-byte test digest.
/// @note Does not throw.
cap::core::Digest sequence_digest(std::uint8_t start) {
  cap::core::Digest digest;
  for (std::size_t i = 0; i < digest.bytes.size(); ++i)
    digest.bytes[i] = static_cast<std::uint8_t>(start + i);
  return digest;
}

/// Builds a deterministic digest with descending byte values from start.
/// @param[in] start std::uint8_t — First byte; the sequence wraps as uint8_t.
/// @return cap::core::Digest — Owned 32-byte test digest.
/// @note Does not throw.
cap::core::Digest descending_digest(std::uint8_t start) {
  cap::core::Digest digest;
  for (std::size_t i = 0; i < digest.bytes.size(); ++i)
    digest.bytes[i] = static_cast<std::uint8_t>(start - i);
  return digest;
}

/// Builds a digest with every byte equal to one value.
/// @param[in] value std::uint8_t — Byte repeated across the digest.
/// @return cap::core::Digest — Owned 32-byte test digest.
/// @note Does not throw.
cap::core::Digest repeated_digest(std::uint8_t value) {
  cap::core::Digest digest;
  digest.bytes.fill(value);
  return digest;
}

/// Creates the frozen golden action identity from the independent fixture.
/// @return cap::build::Action — Owned compile action in golden field order.
/// @throws std::bad_alloc if vector or string storage cannot be allocated.
cap::build::Action golden_action() {
  return {
      cap::build::ActionKind::compile,
      "/work",
      {"/usr/bin/gcc", "-std=c23", "-c", "/work/s.c", "-o", "/work/out/a.o"},
      {"/work/s.c", "/work/h.h"},
      {"/work/out/a.o"}};
}

/// Creates the frozen v1 context for the independent golden.
/// @return cap::build::ActionIdentityContext — Owned test identity context.
/// @throws std::bad_alloc if vector storage cannot be allocated.
cap::build::ActionIdentityContext golden_context() {
  return {1,
          sequence_digest(0),
          descending_digest(255),
          "x86_64-linux-gnu",
          "dev",
          {"a", "z"},
          cap::build::ActionIsolation::off};
}

/// Computes a valid test key and asserts that validation succeeded.
/// @param[in] action const cap::build::Action& — Action to hash.
/// @param[in] context const cap::build::ActionIdentityContext& — Key context.
/// @param[in] digests std::span<const cap::core::Digest> — Ordered input
///        digests, borrowed for the call.
/// @return cap::core::Digest — Computed key.
/// @pre The arguments form a valid action identity.
/// @throws std::bad_alloc if the key encoding or result cannot be allocated.
/// @throws std::length_error if encoding storage exceeds its maximum size.
cap::core::Digest key_for(const cap::build::Action &action,
                          const cap::build::ActionIdentityContext &context,
                          std::span<const cap::core::Digest> digests) {
  auto result = cap::build::compute_action_key(action, context, digests);
  assert(result);
  return *result;
}

/// Asserts that a malformed identity returns an invalid-input diagnostic.
/// @param[in] action const cap::build::Action& — Action to validate.
/// @param[in] context const cap::build::ActionIdentityContext& — Context to
///        validate.
/// @param[in] digests std::span<const cap::core::Digest> — Borrowed digest
/// list.
/// @return void — Asserts the result has ErrorCode::invalid_input.
/// @throws std::bad_alloc if diagnostic storage cannot be allocated.
void expect_invalid(const cap::build::Action &action,
                    const cap::build::ActionIdentityContext &context,
                    std::span<const cap::core::Digest> digests) {
  const auto result = cap::build::compute_action_key(action, context, digests);
  assert(!result);
  assert(result.error().code == cap::core::ErrorCode::invalid_input);
}

/// Asserts that one independent mutation changes the key.
/// @param[in] action const cap::build::Action& — Mutated action.
/// @param[in] context const cap::build::ActionIdentityContext& — Mutated
///        context.
/// @param[in] digests std::span<const cap::core::Digest> — Mutated ordered
///        input digest sequence.
/// @param[in] original const cap::core::Digest& — Baseline key to compare.
/// @return void — Asserts the mutated key differs.
/// @throws std::bad_alloc if key computation allocates.
/// @throws std::length_error if encoded storage exceeds its maximum size.
void expect_different(const cap::build::Action &action,
                      const cap::build::ActionIdentityContext &context,
                      std::span<const cap::core::Digest> digests,
                      const cap::core::Digest &original) {
  assert(key_for(action, context, digests) != original);
}

} // namespace

/// Verifies v1 golden bytes by digest and action-key validation boundaries.
/// @return int — Zero when every assertion passes; assertion failure aborts.
/// @throws std::bad_alloc if test or key storage cannot be allocated.
/// @throws std::length_error if test or key storage exceeds a container limit.
int main() {
  using cap::build::Action;
  using cap::build::ActionIdentityContext;
  using cap::build::ActionIsolation;
  using cap::build::ActionKind;
  using cap::core::Digest;

  const Action action = golden_action();
  const ActionIdentityContext context = golden_context();
  const std::array<cap::core::Digest, 2> input_digests{repeated_digest(0x42),
                                                       repeated_digest(0)};
  const ActionIdentityContext default_context;
  assert(default_context.action_protocol_version == 0);
  assert(default_context.isolation == ActionIsolation::off);
  expect_invalid(action, default_context, input_digests);
  const Digest golden = key_for(action, context, input_digests);
  assert(golden.hex() ==
         "c9d2fe7231dee09853ba3cbfa1a329ba52dcf4b0b88d269ea46e046279799bfa");

  expect_different(action,
                   ActionIdentityContext{2, context.toolchain,
                                         context.effective_environment,
                                         context.target, context.profile,
                                         context.features, context.isolation},
                   input_digests, golden);
  auto changed_context = context;
  changed_context.toolchain.bytes[0] ^= 1;
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.effective_environment.bytes[0] ^= 1;
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.target = "x86_64-linux-musl";
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.profile = "release";
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.features = {"a", "b"};
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.isolation = ActionIsolation::audit;
  expect_different(action, changed_context, input_digests, golden);
  changed_context = context;
  changed_context.isolation = ActionIsolation::strict;
  expect_different(action, changed_context, input_digests, golden);

  auto changed_action = action;
  changed_action.kind = ActionKind::archive;
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  changed_action.kind = ActionKind::link;
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  changed_action.directory = "/work/./";
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  changed_action.arguments[1] = "-std=c17";
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  changed_action.inputs[0] = "/work/./s.c";
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  changed_action.outputs[0] = "/work/./out/a.o";
  expect_different(changed_action, context, input_digests, golden);
  std::vector<cap::core::Digest> changed_digests(input_digests.begin(),
                                                 input_digests.end());
  changed_digests[0].bytes[0] ^= 1;
  expect_different(action, context, changed_digests, golden);

  changed_action = action;
  std::swap(changed_action.arguments[1], changed_action.arguments[2]);
  expect_different(changed_action, context, input_digests, golden);
  changed_action = action;
  std::swap(changed_action.inputs[0], changed_action.inputs[1]);
  changed_digests = {input_digests[1], input_digests[0]};
  expect_different(changed_action, context, changed_digests, golden);
  changed_action = action;
  changed_action.inputs.push_back(action.inputs[1]);
  changed_digests = {input_digests[0], input_digests[1], input_digests[1]};
  expect_different(changed_action, context, changed_digests, golden);
  changed_action = action;
  changed_action.outputs.push_back(action.outputs[0]);
  expect_different(changed_action, context, input_digests, golden);

  auto left_frame = context;
  auto right_frame = context;
  left_frame.target = "ab";
  left_frame.profile = "c";
  right_frame.target = "a";
  right_frame.profile = "bc";
  assert(key_for(action, left_frame, input_digests) !=
         key_for(action, right_frame, input_digests));

  auto invalid_context = context;
  invalid_context.action_protocol_version = 0;
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.isolation = static_cast<ActionIsolation>(3);
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.target.clear();
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.profile = std::string("dev\0x", 5);
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.features = {"z", "a"};
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.features = {"a", "a"};
  expect_invalid(action, invalid_context, input_digests);
  invalid_context = context;
  invalid_context.features = {""};
  expect_invalid(action, invalid_context, input_digests);
  expect_invalid(action, context, std::span<const Digest>{});

  changed_action = action;
  changed_action.kind = static_cast<ActionKind>(3);
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.directory = "relative";
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.arguments.clear();
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.arguments[0] = "gcc";
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.arguments[1].clear();
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.arguments[1] = std::string("-c\0x", 4);
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.inputs.clear();
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.inputs[0] = "relative";
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.outputs.clear();
  expect_invalid(changed_action, context, input_digests);
  changed_action = action;
  changed_action.outputs[0] = std::string("/out\0x", 7);
  expect_invalid(changed_action, context, input_digests);

  return 0;
}
