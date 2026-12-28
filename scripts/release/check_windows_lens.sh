#!/bin/sh
# Run the staged Windows binaries under Wine, from the exported source root.
# git_test reads HEAD, so give the tests a private repository even when the
# source export has no .git directory. No test files enter the release.
set -eu
root=/work/home/.ns
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP
mkdir -p "$work/nscode/ns_lens" "$work/sample" "$work/lib"
cp Makefile "$work/"
cp sample/ns.png "$work/sample/"
cp -R lib/assets "$work/lib/"
cp -R nscode/ns_lens/ns.mod nscode/ns_lens/src nscode/ns_lens/test "$work/nscode/ns_lens/"
cd "$work"
git init -q -b main
git add Makefile nscode/ns_lens
git -c user.name=Lens -c user.email=lens@example.invalid commit -qm fixture

export WINEPATH='Z:\work\home\.ns\bin;Z:\opt\mingit\cmd;Z:\opt\mingit\ucrt64\bin;Z:\opt\mingit\usr\bin;Z:\opt\mingit\ucrt64\libexec\git-core'
export NS_HOME=Z:/work/home NS_UI_ASSET_ROOT=Z:/work/home/.ns/ref/assets
export GIT_TERMINAL_PROMPT=0 LIBGL_ALWAYS_SOFTWARE=1
if ! timeout -k 10 900 wine "$root/bin/nsc.exe" test nscode/ns_lens >lens.log 2>&1; then
    cat lens.log >&2
    exit 1
fi
# A platform without a PTY or Git may legitimately skip steps on other
# hosts. The Windows release image provides both, so require actual success.
for suite in ignore panel_input terminal_input terminal_shell vcs workspace debug_session debug_register_session; do
    grep -F -- "-- ${suite}_test.ns: PASS --" lens.log || { cat lens.log >&2; exit 1; }
done
if grep -E 'skip no pty|skip shell|git unavailable|skipped .no local debug backend' lens.log; then
    echo 'Windows Lens skipped a required backend' >&2
    exit 1
fi
grep '^suites:' lens.log
