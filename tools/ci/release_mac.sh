#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 tvjay
# Puts the Mac download on the version's one release: release_mac.sh <tag> <folder with the DMG> [title]
# Without a release for the tag yet, makes a draft with packaging/release-notes.md. Needs gh and GH_TOKEN.
set -euo pipefail
TAG="$1" DIR="$2" TITLE="${3:-WebKeyer ${1#v}}"
if gh release view "$TAG" >/dev/null 2>&1; then
  gh release upload "$TAG" "$DIR"/* --clobber
  echo "added to the release $TAG"
else
  gh release create "$TAG" "$DIR"/* --draft --title "$TITLE" --notes-file packaging/release-notes.md
  echo "made a draft release $TAG"
fi
