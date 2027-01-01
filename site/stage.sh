#!/bin/sh
set -eu

if [ "$#" -ne 1 ] || [ -z "$1" ]; then
    printf 'Usage: sh site/stage.sh OUTPUT_DIRECTORY\n' >&2
    exit 1
fi

mkdir -p "$1/assets"
output=$(cd "$1" && pwd)
cd "$(dirname "$0")"
mkdir -p "$output/screens"
cp screens/cdm-light.png screens/cdm-dark.png "$output/screens/"
cp index.html styles.css downloads.js interface.js "$output/"
mkdir -p "$output/docs"
cp docs/*.html docs/docs.css docs/docs.js docs/search-index.json "$output/docs/"
cp ../resources/cdm.svg ../assets/fonts/Inter-Regular.ttf \
    ../assets/fonts/Inter-SemiBold.ttf ../assets/fonts/JetBrainsMono-Regular.ttf \
    ../assets/fonts/LICENSE-Inter.txt ../assets/fonts/LICENSE-JetBrainsMono.txt \
    "$output/assets/"
