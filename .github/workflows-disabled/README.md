# Disabled workflows

GitHub Actions CI, release packaging and develop-prerelease workflows are
disabled by owner direction on 2026-12-08 (see
`docs/GOAL-linux-pm-release.md`). The workflows were additionally disabled
on the remote repository via the GitHub API.

All build, test, coverage, sanitizer and benchmark verification runs locally
on the exact candidate commit, per `docs/QUALITY.md`.

To re-enable, an explicit amendment must:

1. move the workflow files back to `.github/workflows/`, and
2. re-enable them on the remote repository
   (`gh api -X PUT repos/skynet-core/cap/actions/workflows/<id>/enable`).