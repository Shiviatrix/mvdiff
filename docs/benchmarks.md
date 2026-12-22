# Benchmarks

All runs were done on an Apple M4 (macOS).

## Diffs (400 commits)

Tested on 100 commits each from git/git (C), pallets/flask (Python, --indent), BurntSushi/ripgrep (Rust), and junegunn/fzf (Go).

| repo | exact | mvdiff ms | git hist ms | mvdiff B | git hist B |
|---|---|---|---|---|---|
| git/git | 100/100 | 312.89 | 955.20 | 75,370 | 120,684 |
| pallets/flask | 100/100 | 273.73 | 936.76 | 167,816 | 234,644 |
| BurntSushi/ripgrep | 100/100 | 309.42 | 939.44 | 160,074 | 211,699 |
| junegunn/fzf | 100/100 | 365.90 | 956.71 | 208,597 | 228,952 |
| total | 400/400 | 1,261.94 | 3,788.11 | 611,857 | 795,979 |

All 400 patches round-tripped forward and backward byte for byte. Total output size was 23.1% smaller than git diff --histogram. Times include process startup per call, which accounts for part of the gap. Files with lots of small scattered moves can still produce larger patches than git diff.

## Merges (11,890 merges across 11 repos)

Scanned 2-parent merges across git/git, libgit2, flask, pytest, cargo, rust-analyzer, moby, prometheus, ember.js, strapi, and express.

| metric | count |
|---|---|
| 2-parent merges scanned | 11,890 |
| single-file merges | 2,840 |
| cross-file candidates | 393 |

Real cases where Git conflicted and mvdiff matched the human merge commit byte for byte:

- pallets/flask 465da9f610a0 (flask/cli.py moved to src/flask/cli.py)
- emberjs/ember.js a47224e6ef

Overlapping dual moves always report a conflict instead of guessing.

## Backport gauntlet (120 commits)

Tested mvdiff backport on 60 non-merge commits from pallets/flask (across the src/ move and sansio split, with --exclude CHANGES.rst) and 60 non-merge commits from git/git (shallow 2,500-commit clone onto e7909b3a90).

| metric | pallets/flask | git/git |
|---|---|---|
| commits tested | 60 | 60 |
| git cherry-pick failed | 44 | 31 |
| mvdiff clean passes | 10 | 1 |
| wins over failed cherry-pick | 2 | 0 |
| silent corruptions | 0 | 0 |
| silent no-ops | 0 | 0 |
| missing prerequisite caught | 0 | 1 |
| broken lineage | 34 | 35 |
| conflicts | 12 | 5 |
| integrity checks caught | 3 | 13 |
| unsupported moves | 0 | 3 |
| crashes | 0 | 0 |
| timeouts (25s) | 0 | 1 |
| avg time | 1.95s | 1.77s |
| median time | 1.01s | 1.07s |

After that run, hunk extraction was moved to git diff -U0 and git_born switched to git log -n 1. All 9 earlier failing reproducers were then re-run under AddressSanitizer and UndefinedBehaviorSanitizer:

| commit | repo | result |
|---|---|---|
| 4ec5266711 | git | exact (55 added, 35 removed) |
| f2063855fb | git | exact (8 added, 4 removed) |
| dcccd99746 | git | matched line counts (29 added, 0 removed) |
| b2faaaec11 | git | exact (136 added, 25 removed) |
| 2e59acb77d | git | stopped safely (exit 1) |
| 887b007ec7 | git | stopped safely (exit 1) |
| 7d5d1874 | flask | stopped safely (exit 1) |
| 65271c10 | flask | stopped safely (exit 1) |
| edebd370 | flask | stopped safely (exit 1, crash fixed) |

Two large Git commits (80221fed80 and 18a8281712) hit the 20s timeout under sanitizers, leaving clean working trees with zero crashes. Also note that on dcccd99746, git diff showed one coalesced hunk at lines 249-289 with the exact (29, 0) line multiset.
