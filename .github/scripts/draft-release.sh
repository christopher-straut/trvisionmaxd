#!/bin/sh
# Makes a draft release on GitHub for a version tag and attaches the package
# the CI built from that tag. The release job of .github/workflows/ci.yml
# runs it:
#
#     draft-release.sh TAG PACKAGE [NAME]
#
# TAG is the version tag, such as v1.0.0, and PACKAGE is the .deb file. The
# title of the release is NAME and the version. Without NAME, the title
# starts with the name of the package. The notes are the changes that
# debian/changelog lists for the version, and a link to the install steps of
# the README. GitHub shows a draft only to the people who can change the
# repository, until one of them publishes it.
#
# For a tag that has a draft already, the script replaces the package of the
# draft and keeps its title and notes. For a tag with a published release,
# the script changes nothing and fails.
#
# With --show in place of TAG, the script prints the release it would make
# for the version in debian/changelog, and calls gh for nothing. The
# rehearse job of the CI runs the script this way for every change, so a
# fault in these steps shows before the day of a release.
#
# The script reads the repository's name from GITHUB_REPOSITORY, which the
# CI sets, or from GH_REPO.
#
# This file is the same in every project that uses it.
set -eu

[ $# -eq 2 ] || [ $# -eq 3 ] || { echo "usage: draft-release.sh TAG PACKAGE [NAME]" >&2; exit 2; }
tag=$1
package=$2
source=$(dirname "$0")/../..

[ -f "$package" ] || { echo "the package $package does not exist" >&2; exit 1; }

name=${3:-$(sed -n '1s/ .*//p' "$source/debian/changelog")}
version=$(sed -n '1s/^[^ ]* (\([^)]*\)).*/\1/p' "$source/debian/changelog")
show=no
if [ "$tag" = --show ]; then
    show=yes
    tag=v$version
fi
[ "$tag" = "v$version" ] ||
    { echo "the tag $tag does not match version $version in debian/changelog" >&2; exit 1; }

if [ $show = no ]; then
    state=$(gh release view "$tag" --json isDraft --jq .isDraft 2>/dev/null) || state=none
    case $state in
    true)
        gh release upload "$tag" "$package" --clobber
        exit 0 ;;
    false)
        echo "the release $tag is published, and its package stays as it is" >&2
        exit 1 ;;
    esac
fi

# The changes of this version: the lines of the newest entry, between its
# heading and its signature.
changes=$(sed -n '2,/^ -- /p' "$source/debian/changelog" |
    sed -e '/^ -- /d' -e 's/^  \* /- /' -e 's/^  //' -e '/./,$!d')

# The first heading of the README that starts with "Install", as GitHub
# names it in a link: small letters, a hyphen for each space.
heading=$(sed -n '/^##* Install/{s/^#* *//p;q;}' "$source/README.md")
[ -n "$heading" ] || { echo "the README has no heading that starts with Install" >&2; exit 1; }
anchor=$(printf '%s' "$heading" | tr 'A-Z ' 'a-z-' | tr -cd 'a-z0-9-')

repository=${GITHUB_REPOSITORY:-${GH_REPO:-}}
[ -n "$repository" ] || { echo "GITHUB_REPOSITORY and GH_REPO are both empty" >&2; exit 1; }
notes="$changes

See the [README](${GITHUB_SERVER_URL:-https://github.com}/$repository#$anchor) for install instructions."

if [ $show = yes ]; then
    printf 'For the tag %s, the release job would make this draft.\n\n' "$tag"
    printf 'Title: %s\nPackage: %s\nNotes:\n\n%s\n' "$name $version" "$package" "$notes"
    exit 0
fi

gh release create "$tag" "$package" --draft --verify-tag --title "$name $version" --notes "$notes"
