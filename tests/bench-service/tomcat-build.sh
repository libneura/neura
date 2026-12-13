#!/bin/sh
# Reproducible pinned Java W1 build; fetching and compiling are distinct.
set -eu
src=$(CDPATH='' cd "$(dirname "$0")" && pwd)
if [ "$#" -ne 2 ]; then
    printf '%s\n' 'usage: sh tomcat-build.sh fetch|build DIR' >&2
    exit 2
fi
action=$1
mkdir -p "$2"
cd "$2"
repo=https://repo.maven.apache.org/maven2/org/apache/tomcat
version=11.0.30
core=tomcat-embed-core-$version.jar
api=tomcat-annotations-api-$version.jar
case $action in
    fetch)
        # Do not replace a previously verified local dependency.
        [ -f "$core" ] || curl -fsS --connect-timeout 10 "$repo/embed/tomcat-embed-core/$version/$core" -o "$core"
        [ -f "$api" ] || curl -fsS --connect-timeout 10 "$repo/tomcat-annotations-api/$version/$api" -o "$api"
        sha256sum -c "$src/tomcat.sha256"
        ;;
    build)
        sha256sum -c "$src/tomcat.sha256"
        mkdir -p classes
        "${JAVAC:-javac}" --release 21 -cp "$core:$api" -d classes "$src/Info.java" "$src/TomcatInfo.java"
        ;;
    *)
        printf '%s\n' "unknown action: $action" >&2
        exit 2
        ;;
esac
