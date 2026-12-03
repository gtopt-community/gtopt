# gtopt assistant package

The user-facing AI package of gtopt: a prompt and skills that help a
user install gtopt, run and build cases, read the results, and work in a
team, with Claude Code and other agents (Codex, Cursor, Copilot). It is
not for developing gtopt itself.

| Path | What |
|------|------|
| `AGENTS.md` | The assistant prompt, tool-neutral |
| `CLAUDE.md` | Claude Code entry point; imports `AGENTS.md` |
| `skills/gtopt-*/SKILL.md` | Claude Code skills |
| `workspace-template/` | Starting files of a new workspace |
| `VERSION` | Package version, written into the marker blocks |

`install.sh --ai` copies the package into a workspace (default
`~/gtopt-workspace`): `AGENTS.md`, `CLAUDE.md`, `.claude/skills/` and
`.cursor/rules/gtopt.mdc` (generated from `AGENTS.md`). Each installed
file holds the package text inside a marker block:

```text
<!-- gtopt-ai:begin version=...: managed by install.sh --ai; ... -->
...
<!-- gtopt-ai:end -->
```

`install.sh --ai --update` replaces only the text inside the block;
anything the user writes outside it is kept.

See the README section "AI working environment" for the installer.
