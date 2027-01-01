#!/usr/bin/env bash
set -euo pipefail

# Proves no release exists yet for the tag, so creating the draft
# cannot overwrite anything. Absence is proven ONLY by one complete,
# successful listing of GitHub's REST "List releases" endpoint
# (https://docs.github.com/en/rest/releases/releases#list-releases),
# fetched with `gh api --paginate --slurp`: gh follows the server's
# pagination (Link rel=next) to the last page itself and wraps every
# page in one outer JSON array. This script deliberately does NOT
# paginate by hand: a short page is not the end of a listing
# (servers may return fewer items than requested with a next page
# following - that exact shape once let a same-tag draft on page 2
# pass as "absent"). Fail-closed, in order:
#   - the gh request as a whole must succeed (any auth/network/API
#     failure - including a bare HTTP 404 such as "Repository not
#     accessible", which says nothing about releases - refuses,
#     whatever partial output accompanied it);
#   - the output must be valid JSON: a pages array with at least
#     one page (a legitimate empty listing is `[[]]` - one empty
#     page; no output, `[]`, a bare object, or trailing garbage
#     refuse), where every page is an array of objects each having
#     a string tag_name;
#   - no item's tag_name is exactly the target tag (exact string
#     equality: "v9.9.9-rc1" or "9.9.9" is a different release).
#     Any exact match, draft or published, refuses.
# Visibility carries the trust: per GitHub's documentation, draft
# releases are visible through this endpoint only to identities with
# push access, and the release job's contents:write token is such an
# identity for this repository - so an existing draft for the tag is
# seen here and refuses, while a complete empty listing is a
# legitimate proof of absence. An unauthenticated or read-only
# listing could not prove absence (drafts invisible) and must never
# be substituted for this job's token.
#
# GH_BIN overrides the gh binary for offline fixtures only; the
# workflows never set it. GITHUB_REPOSITORY must be set (Actions
# always sets it; the repository gate checks its exact value).
#
# Usage: check-release-absent.sh <tag>

tag="${1:?tag}"
gh_bin="${GH_BIN:-gh}"
repo="${GITHUB_REPOSITORY:-}"

fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

[[ -n "$tag" ]] || fail "tag is empty; cannot prove release absence"
[[ -n "$repo" ]] || fail "GITHUB_REPOSITORY is not set; cannot prove release absence"
command -v "$gh_bin" >/dev/null 2>&1 \
  || fail "gh binary '$gh_bin' not found; cannot prove release absence"
command -v python3 >/dev/null 2>&1 \
  || fail "python3 not found; cannot validate the releases listing"

endpoint="repos/${repo}/releases?per_page=100"
out="$("$gh_bin" api --paginate --slurp "$endpoint" 2>&1)" && status=0 || status=$?
if [[ "$status" -ne 0 ]]; then
  fail "releases listing failed for $repo (gh exit $status); absence unproven, refusing: $out"
fi

# Validate the slurped pages array as a whole and look for the exact
# tag. Prints "<pages>\n<total items>\n<found 0|1>"; exits 3 on any
# malformed output (no output and [] included).
if ! summary="$(printf '%s' "$out" | python3 -c '
import json, sys
raw = sys.stdin.read()
if not raw.strip():
    print("releases listing produced no output", file=sys.stderr)
    sys.exit(3)
try:
    pages = json.loads(raw)
except Exception as e:
    print(f"releases listing is not valid JSON: {e}", file=sys.stderr)
    sys.exit(3)
if not isinstance(pages, list) or len(pages) == 0:
    print("releases listing is not a non-empty pages array (--slurp output expected)", file=sys.stderr)
    sys.exit(3)
tag = sys.argv[1]
total = 0
found = False
for page in pages:
    if not isinstance(page, list):
        print("a releases page is not a JSON array", file=sys.stderr)
        sys.exit(3)
    for item in page:
        if not isinstance(item, dict) or not isinstance(item.get("tag_name"), str):
            print("a releases item has no string tag_name", file=sys.stderr)
            sys.exit(3)
        total += 1
        if item["tag_name"] == tag:
            found = True
print(len(pages))
print(total)
print(1 if found else 0)
' "$tag")"; then
  fail "releases listing for $repo is malformed; absence unproven, refusing"
fi
page_count="$(printf '%s\n' "$summary" | sed -n '1p')"
total_count="$(printf '%s\n' "$summary" | sed -n '2p')"
found="$(printf '%s\n' "$summary" | sed -n '3p')"
[[ "$page_count" =~ ^[0-9]+$ && "$total_count" =~ ^[0-9]+$ && "$found" =~ ^[01]$ ]] \
  || fail "internal parse error on $repo releases listing; refusing"

if [[ "$found" -eq 1 ]]; then
  fail "a release already exists for $tag in $repo (seen in the complete releases listing, draft or published); refusing to overwrite it (delete the draft in the GitHub UI to rerun - see docs/releases/release-runbook.md)"
fi

printf 'no release for %s in %s (complete releases listing via --paginate --slurp: %s page(s), %s release(s), exact tag absent)\n' \
  "$tag" "$repo" "$page_count" "$total_count"
