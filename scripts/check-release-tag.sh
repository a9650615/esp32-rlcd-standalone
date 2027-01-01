#!/usr/bin/env bash
set -euo pipefail

# Verifies a release tag BEFORE anything builds or publishes from it,
# and records the exact commit it resolved to. Run by the release
# workflow's read-only verify job from the trusted default-branch
# checkout (the workflow_dispatch ref); it only *reads* the tagged
# tree (git show of version.txt), never executes it.
#
# All must hold, fail-closed:
#   - tag is strict vX.Y.Z (lowercase v; no suffix, no extra
#     component, no component >= 1000000 - mirrors the device-side
#     strict_tag_version in components/ota/ota_release_trust.cpp);
#   - the tag already exists on the remote (this flow never creates
#     or moves tags) and peels to a commit - resolved live from the
#     remote (`git ls-remote`), never trusted from a possibly stale
#     local tag ref; a local tag that disagrees also fails;
#   - that commit is an ancestor of the default branch (the release
#     was ordinary reviewed history, not a side tag);
#   - version.txt AT THE TAGGED COMMIT is exactly the tag without its
#     v (one strict X.Y.Z line). The device additionally requires the
#     built image's descriptor version to equal the tag before it
#     erases anything (ota_release_trust descriptor_matches_tag);
#     verify-release-assets.sh checks that equality on the built bin.
#
# Outputs (stdout + GITHUB_OUTPUT when set): tag_sha, version.
#
# Usage: check-release-tag.sh <tag> [default-branch] [remote]
# The default branch is resolved from `git ls-remote --symref origin
# HEAD` when not given (works on a shallow actions/checkout); pass it
# explicitly for offline runs against a local fixture repository.
# The tag is resolved on <remote> (default origin) the same way.

tag="${1:?tag}"
default_branch="${2:-}"
remote="${3:-origin}"

fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

[[ "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] \
  || fail "tag '$tag' is not strict vX.Y.Z"
version="${tag#v}"
IFS='.' read -r major minor patch <<<"$version"
for part in "$major" "$minor" "$patch"; do
  [[ "$part" -lt 1000000 ]] || fail "tag '$tag' component $part is out of range"
done

if [[ -z "$default_branch" ]]; then
  head_ref="$(git ls-remote --symref origin HEAD 2>/dev/null \
    | awk '/^ref:/ {sub("refs/heads/", "", $2); print $2; exit}')"
  [[ -n "$head_ref" ]] || fail "cannot resolve default branch from origin HEAD"
  default_branch="$head_ref"
fi

# A shallow checkout may hold the default branch locally but not the
# remote-tracking ref (or vice versa); accept either, require one.
default_ref=""
for candidate in "refs/remotes/origin/${default_branch}" \
                 "refs/heads/${default_branch}"; do
  if git rev-parse --verify --quiet "${candidate}^{commit}" >/dev/null; then
    default_ref="$candidate"
    break
  fi
done
[[ -n "$default_ref" ]] \
  || fail "default branch '$default_branch' not present locally (fetch it first)"

# Resolve the peeled commit live on the remote. A query failure
# (network/auth) is not "tag does not exist" - both fail closed here.
if ! remote_refs="$(git ls-remote "$remote" "refs/tags/${tag}" "refs/tags/${tag}^{}" 2>/dev/null)"; then
  fail "cannot query $remote for refs/tags/$tag (network/auth); failing closed"
fi
[[ -n "$remote_refs" ]] \
  || fail "tag '$tag' does not exist on $remote (release tags are created beforehand, never by the workflow)"
tag_sha="$(printf '%s\n' "$remote_refs" \
  | awk -v ref="refs/tags/${tag}^{}" '$2 == ref {print $1; exit}')"
if [[ -z "$tag_sha" ]]; then
  tag_sha="$(printf '%s\n' "$remote_refs" \
    | awk -v ref="refs/tags/${tag}" '$2 == ref {print $1; exit}')"
fi
[[ "$tag_sha" =~ ^[0-9a-f]{40}$ ]] || fail "tag '$tag' on $remote did not resolve to a commit"

# A stale local tag ref must not quietly disagree with the remote.
if local_sha="$(git rev-parse --verify --quiet "refs/tags/${tag}^{commit}" 2>/dev/null)"; then
  [[ "$local_sha" == "$tag_sha" ]] \
    || fail "local tag '$tag' peels to $local_sha but $remote peels to $tag_sha (stale or moved locally; refetch)"
fi
git cat-file -e "${tag_sha}^{commit}" 2>/dev/null \
  || fail "tagged commit $tag_sha is not present locally (fetch it first)"

git merge-base --is-ancestor "$tag_sha" "$default_ref" \
  || fail "tag '$tag' ($tag_sha) is not in the history of $default_branch"

tagged_version="$(git show "${tag_sha}:version.txt" 2>/dev/null)" \
  || fail "no version.txt at tagged commit $tag_sha"
# One line, strict X.Y.Z, exactly the tag's version.
[[ "$tagged_version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] \
  || fail "version.txt at $tag_sha is not one strict X.Y.Z line: '$tagged_version'"
[[ "$tagged_version" == "$version" ]] \
  || fail "version.txt at $tag_sha is $tagged_version, tag says $version"

printf 'tag %s -> %s (in %s history, version.txt %s)\n' \
  "$tag" "$tag_sha" "$default_branch" "$version"
if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
  {
    printf 'tag_sha=%s\n' "$tag_sha"
    printf 'version=%s\n' "$version"
  } >>"$GITHUB_OUTPUT"
fi
if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
  # shellcheck disable=SC2016  # markdown backticks are literal
  printf 'tag `%s` verified at `%s` on `%s` history\n' \
    "$tag" "$tag_sha" "$default_branch" >>"$GITHUB_STEP_SUMMARY"
fi
