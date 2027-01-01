#!/usr/bin/env bash
set -euo pipefail

# Proves a draft-release workflow is running in the one repository it
# may ever write to, dispatched from that repository's default branch.
# Fork/ref-name checks alone are not enough: a copied workflow in any
# other repository (fork, mirror, import) has a different slug and its
# own default branch, so both are pinned here, fail-closed:
#   - GITHUB_REPOSITORY is exactly the formal upstream slug
#     (a9650615/esp32-rlcd-standalone; RELEASE_REPO_SLUG overrides it
#     for offline fixtures only - the workflows never set it);
#   - the repository is not a fork (IS_FORK, from
#     github.event.repository.fork in the workflows);
#   - GITHUB_REF is the complete ref refs/heads/<default-branch>,
#     not merely a matching ref name;
#   - the default branch itself is resolved live from
#     `git ls-remote --symref origin HEAD` and must resolve;
#   - when origin is a github.com URL, its owner/repo slug must also
#     be the formal slug (a local-path origin skips only this check,
#     for offline fixtures; the GITHUB_REPOSITORY check above is the
#     authoritative one in Actions).
#
# Outputs (stdout + GITHUB_OUTPUT when set): default_branch.
#
# Usage: verify-release-repository.sh [remote]

remote="${1:-origin}"
expected_slug="${RELEASE_REPO_SLUG:-a9650615/esp32-rlcd-standalone}"

fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

[[ "${GITHUB_REPOSITORY:-}" == "$expected_slug" ]] \
  || fail "repository '${GITHUB_REPOSITORY:-<unset>}' is not the formal release repository '$expected_slug'"
[[ "${IS_FORK:-}" != "true" ]] \
  || fail "repository is a fork; draft releases run only from the formal upstream repository"

head_ref="$(git ls-remote --symref "$remote" HEAD 2>/dev/null \
  | awk '/^ref:/ {sub("refs/heads/", "", $2); print $2; exit}')" \
  || fail "cannot query $remote for the default branch (network/auth); failing closed"
[[ -n "$head_ref" ]] \
  || fail "cannot resolve the default branch from $remote HEAD; failing closed"
default_branch="$head_ref"

[[ "${GITHUB_REF:-}" == "refs/heads/${default_branch}" ]] \
  || fail "dispatch ref '${GITHUB_REF:-<unset>}' is not the complete refs/heads/${default_branch}"

origin_url="$(git remote get-url "$remote" 2>/dev/null || true)"
case "$origin_url" in
  *github.com[:/]*)
    slug="${origin_url##*github.com[:/]}"
    slug="${slug%.git}"
    slug="${slug%/}"
    [[ "$slug" == "$expected_slug" ]] \
      || fail "origin slug '$slug' is not the formal release repository '$expected_slug'"
    ;;
esac

printf 'release repository %s verified on refs/heads/%s\n' "$expected_slug" "$default_branch"
if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
  printf 'default_branch=%s\n' "$default_branch" >>"$GITHUB_OUTPUT"
fi
