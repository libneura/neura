#!/bin/sh
set -eu
src=$(CDPATH='' cd "$(dirname "$0")" && pwd)
if [ "$#" -ne 2 ]; then
    printf '%s\n' 'usage: sh build.sh fetch|build DIR' >&2
    exit 2
fi
sh "$src/../tomcat-build.sh" "$1" "$2"
cd "$2"
case $1 in
    fetch)
        for path in \
            com/zaxxer/HikariCP/7.0.2/HikariCP-7.0.2.jar \
            org/checkerframework/checker-qual/3.55.1/checker-qual-3.55.1.jar \
            org/postgresql/postgresql/42.7.15/postgresql-42.7.15.jar \
            org/slf4j/slf4j-api/2.0.17/slf4j-api-2.0.17.jar
        do
            jar=${path##*/}
            [ -f "$jar" ] || curl -fsS --connect-timeout 10 "https://repo.maven.apache.org/maven2/$path" -o "$jar"
        done
        sha256sum -c "$src/jdbc.sha256"
        ;;
    build)
        sha256sum -c "$src/jdbc.sha256"
        cp=classes
        for jar in tomcat-embed-core-11.0.30.jar tomcat-annotations-api-11.0.30.jar \
            HikariCP-7.0.2.jar slf4j-api-2.0.17.jar postgresql-42.7.15.jar checker-qual-3.55.1.jar
        do
            cp=$cp:$jar
        done
        "${JAVAC:-javac}" --release 21 -cp "$cp" -d classes "$src/TomcatRecord.java"
        ;;
esac
