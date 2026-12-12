# Disabled workflows

GitHub Actions CI, release packaging and develop-prerelease workflows are
disabled by owner direction on 2026-12-08 (see
`docs/GOAL-linux-pm-release.md`). The workflows were additionally disabled
on the remote repository via the GitHub API.

All build, test, coverage, sanitizer and benchmark verification runs locally
on the exact candidate commit, per `docs/QUALITY.md`.

## Amendment 2026-12-12 — CI re-enabled on the local runners

Owner direction (this repository's issue tracker conversation, 2026-12-12):
the CI workflow is re-enabled and must run on the LOCAL self-hosted runners
from the `github-runner` project (rootless-Podman runner containers), not on
GitHub-hosted runners. Accordingly:

1. `ci.yml` moved back to `.github/workflows/` and its `runs-on` retargeted
   to `[self-hosted, podman]` (the repo-scoped runner registered from
   `github-runner`'s `runner-skynet` service; the job still runs inside the
   pinned `gcc:16.2.0` container via the runner's nested Podman).
2. The workflow was re-enabled on the remote repository
   (`gh api -X PUT repos/skynet-core/cap/actions/workflows/<id>/enable`).

`release.yml` and `develop-prerelease.yml` REMAIN DISABLED (release
packaging is still owner-gated); to re-enable them, the amendment procedure
below applies.

To re-enable (the remaining workflows), an explicit amendment must:

1. move the workflow files back to `.github/workflows/`, and
2. re-enable them on the remote repository
   (`gh api -X PUT repos/skynet-core/cap/actions/workflows/<id>/enable`).