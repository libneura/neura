#!/bin/sh
# Helidon and Jetty beside Tomcat: `fetch` and `build` as in ../w2/build.sh, whose DIR
# (with its jars and classes) this uses. Everything of its own goes into DIR/servers.
set -eu
src=$(CDPATH='' cd "$(dirname "$0")" && pwd)
if [ "$#" -ne 2 ]; then
    printf '%s\n' 'usage: sh build.sh fetch|build DIR' >&2
    exit 2
fi
mkdir -p "$2/servers"
cd "$2/servers"
verify() {
    sed 's|  .*/|  |' "$src/jars.sha256" | sha256sum --quiet -c -
}
case $1 in
    fetch)
        while read -r _ path; do
            jar=${path##*/}
            [ -f "$jar" ] || curl -fsS --connect-timeout 10 "https://repo.maven.apache.org/maven2/$path" -o "$jar"
        done < "$src/jars.sha256"
        verify
        ;;
    build)
        verify
        mkdir -p classes
        "${JAVAC:-javac}" --release 21 -cp "../classes:../*:*" -d classes \
            "$src/Service.java" "$src/HelidonServer.java" "$src/JettyServer.java"
        ;;
    *)
        printf '%s\n' "unknown action: $1" >&2
        exit 2
        ;;
esac
