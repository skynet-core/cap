# Contributing to CAP

## Branches and pushes

Pushes to the approved CAP remote are permitted from clean, scoped topic
branches based on public CAP history. Before pushing, check that the worktree
is clean and review every commit the remote would gain. Do not push private
legacy AMP ancestry, held drafts, credentials, or unpublished verification
evidence. If a branch contains private history, export only its reviewed
changes onto a clean public base; do not force-push or rewrite shared history.

Open task PRs against `milestone/<name>`, not directly against `develop` or
`main`. A green task PR may be rebase-merged into its milestone. The milestone
PR targets `develop` and is left for human review and merge.

## Local files and verification

Keep AI instructions and configurations, development harnesses, private
review records, machine-local settings, and generated binaries out of Git.
Use the ignored build and scratch roots in `.gitignore`; do not force-add
ignored files. Existing checkouts should back up local tooling before
updating to a revision that removes it from the tracked tree.

Verify the exact candidate locally according to the [quality
standard](docs/QUALITY.md). Pushing source changes does not authorize a
release or replace any applicable review or verification gate.

## Release approval

Independently review the verified milestone candidate and audit the final
release candidate. Production publication requires human approval of the exact
commit, artifact digests, and target. A changed candidate or release input
requires re-verification. See the [release checklist](docs/RELEASE-CHECKLIST.md).
