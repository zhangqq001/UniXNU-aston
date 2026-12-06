#!/usr/bin/env bash
# Bootstrap OnePlus Ace 3 (PJE110 / aston) UniXNU iOS 27 workspace on a fresh cloud Linux machine.
set -euo pipefail

REPO_URL="${REPO_URL:-https://github.com/zhangqq001/UniXNU-aston.git}"
BRANCH="${BRANCH:-slot-a-android}"
WORKDIR="${WORKDIR:-$HOME/ios27-ace3}"
MIRROR_UPSTREAM="${MIRROR_UPSTREAM:-https://github.com/UniXNU/UniXNU.git}"

echo "=== [1/4] Checking tools ==="
MISSING=()
for cmd in git gh python3 clang mtype zip unzip sha256sum; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        MISSING+=("$cmd")
    fi
done

if [ "${#MISSING[@]}" -gt 0 ]; then
    echo "Missing tools: ${MISSING[*]}"
    if command -v apt-get >/dev/null 2>&1; then
        SUDO=""
        [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1 && SUDO="sudo"
        echo "Installing missing packages via apt-get..."
        $SUDO apt-get update -y
        $SUDO apt-get install -y git gh python3 clang mtools zip unzip coreutils || true
    fi
fi

echo "=== [2/4] GitHub CLI / Git authorization check ==="
if ! gh auth status >/dev/null 2>&1; then
    cat <<'EOF'
GitHub CLI is not authenticated yet on this cloud environment.
Run the following interactive commands once to authorize:
  gh auth login -p https -w
  gh auth setup-git
EOF
    exit 2
fi
gh auth setup-git || true
git config --global user.name "${GIT_AUTHOR_NAME:-zhangqq001}"
git config --global user.email "${GIT_AUTHOR_EMAIL:-zhangqq001@users.noreply.github.com}"

echo "=== [3/4] Cloning / updating UniXNU-aston ($BRANCH) ==="
mkdir -p "$WORKDIR"
cd "$WORKDIR"
if [ ! -d UniXNU-aston/.git ]; then
    git clone -b "$BRANCH" "$REPO_URL" UniXNU-aston
    git -C UniXNU-aston remote add myfork "$REPO_URL" || true
else
    git -C UniXNU-aston fetch origin "$BRANCH"
    git -C UniXNU-aston checkout "$BRANCH"
fi

if [ ! -d UniXNU/.git ]; then
    git clone --depth 1 "$MIRROR_UPSTREAM" UniXNU || true
fi

echo "=== [4/4] Verifying host checks and GitHub repository state ==="
python3 UniXNU-aston/scripts/check-aston-sideload-host.py
python3 UniXNU-aston/scripts/check-aston-gauge-host.py || true
python3 UniXNU-aston/scripts/check-boot-watchdog-policy.py || true

echo "GitHub Actions caches (verify data seed cache exists):"
gh api repos/zhangqq001/UniXNU-aston/actions/caches --jq '.actions_caches[] | "\(.ref) | \(.key)"'
echo "Remaining package.yml runs:"
gh run list --repo zhangqq001/UniXNU-aston --workflow package.yml -L 5 --json databaseId,status,conclusion,headBranch
echo "CLOUD_BOOTSTRAP_READY workdir=$WORKDIR/UniXNU-aston"
