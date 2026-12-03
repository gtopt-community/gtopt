---
name: gtopt-contribute
description: Prepare a bug report, a feature request or a pull request for the public gtopt repository (gtopt-community/gtopt) with the gh CLI - collect versions and a minimal public reproducer, sanitize it, follow the repository templates, CONTRIBUTING.md and the CLA, and post only after the user approves the full draft. Use when the user found a bug, wants a feature, or wants to send a change to gtopt.
---

# Contribute back to gtopt

Target: `gtopt-community/gtopt` on GitHub, default branch `master`.

## Rules (always)

1. **Nothing is posted automatically.** Show the full draft (title,
   body, every attached or committed file) and post only after an
   explicit OK from the user.
2. **The user logs in.** `gh auth status` tells whether gh is logged
   in; if not, the user runs `gh auth login` themselves. Never ask for,
   type or store a token or password.
3. **Sanitize** every text and file before showing the draft:
   - no private case data, and no operator data whose source does not
     allow redistribution: the reproducer is a small synthetic case or
     a public one (bundled `cases/`, `gtopt-cases`);
   - no home paths (`/home/<user>/...` becomes `~/...` or a relative
     path), host names, user names, e-mail addresses, IP addresses,
     keys or tokens, licence files;
   - log excerpts: only the relevant lines.
4. Search first: `gh issue list -R gtopt-community/gtopt --search "<words>"`.
   If an issue exists, propose a comment there instead.

## Bug report

The repository's bug template asks for: gtopt version / commit, solver
backend, OS / compiler, what happened (command, input case or minimal
JSON, log excerpt) and what was expected. Collect:

```bash
gtopt --version
gtopt --solvers 2>/dev/null | sed -n '/Available/,/^$/p'
. /etc/os-release && echo "$PRETTY_NAME $(uname -m)"
grep -qi microsoft /proc/sys/kernel/osrelease && echo "WSL2"
```

Reduce the failing case to a minimal reproducer (fewest elements and
blocks that still fail), run it again to confirm, then draft:

```bash
gh issue create -R gtopt-community/gtopt --label bug \
  --title "<short description>" --body-file bug.md
```

Attach the reproducer as a JSON block in the body when it is small;
otherwise ask the user how to share it (a gist they create, or a public
fork branch).

## Feature request

The feature template asks for: problem or use case, proposed solution
(a JSON snippet or formula helps), area (LP/MIP model, solution methods,
input/output formats, converters, solvers and performance, GUI/TUI/web
service, documentation, other), alternatives considered and references
(papers, operator rules, test cases).

```bash
gh issue create -R gtopt-community/gtopt --label enhancement \
  --title "Feature: <short description>" --body-file feature.md
```

## Pull request

Follow `CONTRIBUTING.md` and the pull request template of the
repository:

- Fork and branch from `master`:
  ```bash
  gh repo fork gtopt-community/gtopt --clone
  cd gtopt && git switch -c <topic>
  ```
- Build and test as `CONTRIBUTING.md` says; format the code
  (`clang-format`, `ruff format`); add tests; update the docs when
  user-visible behaviour changes, and add a bullet under
  `## [Unreleased]` in `CHANGELOG.md`.
- Commit with sign-off: `git commit -s -m "<what and why>"`.
- Contributor License Agreement: every contributor must sign `CLA.md`
  before a pull request can be merged (the CLA Assistant check asks on
  the first pull request). Tell the user, and that the copyright stays
  with them; if an employer or university has rights in the work, it
  must agree (Corporate CLA).
- Open the pull request:
  ```bash
  git push -u origin HEAD
  gh pr create -R gtopt-community/gtopt --base master \
    --title "<title>" --body-file pr.md
  ```
  The body follows the template: a summary, then the checklist (CLA,
  signed-off commits, formatting and lints, tests, docs).

Show the diff (`git diff master...HEAD`), the title and the body, and
push or create the pull request only after the user's OK.
