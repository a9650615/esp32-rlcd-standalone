#!/usr/bin/env bash
set -euo pipefail

# Re-resolves a release tag on the remote RIGHT NOW and proves it still
# peels to the exact commit pinned earlier in the run. This is the
# check that keeps a moved tag from being built or drafted against as
# if nothing had happened: run it before the build consumes the pinned
# SHA, again before the draft is created in the write job, and again
# after creation (a tag moved after the draft exists leaves an
# unpublished draft for a maintainer to dispose of by hand - this
# script only ever reads, it deletes nothing).
#
# Fail-closed distinctions, all exit 1:
#   - the remote cannot be queried (network/auth failure);
#   - the tag does not exist on the remote;
#   - the peeled commit differs from the expected SHA.
# Both lightweight tags (the ref itself) and annotated tags (the
# ^{} peeled line) resolve to their commit; only that commit counts.
#
# Usage: check-tag-unchanged.sh <tag> <expected-sha> [remote]

tag="${1:?tag}"
expected_sha="${2:?expected sha}"
remote="${3:-origin}"

fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

[[ "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] \
  || fail "tag '$tag' is not strict vX.Y.Z"
[[ "$expected_sha" =~ ^[0-9a-f]{40}$ ]] \
  || fail "expected sha '$expected_sha' is not a 40-hex commit"

if ! remote_refs="$(git ls-remote "$remote" "refs/tags/${tag}" "refs/tags/${tag}^{}" 2>/dev/null)"; then
  fail "cannot query $remote for refs/tags/$tag (network/auth); failing closed"
fi
[[ -n "$remote_refs" ]] \
  || fail "tag '$tag' does not exist on $remote"

peeled="$(printf '%s\n' "$remote_refs" \
  | awk -v ref="refs/tags/${tag}^{}" '$2 == ref {print $1; exit}')"
if [[ -z "$peeled" ]]; then
  peeled="$(printf '%s\n' "$remote_refs" \
    | awk -v ref="refs/tags/${tag}" '$2 == ref {print $1; exit}')"
fi
[[ -n "$peeled" ]] \
  || fail "tag '$tag' on $remote did not resolve to a commit"
[[ "$peeled" =~ ^[0-9a-f]{40}$ ]] \
  || fail "tag '$tag' on $remote peeled to '$peeled', not a 40-hex commit"

[[ "$peeled" == "$expected_sha" ]] \
  || fail "tag '$tag' now resolves to $peeled on $remote, expected pinned $expected_sha (tag moved; refusing)"

printf 'tag %s still peels to %s on %s\n' "$tag" "$peeled" "$remote"
