#!/bin/sh
# Prints "<name> <bytes>" of a published release's SDK archive for one target, read from the release's
# metadata (the asset's name and size), for check 14's size budget (docs/ReleaseProcess.md).
#
# usage: previous-sdk-size.sh <repository> <release-tag> <triple>
#
# The budget fails closed: with no tag, no GitHub CLI, no reachable release metadata, no such asset, or a size
# that is not a number, this prints why on standard error and exits 1, so no archive passes a budget that
# could not be read. Nothing is downloaded.
set -eu

die() { echo "previous-sdk-size: $*" >&2; exit 1; }

[ "$#" -eq 3 ] || die "usage: previous-sdk-size.sh <repository> <release-tag> <triple>"
repository=$1
tag=$2
triple=$3
[ -n "$tag" ] || die "there is no previous published release to measure the size budget against"
command -v gh > /dev/null 2>&1 || die "the GitHub CLI is needed to read the metadata of $tag"
name="neura-sdk-${tag#v}-$triple.tar.gz"
size=$(gh release view "$tag" --repo "$repository" --json assets \
    --jq ".assets[] | select(.name == \"$name\") | .size") || die "cannot read the metadata of release $tag in $repository"
[ -n "$size" ] || die "release $tag has no asset named $name"
case "$size" in
    *[!0-9]* | 0*) die "the size of $name in release $tag is not a positive number: $size" ;;
esac
printf '%s %s\n' "$name" "$size"
