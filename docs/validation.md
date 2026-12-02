# Validation and publication readiness

`bash tools/validate.sh` runs offline package checks and host-portable C tests.
`bash tools/validate.sh --workspace /absolute/workspace --build` additionally
requires a fresh west workspace from this snapshot's `west.yml`, exact clean
ZMK/Zephyr checkouts, west, the Zephyr SDK and build dependencies. It applies
both patch sets twice, checks the resulting diffs are unchanged on the second
pass, runs adapter tests against the patched sources, and builds both halves.
It modifies the workspace dependencies and creates build output; use a disposable
workspace. A failed patch can leave earlier patches applied; discard only a
workspace you own or recreate it manually. Reference CI provisions a fresh
workspace for every run. Its container tag and west transitive dependencies are
not immutable; record their resolved identities for a release.

Before publication: validate a clean extracted snapshot, run the reference CI
on the actual standalone host, review licenses and dependencies, exercise the
hardware and opt-in battery features, and choose a release/version and actual
repository identity. No release or remote commit is implied by this snapshot.

After publication the standalone repository is canonical for module changes.
Develop and review module changes there first. Sync an explicitly selected,
immutable standalone commit into the parent as a reviewed vendored snapshot;
record that real commit and any parent modifications in parent provenance, and
run parent validation and firmware builds. Never fetch the module at firmware
build time. Before publication, parent commits are the source of truth for the
vendored tree; the recorded historical local base is not its current revision.
Extraction and synchronization must preserve the entire module tree including
dotfiles, review removals and executable modes, and compare the resulting tree
to the selected source. Do not copy `.git`, untracked build artifacts or local
credentials. No push, repository creation, tag, or deletion is authorized by
this document.
