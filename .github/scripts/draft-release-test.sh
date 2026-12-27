#!/bin/sh
# Runs draft-release.sh with a stand-in for gh and compares the calls the
# script makes with the calls it should make. Nothing reaches GitHub.
#
#     sh draft-release-test.sh [FOLDER]
#
# FOLDER is a place for the files of the run. Without FOLDER, the test makes
# a temporary folder and removes it at the end.
#
# Most cases run a copy of the script in a made-up project with a
# debian/changelog and a README of its own, so the notes compared stay the
# same from version to version. The last case runs the script on the files
# of the project the test is in.
#
# This file is the same in every project that uses it.
set -u
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
if [ $# -ge 1 ]; then
    mkdir -p "$1"
    run=$(cd "$1" && pwd)
else
    run=$(mktemp -d)
    trap 'rm -r "$run"' EXIT
fi
failed=0

# The script under test runs the gh found first on PATH. That has to be the
# stand-in.
found=$(PATH="$here/stand-ins:$PATH" command -v gh)
[ "$found" = "$here/stand-ins/gh" ] ||
    { echo "!! the gh on PATH is $found, and the stand-in was expected"; exit 1; }

mkdir -p "$run/project/.github/scripts" "$run/project/debian" "$run/gh-config"
cp "$here/draft-release.sh" "$run/project/.github/scripts/"
: > "$run/package.deb"
cat > "$run/project/debian/changelog" <<'EOF'
some-package (2.3.4) trixie; urgency=medium

  * The program shows the first change of this version, on a line long
    enough to go on.
  * The program shows the second change.

 -- Someone <someone@example.org>  Fri, 01 Jan 2027 00:00:00 +0000

some-package (2.3.3) trixie; urgency=medium

  * The program leaves out a change of an older version.

 -- Someone <someone@example.org>  Thu, 31 Dec 2026 00:00:00 +0000
EOF
cat > "$run/project/README.md" <<'EOF'
# Some package

A sentence about installing that is no heading.

## Installing on Debian 13

### Installing something else
EOF

# run_script SCRIPT RELEASE TAG PACKAGE [NAME]: runs a script with the
# stand-in and keeps the calls of gh. The names the CI sets are taken away,
# so the test gives the same result in the CI and outside it.
run_script() {
    under_test=$1
    release=$2
    shift 2
    : > "$run/calls.txt"
    (
        unset GITHUB_REPOSITORY GITHUB_SERVER_URL
        PATH="$here/stand-ins:$PATH" CALLS="$run/calls.txt" RELEASE="$release" \
            GH_REPO=someone/some-package GH_CONFIG_DIR="$run/gh-config" \
            sh "$under_test" "$@" > "$run/said.txt" 2>&1 < /dev/null
    )
}

# try LABEL RELEASE STATUS TAG PACKAGE [NAME]: runs the copy of the script
# and compares its exit status with STATUS, and its calls of gh with the
# calls given on standard input.
try() {
    label=$1
    state=$2
    expected=$3
    shift 3
    cat > "$run/$label.expected"
    run_script "$run/project/.github/scripts/draft-release.sh" "$state" "$@"
    status=$?
    sed "s|$run|RUN|g" "$run/calls.txt" > "$run/$label.calls"
    if [ "$status" -ne "$expected" ]; then
        echo "!! $label: the script ended with status $status, and $expected was expected"
        cat "$run/said.txt"
        failed=1
    elif ! diff -u "$run/$label.expected" "$run/$label.calls"; then
        echo "!! $label: the calls of gh are not the calls expected"
        failed=1
    else
        echo "ok $label"
    fi
}

try a-new-tag none 0 v2.3.4 "$run/package.deb" <<'EOF'
gh [release] [view] [v2.3.4] [--json] [isDraft] [--jq] [.isDraft]
gh [release] [create] [v2.3.4] [RUN/package.deb] [--draft] [--verify-tag] [--title] [some-package 2.3.4] [--notes] [- The program shows the first change of this version, on a line long
  enough to go on.
- The program shows the second change.

See the [README](https://github.com/someone/some-package#installing-on-debian-13) for install instructions.]
EOF

try a-name-for-the-title none 0 v2.3.4 "$run/package.deb" "Some Package" <<'EOF'
gh [release] [view] [v2.3.4] [--json] [isDraft] [--jq] [.isDraft]
gh [release] [create] [v2.3.4] [RUN/package.deb] [--draft] [--verify-tag] [--title] [Some Package 2.3.4] [--notes] [- The program shows the first change of this version, on a line long
  enough to go on.
- The program shows the second change.

See the [README](https://github.com/someone/some-package#installing-on-debian-13) for install instructions.]
EOF

# With --show, the script prints the release and calls gh for nothing.
try a-rehearsal published 0 --show "$run/package.deb" "Some Package" < /dev/null
sed "s|$run|RUN|g" "$run/said.txt" > "$run/a-rehearsal.said"
if ! diff -u - "$run/a-rehearsal.said" <<'EOF'
For the tag v2.3.4, the release job would make this draft.

Title: Some Package 2.3.4
Package: RUN/package.deb
Notes:

- The program shows the first change of this version, on a line long
  enough to go on.
- The program shows the second change.

See the [README](https://github.com/someone/some-package#installing-on-debian-13) for install instructions.
EOF
then
    echo "!! a-rehearsal: the release printed is not the release expected"
    failed=1
fi

try a-tag-with-a-draft draft 0 v2.3.4 "$run/package.deb" <<'EOF'
gh [release] [view] [v2.3.4] [--json] [isDraft] [--jq] [.isDraft]
gh [release] [upload] [v2.3.4] [RUN/package.deb] [--clobber]
EOF

try a-tag-with-a-published-release published 1 v2.3.4 "$run/package.deb" <<'EOF'
gh [release] [view] [v2.3.4] [--json] [isDraft] [--jq] [.isDraft]
EOF

try a-tag-of-another-version none 1 v2.3.5 "$run/package.deb" < /dev/null

try a-package-that-does-not-exist none 1 v2.3.4 "$run/missing.deb" < /dev/null

echo "# Some package" > "$run/project/README.md"
try a-readme-without-install-steps none 1 v2.3.4 "$run/package.deb" <<'EOF'
gh [release] [view] [v2.3.4] [--json] [isDraft] [--jq] [.isDraft]
EOF

# The files of the project itself: the script finds a version in
# debian/changelog and a heading for the install steps in the README.
version=$(head -n 1 "$repo/debian/changelog" | cut -d'(' -f2 | cut -d')' -f1)
if ! run_script "$here/draft-release.sh" none "v$version" "$run/package.deb" "The Project"; then
    echo "!! the files of the project: the script failed"
    cat "$run/said.txt"
    failed=1
elif ! grep -qF "[--title] [The Project $version]" "$run/calls.txt"; then
    echo "!! the files of the project: the title does not hold version $version"
    failed=1
elif ! grep -qE '^See the \[README\]\(https://github.com/someone/some-package#install[a-z0-9-]*\) for install instructions\.\]$' "$run/calls.txt"; then
    echo "!! the files of the project: the notes do not link to install steps of the README"
    failed=1
else
    echo "ok the files of the project"
fi

exit $failed
