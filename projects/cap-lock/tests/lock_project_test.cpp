#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.lock.project;
import cap.manifest;
import cap.workspace;

namespace {

namespace fs = std::filesystem;

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Mixed-root fixture manifests; digests pinned from their exact bytes
/// (sha256sum-verified at authoring time).
constexpr std::string_view kMixedRootManifest =
    "manifest-version = 1\n"
    "\n"
    "[package]\n"
    "name = \"fixture-root\"\n"
    "version = \"0.0.1\"\n"
    "\n"
    "[workspace]\n"
    "members = [\"lib\", \"app\"]\n"
    "default-members = [\"app\"]\n"
    "resolver = \"1\"\n";
constexpr std::string_view kMixedLibManifest =
    "manifest-version = 1\n"
    "\n"
    "[package]\n"
    "name = \"fixture-lib\"\n"
    "version = \"0.1.0\"\n";
constexpr std::string_view kMixedAppManifest =
    "manifest-version = 1\n"
    "\n"
    "[package]\n"
    "name = \"fixture-app\"\n"
    "version = \"0.1.0\"\n"
    "\n"
    "[dependencies]\n"
    "fixture-lib = { path = \"../lib\" }\n";
constexpr std::string_view kMixedRootDigest =
    "be533760bcbade3aa3a06d691ccdaf7415a4826c02ae621227672fed59153b0c";
constexpr std::string_view kMixedLibDigest =
    "9b7382ff6bcf7dfe4c1ff39dda743a0ece786580daecdb41f92b9eeb355227d4";
constexpr std::string_view kMixedAppDigest =
    "3facbcd4d973332ff4f997e15ab7c27697bbc9b9d5ce35be31504e7d1e66a2af";

/// The ADR-0020-pinned digests of the repository fixture workspace
/// (sha256-verified against projects/cap-compdb/fixtures/workspace).
constexpr std::string_view kPinnedRootDigest =
    "bc17256cc81ffc27ec46ce2de9c9b3da5cb1725c330d25bf6345167f405b18db";
constexpr std::string_view kPinnedAppDigest =
    "4ca11cc99c413996bc7bc882829ae7b87bf7ee8f837da598e5266208a29b1e3b";
constexpr std::string_view kPinnedLibDigest =
    "f7702b812a34f8a5d2376e3dc6037b891d6dfe7261680050a04521f27aa15019";

} // namespace

int main(int argc, char **argv) {
  assert(argc == 2);
  if (argc != 2)
    return 2;
  const std::string_view pinned_fixture = argv[1];

  const cap::core::LocalFileSystem filesystem;

  // Golden: the ADR-0020-pinned repository fixture workspace (virtual
  // root) projects to the canonical lock with the pinned digests.
  {
    auto workspace = cap::workspace::load_workspace(pinned_fixture, filesystem);
    assert(workspace);
    if (!workspace) {
      std::fprintf(stderr, "fixture load failed: %s\n",
                   workspace.error().message.c_str());
      std::abort();
    }
    auto lock = cap::lock::project_workspace_lock(filesystem, *workspace);
    assert(lock);
    if (!lock) {
      std::fprintf(stderr, "projection failed: %s\n",
                   lock.error().message.c_str());
      std::abort();
    }
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"";
    assert(lock->starts_with(expected + kPinnedRootDigest + "\"\n\n"));
    const std::string app_row =
        "[[package]]\n"
        "id = \"workspace:fixture-app\"\n"
        "name = \"fixture-app\"\n"
        "version = \"0.1.0\"\n"
        "source = \"path:app\"\n"
        "checksum = \"";
    const std::string lib_row =
        "[[package]]\n"
        "id = \"workspace:fixture-lib\"\n"
        "name = \"fixture-lib\"\n"
        "version = \"0.1.0\"\n"
        "source = \"path:lib\"\n"
        "checksum = \"";
    assert(lock->find("\n" + app_row + kPinnedAppDigest +
                      "\"\ndependencies = [\"workspace:fixture-lib\"]\n") !=
           std::string::npos);
    assert(lock->find("\n" + lib_row + kPinnedLibDigest +
                      "\"\ndependencies = []\n") != std::string::npos);
    // Row order is id-sorted; nothing else is present.
    assert(lock->find(app_row) < lock->find(lib_row));
    assert(lock->find("[[package]]", lock->find(lib_row) + 12) ==
           std::string::npos);

    // Determinism: identical inputs render identically.
    auto again = cap::lock::project_workspace_lock(filesystem, *workspace);
    assert(again && *again == *lock);
  }

  // Mixed root: the root package becomes the "." row whose digest equals
  // the workspace-manifest-checksum (same exact file bytes).
  const fs::path mixed_root =
      fs::temp_directory_path() / ("cap-lock-project-mixed-" +
                                   std::to_string(::getpid()) + "-tmp");
  {
    fs::remove_all(mixed_root);
    write_file(mixed_root / "cap.toml", kMixedRootManifest);
    write_file(mixed_root / "lib/cap.toml", kMixedLibManifest);
    write_file(mixed_root / "app/cap.toml", kMixedAppManifest);

    auto workspace =
        cap::workspace::load_workspace(mixed_root.string(), filesystem);
    assert(workspace);
    if (!workspace) {
      std::fprintf(stderr, "mixed load failed: %s\n",
                   workspace.error().message.c_str());
      std::abort();
    }
    auto lock = cap::lock::project_workspace_lock(filesystem, *workspace);
    assert(lock);
    if (!lock) {
      std::fprintf(stderr, "mixed projection failed: %s\n",
                   lock.error().message.c_str());
      std::abort();
    }
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"";
    assert(lock->starts_with(expected + kMixedRootDigest + "\"\n\n"));
    const std::string root_row =
        "[[package]]\n"
        "id = \"workspace:fixture-root\"\n"
        "name = \"fixture-root\"\n"
        "version = \"0.0.1\"\n"
        "source = \"path:.\"\n"
        "checksum = \"";
    assert(lock->find("\n" + root_row + kMixedRootDigest +
                      "\"\ndependencies = []\n") != std::string::npos);
    const std::string mixed_app_row =
        "[[package]]\n"
        "id = \"workspace:fixture-app\"\n"
        "name = \"fixture-app\"\n"
        "version = \"0.1.0\"\n"
        "source = \"path:app\"\n"
        "checksum = \"";
    const std::string mixed_lib_row =
        "[[package]]\n"
        "id = \"workspace:fixture-lib\"\n"
        "name = \"fixture-lib\"\n"
        "version = \"0.1.0\"\n"
        "source = \"path:lib\"\n"
        "checksum = \"";
    assert(lock->find("\n" + mixed_app_row + kMixedAppDigest +
                      "\"\ndependencies = [\"workspace:fixture-lib\"]\n") !=
           std::string::npos);
    assert(lock->find("\n" + mixed_lib_row + kMixedLibDigest +
                      "\"\ndependencies = []\n") != std::string::npos);
    assert(lock->find("workspace:fixture-app") <
           lock->find("workspace:fixture-lib"));
    assert(lock->find("workspace:fixture-lib") <
           lock->find("workspace:fixture-root"));
    fs::remove_all(mixed_root);
  }

  // A dependency on a non-member name never enters the v1 lock: the
  // projector records member edges only (CONTRACTS.md "Projector
  // refinement — external dependencies are not v1 edges"); the writer's
  // unknown-edge rejection stays pinned by the cap.lock.local suite.
  {
    const fs::path ghost_root =
        fs::temp_directory_path() / ("cap-lock-project-ghost-" +
                                     std::to_string(::getpid()) + "-tmp");
    fs::remove_all(ghost_root);
    write_file(ghost_root / "cap.toml",
               "manifest-version = 1\n"
               "\n"
               "[workspace]\n"
               "members = [\"app\"]\n");
    write_file(ghost_root / "app/cap.toml",
               "manifest-version = 1\n"
               "\n"
               "[package]\n"
               "name = \"app\"\n"
               "version = \"1.0.0\"\n"
               "\n"
               "[dependencies]\n"
               "ghost = { path = \"../ghost\" }\n");
    auto workspace =
        cap::workspace::load_workspace(ghost_root.string(), filesystem);
    assert(workspace);
    auto lock = cap::lock::project_workspace_lock(filesystem, *workspace);
    assert(lock);
    if (!lock) {
      std::fprintf(stderr, "ghost-filtered projection failed: %s\n",
                   lock.error().message.c_str());
      std::abort();
    }
    // The member row is present; the ghost edge is not.
    assert(lock->find("name = \"app\"") != std::string::npos);
    assert(lock->find("ghost") == std::string::npos);
    fs::remove_all(ghost_root);
  }

  // Hand-constructed workspaces exercise the projector's own contract
  // boundaries (load_workspace cannot produce these shapes).
  {
    const fs::path hand_root =
        fs::temp_directory_path() / ("cap-lock-project-hand-" +
                                     std::to_string(::getpid()) + "-tmp");
    fs::remove_all(hand_root);
    write_file(hand_root / "cap.toml",
               "manifest-version = 1\n"
               "\n"
               "[workspace]\n"
               "members = []\n");

    // Missing root manifest: propagated filesystem diagnostic.
    {
      cap::workspace::Workspace broken;
      broken.root = (hand_root / "ghost").string();
      auto lock = cap::lock::project_workspace_lock(filesystem, broken);
      assert(!lock);
      assert(lock.error().code == cap::core::ErrorCode::missing_resource);
    }

    // Member without [package]: invalid_input.
    {
      cap::workspace::Workspace ws;
      ws.root = hand_root.string();
      cap::workspace::PackageMember member;
      member.root = (hand_root / "member").string();
      ws.members = {member};
      auto lock = cap::lock::project_workspace_lock(filesystem, ws);
      assert(!lock);
      assert(lock.error().code == cap::core::ErrorCode::invalid_input);
    }

    // Root member without a root package: integrity_failure (a virtual
    // root contributes no package row).
    {
      cap::workspace::Workspace ws;
      ws.root = hand_root.string();
      cap::workspace::PackageMember member;
      member.root = hand_root.string();
      cap::manifest::Manifest package_manifest;
      package_manifest.package =
          cap::manifest::Package{"root-member", "1.0.0", std::nullopt,
                                 std::nullopt};
      member.manifest = std::move(package_manifest);
      ws.members = {member};
      auto lock = cap::lock::project_workspace_lock(filesystem, ws);
      assert(!lock);
      assert(lock.error().code == cap::core::ErrorCode::integrity_failure);
    }

    // Member directory outside the workspace root: integrity_failure.
    {
      const fs::path outside = hand_root.parent_path() /
                               ("cap-lock-outside-" +
                                std::to_string(::getpid()) + "-tmp");
      fs::create_directories(outside);
      cap::workspace::Workspace ws;
      ws.root = hand_root.string();
      cap::workspace::PackageMember member;
      member.root = outside.string();
      cap::manifest::Manifest package_manifest;
      package_manifest.package =
          cap::manifest::Package{"outside", "1.0.0", std::nullopt,
                                 std::nullopt};
      member.manifest = std::move(package_manifest);
      ws.members = {member};
      auto lock = cap::lock::project_workspace_lock(filesystem, ws);
      assert(!lock);
      assert(lock.error().code == cap::core::ErrorCode::integrity_failure);
      fs::remove_all(outside);
    }

    // Contained member whose cap.toml is missing: propagated diagnostic.
    {
      fs::create_directories(hand_root / "no-manifest-member");
      cap::workspace::Workspace ws;
      ws.root = hand_root.string();
      cap::workspace::PackageMember member;
      member.root = (hand_root / "no-manifest-member").string();
      cap::manifest::Manifest package_manifest;
      package_manifest.package =
          cap::manifest::Package{"bare", "1.0.0", std::nullopt,
                                 std::nullopt};
      member.manifest = std::move(package_manifest);
      ws.members = {member};
      auto lock = cap::lock::project_workspace_lock(filesystem, ws);
      assert(!lock);
      assert(lock.error().code == cap::core::ErrorCode::missing_resource);
    }
    fs::remove_all(hand_root);
  }

  std::printf("cap-lock project: all checks passed\n");
  return 0;
}
