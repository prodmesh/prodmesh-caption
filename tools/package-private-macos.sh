#!/bin/bash
# Private, ad-hoc signed candidate only. No credentials, upload, notarization or publication.
set -euo pipefail
cd "$(dirname "$0")/.."
[[ "$(uname -s)" == Darwin && "$(uname -m)" == arm64 ]] || { echo "Requires Apple silicon macOS 26"; exit 1; }
[[ "$(sw_vers -productVersion | cut -d. -f1)" -ge 26 ]] || { echo "Requires macOS 26"; exit 1; }
bash build.sh
app="$PWD/build/ProdMeshCaption.app"
# macdeployqt must carry PortAudio as well as Qt. Refuse the candidate if it did not.
python3 tools/audit-macos-bundle.py "$app"
env -i PATH=/usr/bin:/bin HOME="$HOME" "$app/Contents/MacOS/ProdMeshCaption" --selftest > build/selftest.txt
grep -qx PASS build/selftest.txt
codesign --verify --deep --strict "$app"
mkdir -p private-artifacts
ref=$(git rev-parse --short=12 HEAD)
# Include dirty suffix: this is a private patch over a base, not the unmodified commit.
suffix=""
[[ -z "$(git status --porcelain)" ]] || suffix="-private"
name="ProdMeshCaption-0.1.0-$ref$suffix-macos26-arm64.zip"
ditto -c -k --keepParent "$app" "private-artifacts/$name"
shasum -a 256 "private-artifacts/$name" > "private-artifacts/$name.sha256"
# Tracked diff plus new files: a dirty source identity must be reconstructable.
git diff HEAD --binary > private-artifacts/source.patch
python3 - <<'SOURCE'
from pathlib import Path
import subprocess, zipfile
paths = subprocess.check_output(['git','ls-files','--others','--exclude-standard','-z']).decode().split('\0')
with zipfile.ZipFile('private-artifacts/new-source-files.zip','w',zipfile.ZIP_DEFLATED) as z:
    for name in paths:
        if name and Path(name).is_file(): z.write(name,name)
SOURCE
git status --short > private-artifacts/source-status.txt
echo "Private candidate only. Signing authorization, license selection and installed-app acceptance remain pending."
