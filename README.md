# mvdiff

mvdiff is a C11 tool for diffs, patches, merges, and backports when code moves around. When a function gets moved and a few lines change inside it, mvdiff tracks the move and the inner edit separately. It builds with zero external dependencies and compiles clean under -std=c11 -O2 -Wall -Wextra -Werror.

## Build

```
make
sudo make install
```

This installs mvdiff, the git-merge-mvdiff symlink, and the man page.

## Commands

| command | what it does |
|---|---|
| mvdiff show old.c new.c | show a unified diff with moves |
| mvdiff diff old.c new.c -o change.mvd | write a reversible MVDIFF 2 patch file |
| mvdiff stat old.c new.c | print a move-aware diffstat summary |
| mvdiff apply old.c change.mvd -o out.c | apply a patch forward |
| mvdiff apply -R new.c change.mvd -o out.c | reverse a patch back to the old file |
| mvdiff merge base.c ours.c theirs.c -o out.c | 3-way merge that follows moved blocks |
| mvdiff merge-dirs base/ ours/ theirs/ -o out/ | cross-file 3-way merge across folders |
| mvdiff diff-dirs old/ new/ | find code blocks moved between files |
| mvdiff trace file.c:10-25 from..to | walk a line range through git history |
| mvdiff backport fix --onto target | port a fix commit onto an older branch |
| mvdiff git-install --local | set up git integration for one repo |
| mvdiff git-install --global | set up git integration globally |
| git merge -s mvdiff branch | whole-repo cross-file move-aware merge |

Global flags: -h or --help for help (also mvdiff help and mvdiff <cmd> --help), -v or --version for the version, and -P or --no-pager to skip the pager. Commands that print long output (show, diff-dirs, trace) open a pager automatically on a terminal, checking MVDIFF_PAGER, GIT_PAGER, PAGER, and then less. Color uses --color=auto|always|never or --no-color, and honors NO_COLOR and TERM=dumb.

Pass -i to show for interactive filtering (moves, edits, big moves, or reindented moves). Pass --porcelain to stat for machine-readable key=value counts. On diff, apply, and merge, -o is optional and defaults to stdout; merge also supports writing in place (for example -o ours.c). On trace, from..to is optional and defaults to walking from HEAD. On backport, --onto defaults to HEAD, --exclude can be repeated to skip files, -i lets you review hunks and pick options on missing symbols or renamed variants instead of stopping automatically, and --dry-run checks everything without touching files on disk.

With git-install, mvdiff sets up the merge driver and git difftool -t mvdiff. Add --with-diff to hook git diff into mvdiff git-diff, or --uninstall to remove the config entries. Running git merge -s mvdiff does a whole-repo cross-file merge, reports conflicts on overlapping dual moves instead of guessing, and falls back to Git's default merge on octopus or criss-cross merges, symlinks, submodules, or conflicting binary files.

Parser mode is chosen from the file extension: --indent for .py, .pyi, .yml, .yaml, .coffee, .nim, and .haml, and --braces for everything else. You can pass --braces or --indent on show, diff, stat, apply, and merge to override auto-detection. Binary files are skipped.

## How backport works

When you run mvdiff backport, it parses the exact hunks of the fix commit with git diff -U0 and walks each hunk's context block commit by commit from the fix parent to the target ref (via the merge-base when the two branches diverged). It skips commits that did not touch the tracked file using git rev-list --first-parent. At each hop it follows same-file moves, cross-file moves and splits (using git -M rename hints first), indentation shifts, and strict 1-to-1 identifier renames.

Once a hunk reaches the target, it rewrites the base and fix lines using the composed rename map, un-indents the target window to match, merges with git merge-file -p -q, and restores the target indent. Before writing anything, it checks that:

- all replaced base lines exist in the target window
- a non-empty fix did not silently become a no-op
- the net line delta matches the fix commit
- brace and block-comment balance deltas match for --braces files
- Python block openers (if, def, class, etc.) are followed by a more indented line
- context lines stay in order around every edit, and added lines actually show up in the merged output
- near-tie sibling blocks are refused instead of guessed
- newly used symbols from a split file are still in scope in the target block
- added goto labels exist in the target block
- commits with whole-block moves or overlapping hunks are refused

Backport also checks for missing symbols using time: if the fix introduces an identifier that existed in the fix parent and is missing on the target, it looks up the introducing commit with git log -S. If that commit renamed an older symbol that already exists on the target, backport rewrites to the old name. Otherwise it prints the missing prerequisite commit and exits with code 1.

Exit codes: 0 on success, 1 on conflicts, broken lineage, or a refused backport, and 2 on usage, I/O, or git errors.

## Benchmarks

See docs/benchmarks.md for the diff, merge, and backport test numbers.
