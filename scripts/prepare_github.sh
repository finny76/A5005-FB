#!/usr/bin/env bash
# Makes this folder ready to push to GitHub: checks that nothing of Yamaha's (firmware, dumps, samples, disk images) or any other
# file that does not belong is in it, sets the git repository up (a new one, or the one already here), commits, and pushes when
# asked.  Run it from the repository's top folder (where CMakeLists.txt is), in Linux, WSL or macOS:
#
#   bash scripts/prepare_github.sh -r https://github.com/OWNER/A-Series.git              check, then commit
#   bash scripts/prepare_github.sh -r https://github.com/OWNER/A-Series.git --push       ... and push
#   bash scripts/prepare_github.sh --check                                               only the checks, nothing changes
#
# Options:
#   -r URL         the GitHub repository (origin is set to it; https://github.com/... or git@github.com:...)
#   -b BRANCH      the branch (default: the current one, or main for a new repository)
#   -m MESSAGE     the commit message (default: "A-Series <version>")
#   --push         push the branch afterwards (and a tag with --tag)
#   --tag          also tag the commit v<version> (ASERIES_VERSION in plugin/CMakeLists.txt): pushing the tag makes the
#                  "Plug-ins" workflow build every platform and attach the zips to that release
#   --check        only check; change nothing
#
# Pushing with a token over https: the token needs the "workflow" scope (classic token: repo + workflow; fine-grained: Contents
# and Workflows, read and write), because the repository has .github/workflows/plugins.yml - without it GitHub refuses the push.
set -euo pipefail

remote= branch= message= push=0 tag=0 check=0
while [ $# -gt 0 ]; do
  case $1 in
    -r) remote=$2; shift 2 ;;
    -b) branch=$2; shift 2 ;;
    -m) message=$2; shift 2 ;;
    --push) push=1; shift ;;
    --tag) tag=1; shift ;;
    --check) check=1; shift ;;
    -h|--help) sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1 (--help lists them)" >&2; exit 2 ;;
  esac
done

say()  { printf '%s\n' "$*"; }
ok()   { printf '  ok    %s\n' "$*"; }
warn() { printf '  WARN  %s\n' "$*"; warnings=$((warnings + 1)); }
bad()  { printf '  FAIL  %s\n' "$*"; failures=$((failures + 1)); }
warnings=0 failures=0

[ -f CMakeLists.txt ] && [ -f plugin/CMakeLists.txt ] && [ -d src ] ||
  { echo "run this from the A-Series repository's top folder (where CMakeLists.txt is)" >&2; exit 2; }
command -v git >/dev/null || { echo "git is not installed" >&2; exit 2; }
version=$(sed -n 's/^set(ASERIES_VERSION \([0-9.]*\)).*/\1/p' plugin/CMakeLists.txt)
homepage=$(sed -n 's/^set(ASERIES_HOMEPAGE "\([^"]*\)".*/\1/p' plugin/CMakeLists.txt)
clap_id=$(sed -n 's/.*CLAP_ID "\([^"]*\)".*/\1/p' plugin/CMakeLists.txt)

# ---- the files that would go to GitHub: everything here that .gitignore does not exclude
if [ -d .git ]; then
  files=$(git ls-files -co --exclude-standard)
else                                                  # (no repository yet: ask a throwaway one, nothing is written here)
  tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
  git init -q "$tmp/r"
  files=$(git --git-dir="$tmp/r/.git" --work-tree=. ls-files -co --exclude-standard)
fi
say "A-Series $version: $(printf '%s\n' "$files" | grep -c .) files would be in the repository"
say ""
say "Checks"

# 1. nothing of Yamaha's and no personal data: firmware, EEPROMs, dumps, samples, disk / CD images, zips, INTERNAL disks
yamaha=$(printf '%s\n' "$files" | grep -iE '\.(pgm|rom|bin|eep|syx|hds|img|ima|iso|cue|ccd|sub|nrg|wav|aif|aiff|smp|zip|7z|rar|lock)$|(^|/)(0475|a4000_app|a5000_app|INTERNAL)[^/]*$' || true)
if [ -n "$yamaha" ]; then
  bad "firmware, dumps, samples or disk images (they stay out of the repository; move them elsewhere or add them to .gitignore):"
  printf '%s\n' "$yamaha" | sed 's/^/          /'
else ok "no firmware, dumps, samples, disk images or zips"; fi

# 2. nothing big: GitHub refuses files over 100 MB and warns over 50 MB; here anything over 2 MB is a surprise
big=$(printf '%s\n' "$files" | while IFS= read -r f; do
        [ -f "$f" ] && s=$(wc -c < "$f") && [ "$s" -gt 2000000 ] && printf '%s (%s MB)\n' "$f" $((s / 1000000)); done || true)
if [ -n "$big" ]; then bad "files over 2 MB (build output or data that does not belong?):"; printf '%s\n' "$big" | sed 's/^/          /'
else ok "no file over 2 MB"; fi

# 3. no build output (web/aseries.wasm included: web/build_wasm.sh makes it), editor or OS clutter, secrets
junk=$(printf '%s\n' "$files" | grep -E '(^|/)(build[^/]*|out|_deps|CMakeFiles|node_modules|\.vs|\.vscode|\.idea|__pycache__)/|(^|/)(\.DS_Store|Thumbs\.db|desktop\.ini|CMakeCache\.txt|.*\.wasm|.*\.o|.*\.obj|.*\.a|.*\.so|.*\.dll|.*\.exe|.*\.vst3|.*\.clap|.*\.component|.*\.orig|.*\.rej|.*~|\.env.*|.*\.pem|.*\.key|id_rsa.*|\.git-credentials)$' || true)
if [ -n "$junk" ]; then bad "build output, clutter or secrets:"; printf '%s\n' "$junk" | sed 's/^/          /'
else ok "no build output, clutter or secrets"; fi

# 4. what the workflow and the build need
need="LICENSE NOTICE.md README.md README_Technical.md docs/images/a5005.png .github/workflows/plugins.yml scripts/package_plugins.sh plugin/dist/README-common.txt plugin/dist/licenses/GPL-3.0.txt
      cmake/clang-mingw-w64-x86_64.cmake third_party/s-mu2000/LICENSE"
missing=
for f in $need; do printf '%s\n' "$files" | grep -qx "$f" || missing="$missing $f"; done
[ -z "$missing" ] && ok "the workflow, packaging and licences are there" || bad "missing:$missing"

# 5. no unfinished merges or patches
conflict=$(printf '%s\n' "$files" | while IFS= read -r f; do [ -f "$f" ] && grep -lE '^(<<<<<<<|>>>>>>>) ' "$f" 2>/dev/null; done || true)
[ -z "$conflict" ] && ok "no conflict markers" || bad "conflict markers in: $conflict"

# 6. the GitHub address in the plug-in (Settings' "A-Series on GitHub", the CLAP id) against the repository's
if [ -n "$remote" ]; then repo_url=$remote
elif [ -d .git ]; then repo_url=$(git remote get-url origin 2>/dev/null || true)
else repo_url=; fi
if [ -n "$repo_url" ]; then
  page=$(printf '%s' "$repo_url" | sed -E 's#^git@github\.com:#https://github.com/#; s#\.git$##; s#/$##')
  if [ "$page" = "$homepage" ]; then ok "Settings links to $page"
  else warn "Settings' \"A-Series on GitHub\" goes to $homepage, the repository is $page: change ASERIES_HOMEPAGE in plugin/CMakeLists.txt"; fi
  owner=$(printf '%s' "$page" | sed -E 's#https://github\.com/([^/]+)/.*#\1#' | tr 'A-Z' 'a-z')
  case $clap_id in *".$owner."*) ok "CLAP id $clap_id" ;;
    *) warn "CLAP id $clap_id does not name the owner \"$owner\" (hosts know a CLAP by its id: settle it before the first release)" ;; esac
else
  warn "no GitHub address yet (-r URL): Settings links to $homepage"
fi
[ -f LICENSE ] || [ -f LICENSE.md ] || [ -f COPYING ] ||
  warn "no LICENSE file at the top: GitHub shows the repository as unlicensed (the third-party licences are in plugin/dist/licenses)"

say ""
if [ $failures -gt 0 ]; then say "$failures check(s) failed: nothing was changed."; exit 1; fi
if [ $check = 1 ]; then say "Checks passed ($warnings warning(s)); --check: nothing was changed."; exit 0; fi

# ---- the repository
say "Repository"
chmod +x scripts/*.sh 2>/dev/null || true
if [ ! -d .git ]; then
  git init -q -b "${branch:-main}"
  ok "a new repository, branch ${branch:-main}"
fi
git config core.autocrlf false 2>/dev/null || true          # (.gitattributes decides line endings)
if [ -z "$(git config user.name || true)" ] || [ -z "$(git config user.email || true)" ]; then
  say "  git does not know who you are yet; set it once and run this again:"
  say "    git config --global user.name \"Your Name\""
  say "    git config --global user.email \"you@example.com\"   (or your GitHub noreply address)"
  exit 1
fi
cur=$(git symbolic-ref --short -q HEAD || echo main)
if [ -n "$branch" ] && [ "$branch" != "$cur" ]; then
  if git rev-parse -q --verify HEAD >/dev/null; then git checkout -q -B "$branch"; else git symbolic-ref HEAD "refs/heads/$branch"; fi
  cur=$branch
fi
if [ -n "$remote" ]; then
  if git remote get-url origin >/dev/null 2>&1; then git remote set-url origin "$remote"; else git remote add origin "$remote"; fi
  ok "origin: $remote"
fi

git add -A
git update-index --chmod=+x scripts/*.sh 2>/dev/null || true
# the same check on what is really staged (a .gitignore of another folder, or a file added with git add -f before)
staged=$(git diff --cached --name-only --diff-filter=ACMR | grep -iE '\.(pgm|rom|bin|eep|syx|hds|img|iso|wav|aif|aiff|smp|zip)$|(^|/)(0475|a4000_app|a5000_app)' || true)
if [ -n "$staged" ]; then
  git reset -q -- $staged
  bad "these were staged but must not be pushed; unstaged them (remove them with git rm --cached if they are in an older commit):"
  printf '%s\n' "$staged" | sed 's/^/          /'
  exit 1
fi
if [ $tag = 1 ] && git rev-parse -q --verify "refs/tags/v$version" >/dev/null &&
   { ! git diff --cached --quiet || [ "$(git rev-parse "v$version^{commit}")" != "$(git rev-parse HEAD)" ]; }; then
  git reset -q
  bad "tag v$version is on an earlier commit: raise ASERIES_VERSION in plugin/CMakeLists.txt first (nothing was committed)"
  exit 1
fi
if git diff --cached --quiet; then
  ok "nothing new to commit (branch $cur)"
else
  n=$(git diff --cached --name-only | grep -c .)
  git commit -q -m "${message:-A-Series $version}"
  ok "committed $n file(s) on $cur: $(git log -1 --format='%h %s')"
fi
if [ $tag = 1 ]; then
  if git rev-parse -q --verify "refs/tags/v$version" >/dev/null; then
    ok "tag v$version is here already"
  else git tag -a "v$version" -m "A-Series $version"; ok "tagged v$version"; fi
fi

if [ $push = 1 ]; then
  git remote get-url origin >/dev/null 2>&1 || { echo "no origin to push to: give -r URL" >&2; exit 1; }
  say ""
  say "Pushing $cur to $(git remote get-url origin)"
  git push -u origin "$cur"
  [ $tag = 1 ] && git push origin "v$version"
  say ""
  say "Done.  On GitHub: Actions -> Plug-ins -> Run workflow builds the plug-ins$([ $tag = 1 ] && echo "; the tag v$version is building them now, for its release")."
else
  say ""
  say "Ready.  To push:  git push -u origin $cur$([ $tag = 1 ] && echo "  &&  git push origin v$version")"
  say "(or run this again with --push).  A token over https needs the \"workflow\" scope: see the top of this script."
fi
[ $warnings -gt 0 ] && say "$warnings warning(s) above." || true
