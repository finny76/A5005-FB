#!/usr/bin/env bash
# Packs the plug-ins of one build into a release zip with their licences (used by .github/workflows/plugins.yml, as RS7007's):
#   bash scripts/package_plugins.sh <Windows-x64|Linux-x64|macOS> <build dir> [out dir] [A-Series FX build dir]
# -> <out dir>/A-Series-<version>-<platform>.zip (and the folder it was made from).  The version is ASERIES_VERSION in
# plugin/CMakeLists.txt; README.txt (README-<platform>.txt with README-common.txt in it) and SOURCE.txt come from plugin/dist/.
# Run from the repository's top folder.  No firmware, dump or sample goes in: only the binaries, the texts and the licences.
set -euo pipefail
platform=$1; build=$2; out=${3:-out}; fxbuild=${4:-}   # (fxbuild: the same sources configured with -DASERIES_EFFECT=ON: A-Series FX)
version=$(sed -n 's/^set(ASERIES_VERSION \([0-9.]*\)).*/\1/p' plugin/CMakeLists.txt)
name=A-Series-$version-$platform
art=$build/plugin/ASeries_artefacts/Release
dir=$out/$name
[ -e "$dir" ] && { echo "$dir exists already" >&2; exit 1; }
mkdir -p "$dir/licenses"

case $platform in
  Windows-x64) p=windows; bundles=(VST3/A-Series.vst3 CLAP/A-Series.clap) ;;
  Linux-x64)   p=linux;   bundles=(VST3/A-Series.vst3 CLAP/A-Series.clap) ;;
  macOS)       p=macos;   bundles=(VST3/A-Series.vst3 AU/A-Series.component CLAP/A-Series.clap) ;;
  *) echo "unknown platform $platform" >&2; exit 1 ;;
esac
for b in "${bundles[@]}"; do cp -R "$art/$b" "$dir/"; done
if [ -n "$fxbuild" ]; then
  for b in "${bundles[@]}"; do cp -R "$fxbuild/plugin/ASeries_artefacts/Release/${b/A-Series/A-Series FX}" "$dir/"; done
fi

cp plugin/dist/licenses/*.txt "$dir/licenses/"
cp NOTICE.md "$dir/NOTICE.md"                                     # (what the licences in licenses/ cover)
clap=$build/_deps/clap_juce_extensions-src
cp "$clap/LICENSE.md" "$dir/licenses/clap-juce-extensions.txt"
cp "$clap/clap-libs/clap/LICENSE" "$dir/licenses/CLAP.txt"
cp "$clap/clap-libs/clap-helpers/LICENSE" "$dir/licenses/clap-helpers.txt"
if [ $platform = Windows-x64 ]; then
  cp /usr/share/doc/mingw-w64-common/copyright "$dir/licenses/MinGW-w64.txt"
fi

if [ -n "${GITHUB_SHA:-}" ]; then ref="${GITHUB_REF_NAME} (commit ${GITHUB_SHA:0:7})"
else ref="commit $(git rev-parse --short HEAD 2>/dev/null || echo unknown)"; fi
if [ -n "${GITHUB_REPOSITORY:-}" ]; then project="${GITHUB_SERVER_URL:-https://github.com}/$GITHUB_REPOSITORY"
else project=$(git remote get-url origin 2>/dev/null | sed -e 's|^git@github.com:|https://github.com/|' -e 's|\.git$||' || true)
     [ -n "$project" ] || project="(this repository)"; fi
for f in README SOURCE; do
  awk -v common=plugin/dist/README-common.txt '/^@COMMON@$/ { while ((getline l < common) > 0) print l; next } { print }' \
      "plugin/dist/$f-$p.txt" |
    sed -e "s/@VERSION@/$version/g" -e "s|@REF@|$ref|g" -e "s|@PROJECT@|$project|g" > "$dir/$f.txt"
done

if [ $platform = macOS ]; then
  (cd "$out" && ditto -c -k --keepParent "$name" "$name.zip")
else
  (cd "$out" && zip -qry "$name.zip" "$name")
fi
echo "$out/$name.zip"
