#!/bin/bash
set -e
cd -- "$(dirname -- "$0")"

if ! bash ./tools/build-release --root-iso; then
    echo "Error: zsharp build failed! Aborting git commit and push." >&2
    exit 1
fi

git add .
VERSION=$(tr -d '\r' < VERSION)
git commit -m "ZombieOS $VERSION"
git push -u origin main
