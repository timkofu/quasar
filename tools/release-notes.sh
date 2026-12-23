#!/usr/bin/env bash
# Prints the notes for one release: the subject of every commit since the
# previous version tag, or of the whole history for the first release.
#
# Usage: tools/release-notes.sh <tag>
# Needs the full history and tags (actions/checkout with fetch-depth: 0).
set -euo pipefail

tag="${1:?usage: release-notes.sh <tag>}"

# The nearest version tag before this one. The first release has none, so a
# failing `describe` is expected then; a bad <tag> still fails in `log` below.
previous="$(git describe --tags --abbrev=0 --match 'v[0-9]*' "${tag}^" \
  2>/dev/null || true)"

printf '## Changes\n\n'
git log --no-merges --reverse --pretty='- %s (%h)' \
  "${previous:+${previous}..}${tag}"

# The link needs the repository's URL, which only GitHub Actions provides.
if [[ -n "${previous}" && -n "${GITHUB_REPOSITORY:-}" ]]; then
  printf '\n**Full diff**: %s/%s/compare/%s...%s\n' \
    "${GITHUB_SERVER_URL}" "${GITHUB_REPOSITORY}" "${previous}" "${tag}"
fi
