---
name: gtopt-team-repo
description: Create, clone and sync a team case repository for gtopt (git + Git LFS for Parquet), with one folder per case, provenance records and review through branches and pull requests. Use when the user wants to share cases with colleagues, set up a team repository, or commit and push case changes.
---

# Team case repository

The workspace is a git repository. A team shares one repository; each
member clones it with `install.sh --ai --team-repo <URL>` (or
`git clone`).

## Layout

```text
cases/<name>/{<name>.json, <name>/ (inputs), README.md, provenance.yml}
.gitattributes      *.parquet (and other large binaries) in Git LFS
AGENTS.md, CLAUDE.md, .claude/skills/   the gtopt assistant package
```

`provenance.yml` example:

```yaml
source: gtopt-cases chile/... (or: own data, converter input path)
converter: plp2gtopt 1.2.0 -i plp_dir -o case -y 1
changes: +100 MW solar at bus b5
date: 2026-11-30
```

## Create a team repository

```bash
cd ~/gtopt-workspace
git lfs install --local
git add .gitattributes .gitignore README.md cases AGENTS.md CLAUDE.md .claude .cursor
git commit -m "Initial gtopt workspace"
# hosted on GitHub, private (the user is logged in with gh auth login):
gh repo create <org>/<name> --private --source . --push
```

Any git host works (GitLab, Gitea, a server over SSH): create the empty
repository there and `git remote add origin <URL> && git push -u origin
HEAD`.

## Daily work

```bash
git pull --rebase
git switch -c case/<name>-<change>
# ... edit, validate, solve ...
git add cases/<name>
git commit -m "<case>: <what changed and why>"
git push -u origin HEAD
gh pr create --fill          # review inside the team
```

- Never push to a shared branch (`main`, `master`) without the user's
  OK; prefer a branch and a pull request.
- `git lfs ls-files` shows the files stored in LFS. Check a large file
  is in LFS before committing it.
- Results (`output/`) are not committed by default (`.gitignore`);
  commit them only when the solver licence allows it.
- Operator data that the source does not allow to redistribute stay
  out of the repository: record the download command in
  `provenance.yml` instead.

## Team server

A shared server (case browser, job queue, per-user access) is planned
as a separate service and is not available yet.
Until then, share cases through this repository.
