#!/usr/bin/env bash
set -euo pipefail

: "${CI_API_V4_URL:?}" "${CI_PROJECT_ID:?}" "${CI_JOB_ID:?}" "${CI_JOB_TOKEN:?}"
: "${CI_COMMIT_TAG:?}" "${CI_COMMIT_REF_SLUG:?}"

name=zigbee_station.bin
if [[ ! -s "dist/$name" ]]; then
    printf 'Missing firmware: dist/%s\n' "$name" >&2
    exit 1
fi

project_url="${CI_API_V4_URL%/}/projects/$CI_PROJECT_ID"
tag_uri=$(jq -nr --arg tag "$CI_COMMIT_TAG" '$tag | @uri')
release_url="$project_url/releases/$tag_uri"
# Each publishing job has its own package version, including when a job is retried.
package_url="$project_url/packages/generic/zigbee-station/0.0.${CI_JOB_ID}-tag-${CI_COMMIT_REF_SLUG}"
response=$(mktemp)
trap 'rm -f -- "$response"' EXIT

request() {
    local method=$1 url=$2 status
    shift 2
    status=$(printf 'JOB-TOKEN: %s\n' "$CI_JOB_TOKEN" |
        curl --disable --header @- --silent --show-error --connect-timeout 10 --max-time 120 \
            --request "$method" --output "$response" --write-out '%{http_code}' "$@" "$url") || return 1
    case "$status" in
        2??) return 0 ;;
        404) [[ "$method" == GET ]] && return 3 ;;
    esac
    printf 'GitLab request failed: %s %s (HTTP %s)\n' "$method" "$url" "$status" >&2
    return 1
}

current_links=
if request GET "$release_url"; then
    current_links=$(jq -ce '.assets.links | arrays' "$response")
else
    status=$?
    ((status == 3)) || exit "$status"
fi

request PUT "$package_url/$name" --upload-file "dist/$name"
link=$(jq -cn --arg name "$name" --arg url "$package_url/$name" \
    '{name: $name, url: $url, link_type: "package"}')

if [[ -z "$current_links" ]]; then
    payload=$(jq -cn --arg tag "$CI_COMMIT_TAG" --argjson link "$link" \
        '{tag_name: $tag, name: $tag, assets: {links: [$link]}}')
    request POST "$project_url/releases" --header 'Content-Type: application/json' --data "$payload"
    exit
fi

link_id=$(jq -r --arg name "$name" \
    '.[] | select(.name == $name) | .id' <<< "$current_links")
link_url="$release_url/assets/links"
if [[ -n "$link_id" ]]; then
    request PUT "$link_url/$link_id" --header 'Content-Type: application/json' --data "$link"
else
    request POST "$link_url" --header 'Content-Type: application/json' --data "$link"
fi
