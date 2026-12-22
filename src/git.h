#ifndef GIT_INTEGRATION_H
#define GIT_INTEGRATION_H

/* handle git external diff protocol (7 args) or 2-arg fallback */
int cmd_git_ext_diff(int argc, char **argv);

/* configure or remove git merge driver, difftool, and optional diff.external */
int cmd_git_install(int argc, char **argv, const char *argv0);

/* whole-repo cross-file merge strategy (git merge -s mvdiff) */
int cmd_git_merge_strategy(int argc, char **argv);

#endif /* GIT_INTEGRATION_H */
