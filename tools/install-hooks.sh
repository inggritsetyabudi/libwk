#!/bin/bash
# Installs the libwk pre-commit hook into this clone's hooks directory.
# Plain git hooks — no Node, no Husky, no new toolchain.
# Usage: bash tools/install-hooks.sh   (from anywhere inside the repo)
# Re-run after tools/hooks/pre-commit changes; the installed copy is a
# snapshot, not a symlink.
set -euo pipefail

REPO_ROOT=$(git rev-parse --show-toplevel)
cd "$REPO_ROOT"

# The hooks directory lives under the common git dir, so this also works
# from a linked worktree (whose .git is a pointer file, not a directory).
COMMON_DIR=$(git rev-parse --git-common-dir)
case "$COMMON_DIR" in
    /*) ;;
    *) COMMON_DIR="$PWD/$COMMON_DIR" ;;
esac
HOOKS_DIR="$COMMON_DIR/hooks"

# All git invocations happen before the install, so nothing can move the
# hooks directory out from under the copy below.
EFFECTIVE=$(git config --get core.hooksPath || true)
if [ -n "$EFFECTIVE" ] && [ "$EFFECTIVE" != "$HOOKS_DIR" ]; then
    echo "warning: core.hooksPath is set to '$EFFECTIVE'; git will look for hooks there, not in $HOOKS_DIR" >&2
    echo "warning: unset it (git config --unset core.hooksPath) or copy pre-commit there yourself" >&2
fi

mkdir -p "$HOOKS_DIR"
cp tools/hooks/pre-commit "$HOOKS_DIR/pre-commit"
chmod +x "$HOOKS_DIR/pre-commit"
if [ ! -x "$HOOKS_DIR/pre-commit" ]; then
    echo "error: the installed hook is gone from $HOOKS_DIR right after copying" >&2
    echo "error: something else manages that directory (check core.hooksPath, or a tool that quarantines .git/hooks)" >&2
    exit 1
fi
echo "installed: $HOOKS_DIR/pre-commit"

# Verify the installed hook runs cleanly on the current index.
if "$HOOKS_DIR/pre-commit"; then
    echo "verified: hook runs clean on the current index"
else
    echo "note: hook reported problems with the current index (see above); fix them, or commit with --no-verify" >&2
fi
