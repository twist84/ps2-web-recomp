#!/usr/bin/env bash
# Lets a built ps2ctl and launcher replace themselves with a newer version from a
# local repository. Moves the checkout to a branch of its own, so it is for CI:
#     tests/update_itself.sh build/workbench
set -euo pipefail
build=$1
suffix=; [ "${OS:-}" = Windows_NT ] && suffix=.exe
online=$(mktemp -d)/online.git
export GIT_AUTHOR_NAME=CI GIT_AUTHOR_EMAIL=ci@example.com GIT_COMMITTER_NAME=CI GIT_COMMITTER_EMAIL=ci@example.com

git switch -q -c update-itself
git clone -q --bare . "$online"
git remote add update-itself "$online"
echo '// Newer' >> host/launcher_image.cpp
git commit -q -a -m "Newer version"
git push -q update-itself update-itself
git reset -q --hard HEAD~1
git fetch -q update-itself
git branch -q -u update-itself/update-itself

"$build/ps2ctl$suffix" update --check | tee check.txt
grep -q "^Update: 1 change" check.txt && grep -q "^Newer version" check.txt
rm check.txt
"$build/ps2ctl$suffix" update
[ ! -e "$build/update-pending.txt" ]
[ -e "$build/ps2ctl$suffix" ] && [ -e "$build/ps2launcher$suffix" ]
"$build/ps2ctl$suffix" update --check | grep "^Current version"
