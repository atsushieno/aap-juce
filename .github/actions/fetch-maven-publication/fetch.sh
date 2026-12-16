#!/usr/bin/env bash
#
# Downloads a Maven publication artifact (a Maven repository layout, as uploaded
# from build/maven-staging/ by the producing repository's CI) that was built from
# exactly the given commit, and unpacks it into a local Maven repository.
#
# Usage: fetch.sh <owner/repo> <commit> <artifact-name> <destination>
#
# Never fails the build for a missing artifact: prints found=true|false and
# run-id=<id> lines (GITHUB_OUTPUT format) so that the caller can fall back to
# building from source.

set -uo pipefail

repo=$1
commit=$2
artifact=$3
dest=${4/#\~/$HOME}

emit() {
    echo "$1"
    [ -n "${GITHUB_OUTPUT:-}" ] && echo "$1" >> "$GITHUB_OUTPUT"
    return 0
}

not_found() {
    echo "$1" >&2
    emit "found=false"
    emit "run-id="
    exit 0
}

# Every workflow run for that commit (any branch, event or conclusion): the
# artifact is uploaded only after a successful build, so its presence is what
# matters.
runs=$(gh api "repos/$repo/actions/runs?head_sha=$commit&per_page=100" --jq '.workflow_runs[].id') \
    || not_found "could not list workflow runs of $repo"

for run in $runs; do
    has=$(gh api "repos/$repo/actions/runs/$run/artifacts?per_page=100" \
        --jq ".artifacts[] | select(.name == \"$artifact\" and .expired == false) | .id" 2>/dev/null | head -n 1)
    [ -z "$has" ] && continue
    echo "downloading $artifact from $repo run $run (commit $commit)"
    mkdir -p "$dest"
    if gh run download "$run" -R "$repo" -n "$artifact" -D "$dest"; then
        emit "found=true"
        emit "run-id=$run"
        exit 0
    fi
    echo "download from run $run failed" >&2
done

not_found "no unexpired $artifact artifact found for $repo at $commit"
