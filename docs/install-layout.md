# Install layout, environment scripts and shell setup

`install.sh` puts a whole gtopt install into **one directory**,
`GTOPT_HOME`, and then makes your shell use it.  This page describes the
layout, the environment scripts, the shell setup, uninstalling, the
migration from the old `~/.local` layout, and why it is done this way.
For the installer itself see
[BUILDING.md → One-line installer](../BUILDING.md#one-line-installer)
and `install.sh --help`.

## The layout

| Who installs | `GTOPT_HOME` (the prefix) |
|--------------|---------------------------|
| a normal user (default) | `~/opt/gtopt` |
| root, or `--system` | `/opt/gtopt` |
| `$GTOPT_HOME` already set (e.g. by an earlier install's env script) | that directory |
| `--prefix DIR` | `DIR` (wins over everything) |

Precedence: `--prefix` > `--system` > `$GTOPT_HOME` > the default.

```text
$GTOPT_HOME/
  bin/gtopt                     the solver (or a link into opt/, prebuilt)
  bin/gtopt-env                 prints the line that loads this install
  bin/<tool>                    Python tools launchers (python -I), --python
  bin/cplex, bin/cuopt_cli ...  links to the solver command-line tools
  lib/, lib/gtopt/plugins/      libraries, solver plugins
  lib/libhighs*, include/highs  HiGHS, when install.sh builds it
  lib/gtopt/cuopt/              NVIDIA cuOpt (pip wheel venv), with a GPU
  opt/gtopt-<ver>-linux-x86_64/ the prebuilt release, when used
  share/gtopt/                  data, install manifest
  share/gtopt/venv/             the Python tools venv (--python, --ai)
  share/gtopt/guiservice/       the GUI (--ai)
  share/modulefiles/gtopt       Environment Modules / Lmod modulefile
  env, env.csh, env.fish        environment scripts
  .gtopt-install                marks a dedicated prefix (--uninstall)
```

Nothing is written to `~/.local`, `/usr/local` or `/usr`, except system
packages installed with `apt` (compiler, Boost, Arrow, CBC/CLP, SCIP
`.deb`, ...).  Build caches stay outside the install and are never needed
at run time: the source checkout `~/.cache/gtopt/src` (one per repository:
`--repo URL` uses `~/.cache/gtopt/src-<host_path>`), the CMake helper
venv `~/.cache/gtopt/cmake-venv`, and `uv` when the `--ai` mode installs
it (`~/.cache/gtopt/uv`).  Deleting `~/.cache/gtopt` breaks nothing.

Every dependency `install.sh` builds for gtopt goes into `GTOPT_HOME`:
HiGHS (when the distribution package is older than the pin) is installed
straight into `$GTOPT_HOME/lib` and `include`, not into a
`deps/highs-<ver>` subtree, because the HiGHS plugin's `RUNPATH` already
ends in `$ORIGIN/../..` (= `$GTOPT_HOME/lib`) and the build records the
HiGHS root explicitly (#804), so the plugin identity check sees
exactly the library it was built against.  cuOpt lives in
`$GTOPT_HOME/lib/gtopt/cuopt`.

**No `LD_LIBRARY_PATH`.**  `bin/gtopt` has
`RUNPATH=$ORIGIN:$ORIGIN/../lib` and each plugin `$ORIGIN`, the absolute
solver directory, then `$ORIGIN/../..`
([cmake_local/InstallRpath.cmake](../cmake_local/InstallRpath.cmake));
`ldd` resolves every library with `LD_LIBRARY_PATH` unset.  A moved tree
keeps finding its own libraries; only plugins with an absolute solver
path inside the tree (cuOpt) need a re-install after moving it.

`--legacy-layout` restores the old layout: prefix `/usr/local` (`~/.local`
with `--ai`), venv in `~/.local/share/gtopt/venv`, launchers and GUI
launcher in `~/.local/bin`, no env scripts, no shell setup.  `--venv DIR`
and `--launcher-dir DIR` move only the venv or the launchers.

## Environment scripts

Each install writes three scripts with the same effect, for the three
shell families:

| Script | Shells | Self-locating (a moved install works) |
|--------|--------|---------------------------------------|
| `$GTOPT_HOME/env` | sh, bash, zsh, dash, ksh | bash, zsh, ksh93; others use the install path |
| `$GTOPT_HOME/env.csh` | csh, tcsh | no (csh cannot tell which file it sources) |
| `$GTOPT_HOME/env.fish` | fish | yes |

Each exports `GTOPT_HOME`, puts `$GTOPT_HOME/bin` first on `PATH` and,
when the install has `share/man`, on `MANPATH` (keeping the system
default).  Sourcing one twice adds nothing twice.

```sh
. ~/opt/gtopt/env                         # sh, bash, zsh, dash, ksh
source ~/opt/gtopt/env.csh                # csh, tcsh
source ~/opt/gtopt/env.fish               # fish
eval "$(~/opt/gtopt/bin/gtopt-env)"       # like `brew shellenv` ($SHELL)
~/opt/gtopt/bin/gtopt-env fish | source   # fish
module use ~/opt/gtopt/share/modulefiles  # Environment Modules / Lmod
module load gtopt
```

Use them in job scripts (Slurm, PBS, cron), containers and CI, or from a
site's module tree.

## Shell setup

`--shell-setup MODE` (default `rc` for the default prefix, `scripts` for
a side install, see below):

- `rc`: write the env scripts and **one marked block** into the rc file
  of your preferred shell (`$SHELL`, else your login shell from
  `getent passwd`).  The block only sources the env script, so the rc file
  never holds PATH logic:

  | Shell | File | Line inside the block |
  |-------|------|-----------------------|
  | bash | `~/.bashrc` | `if [ -f '…/env' ]; then . '…/env'; fi` |
  | zsh | `${ZDOTDIR:-~}/.zshrc` | same |
  | tcsh | `~/.tcshrc` (`~/.cshrc` when only that exists) | `if ( -f '…/env.csh' ) source '…/env.csh'` |
  | csh | `~/.cshrc` | same |
  | fish | `~/.config/fish/conf.d/gtopt.fish` | `if test -f '…/env.fish'; source '…/env.fish'; end` |
  | other | `~/.profile` (with a message) | the sh line |

  ```sh
  # >>> gtopt >>>
  # gtopt (GTOPT_HOME=/home/you/opt/gtopt), written by install.sh: re-running it
  # replaces this block; install.sh --uninstall removes it.
  if [ -f '/home/you/opt/gtopt/env' ]; then . '/home/you/opt/gtopt/env'; fi
  # <<< gtopt <<<
  ```

  Re-running replaces the block in place (never a second one); another
  prefix updates it when installed with an explicit `--shell-setup rc`;
  the rest of the file is kept, a symlinked rc file
  stays a symlink.  A begin marker without an end marker is reported and
  the file is left alone.  Open a new terminal, or run the printed
  `. …/env` line.
- `scripts` (also `--no-shell-setup`, `--no-modify-path`): write the env
  scripts, print the line to add by hand.
- `none`: neither.

**Side installs leave the rc files alone.**  The default is `rc` only
without `--prefix` (`~/opt/gtopt`, `/opt/gtopt` as root, or
`$GTOPT_HOME`) or with `--prefix` naming that default directory.  Any
other `--prefix` (a versioned `~/opt/gtopt-<sha>` next to the one in
use) defaults to `scripts`: the env scripts are written and the
`. <prefix>/env` line is printed, but the existing block keeps pointing
at the default install.  Before, a side install rewrote the block and
silently changed the `gtopt` of every new shell (on a shared host, of
everyone using that account).  `--shell-setup rc` keeps the old
behaviour: the side install becomes the default.

With `--dry-run` the block and the files are printed, nothing is written.

**Root / `--system`:** never touches root's (or anyone's) rc file; it
prints the line users add.  `--profile-d` also writes
`/etc/profile.d/gtopt.sh` (the same block, sourcing `/opt/gtopt/env`) for
every login shell.

## Uninstall

```sh
install.sh --uninstall [--prefix DIR] [-y] [--dry-run]
```

removes the gtopt block from every rc file it may be in (only a block that
sources *this* prefix's env script), `/etc/profile.d/gtopt.sh` for a
`--system` prefix when it is ours, and the prefix itself, but only when
`install.sh` marked it (`$GTOPT_HOME/.gtopt-install`) and it is not a
shared directory (`/`, `/usr`, `/usr/local`, `/opt`, `~`, `~/.local`,
`~/opt`).  It asks first (`-y`: yes).  The build cache (`~/.cache/gtopt`)
and system packages are left alone.

## Migrating from the old `~/.local` layout

Installs made before this change live in `~/.local` (`--ai`, or `--prefix
~/.local`) or `/usr/local`.  The new install does not remove them:

1. Install: `install.sh` (or `install.sh --python`, `install.sh --ai`).
   An existing `gtopt` found on `PATH` is kept by `--ai`; add
   `--from-source` or remove the old one first to get a fresh one.
2. Open a new terminal; `command -v gtopt` must print
   `~/opt/gtopt/bin/gtopt`, and `install.sh --check` lists the
   old-layout files it still sees.
3. Remove the old files: `~/.local/bin/gtopt`, `~/.local/lib/gtopt`
   (plugins, cuOpt), `~/.local/share/gtopt` (venv, GUI),
   `~/.local/opt/gtopt-*` (prebuilt releases) and the launchers in
   `~/.local/bin` whose second line is `# gtopt launcher (install.sh)`
   or `# gtopt-ai launcher (install.sh --ai)`.  Keep what other software
   uses (a `libhighs` in `~/.local/lib`, other tools in `~/.local/bin`).
4. A systemd user unit written by `--ai --gui-autostart` points at the
   old launcher: rerun `install.sh --ai --gui-autostart`.

## How other packages do it (design rationale)

| Package | Home variable | Env scripts (shells) | rc editing | Opt-out / uninstall | System-wide | Bundled deps |
|---------|---------------|----------------------|------------|---------------------|-------------|--------------|
| rustup | `CARGO_HOME`, `RUSTUP_HOME` | `$CARGO_HOME/env` (sh), `env.fish` | one line `. "$HOME/.cargo/env"` in `.profile`, `.bashrc`, `.bash_profile`, `.zshenv`; fish `conf.d` | `--no-modify-path`; `rustup self uninstall` removes the lines | not supported | inside the homes |
| uv installer (cargo-dist) | `UV_INSTALL_DIR` | `<dir>/env`, `env.fish` | one line sourcing `env` in the shell profiles; fish `conf.d` | `--no-modify-path`, `UV_NO_MODIFY_PATH` / `INSTALLER_NO_MODIFY_PATH`; uninstall by hand | — | single binary |
| conda / miniforge | install prefix (`CONDA_PREFIX` when active) | `etc/profile.d/conda.sh`, `conda.csh`, `conda.fish` | `conda init <shell>`: marked block `# >>> conda initialize >>>` in `.bashrc`, `.zshrc`, `.tcshrc`, fish `config.fish` | batch install skips it; `conda init --reverse` | `conda init --system` → `/etc/profile.d` | inside the prefix |
| juliaup | `JULIAUP_DEPOT_PATH` | — | marked block `# >>> juliaup initialize >>>` in `.bashrc`, `.profile`, `.zshrc`, ... | `--add-to-path=no`; `juliaup self uninstall` removes it | — | in `~/.juliaup` |
| Homebrew | `HOMEBREW_PREFIX` | `brew shellenv [shell]` prints the exports | never; prints `eval "$(brew shellenv)"` to add | — | is the default | `Cellar/` under the prefix |
| CERN ROOT | `ROOTSYS` | `bin/thisroot.sh`, `.csh`, `.fish` (self-locating) | never | — | any prefix | external |
| Geant4 | install prefix (`G4*DATA`) | `bin/geant4.sh`, `geant4.csh` | never | — | any prefix | data sets under the prefix |
| Intel oneAPI | `ONEAPI_ROOT` | `setvars.sh`, `setvars.csh` (sourced twice: refuses unless `--force`) | never; generates modulefiles | — | `/opt/intel/oneapi` (root), `~/intel/oneapi` | per component under the root |
| IBM CPLEX | `CPLEX_STUDIO_DIR<ver>` | — | never | — | `/opt/ibm/ILOG/CPLEX_Studio<ver>` | inside |
| Gurobi | `GUROBI_HOME` | — | never (docs: export `GUROBI_HOME`, `PATH`, `LD_LIBRARY_PATH`) | — | `/opt/gurobi<ver>/linux64` | inside |
| Spack / modules | `SPACK_ROOT` | `share/spack/setup-env.sh`, `.csh`, `.fish`; modulefiles | never | — | — | per package prefixes |
| nvm | `NVM_DIR` | `nvm.sh` | appends `export NVM_DIR` + source lines to `.bashrc` / `.zshrc` / `.profile` (grep for idempotency) | `PROFILE=/dev/null` | — | `~/.nvm` |
| pyenv | `PYENV_ROOT` | `pyenv init -` prints shell code | never by the installer; docs give the lines | — | — | `~/.pyenv` |

What gtopt takes from them:

- **`GTOPT_HOME`**: the `<PKG>_HOME` form (`JAVA_HOME`, `CARGO_HOME`,
  `GUROBI_HOME`) names the root of an installed, self-contained tree,
  which is exactly this.  `<PKG>_ROOT` in CMake means "hint for
  `find_package`" (`gtopt_ROOT` / `GTOPT_ROOT` would work there, CMake
  >= 3.27), `<Pkg>_DIR` the directory of the CMake config file,
  `<PKG>SYS` (`ROOTSYS`) is a historic one-off.  The env scripts export
  only `GTOPT_HOME`; a CMake consumer uses
  `-DCMAKE_PREFIX_PATH="$GTOPT_HOME"` (or `GTOPT_ROOT=$GTOPT_HOME`, which
  CMake honours by itself; not exported, to keep the environment small).
- **`env`, `env.csh`, `env.fish`** at the top of the prefix: the
  rustup / uv names (`$CARGO_HOME/env`, `env.fish`, the most widely
  installed convention), plus `env.csh` in the ROOT / conda / Geant4
  style, because HPC users still run tcsh.  `setenv.*` and `thisX.*` are
  older, package-specific names.
- **A marked block that sources the script** (conda, juliaup) instead of
  a bare line (rustup, uv, nvm): it can be replaced and removed exactly,
  and holds one line, so the logic stays in the versioned env script.
  Only the preferred shell's file is written (conda's `init <shell>`),
  not every profile file at once.
- **`--no-modify-path`** (rustup, uv) and **`--uninstall`** removing the
  block (`conda init --reverse`, `rustup self uninstall`).
- **`gtopt-env`** in the style of `brew shellenv` / `pyenv init -`, and a
  **modulefile** for clusters (oneAPI, Spack).
- **System-wide**: `/opt/gtopt` and `/etc/profile.d/gtopt.sh` only when
  asked (`conda init --system`), never root's rc file.

## Conventions

**Directories.**  The FHS reserves `/opt/<package>` for self-contained
add-on packages, with `/etc/opt/<package>` for host configuration and
`/var/opt/<package>` for variable state; `~/opt/<package>` is its
customary per-user mirror (as `~/opt/cplex`, `~/opt/gurobi*`, which the
installer already searches).  `~/.local` follows the XDG layout of a
*merged* prefix (`~/.local/bin`, `lib`, `share`) shared by many packages,
which is what made the old installs hard to remove; `~/.local/opt` is not
a standard location.  XDG base directories are for per-user data, not
installed software: `~/.cache/gtopt` (build cache, CI artifact, run
history), `~/.config/gtopt` (user configuration), `~/.local/state/gtopt`
(logs).  gtopt writes no `/etc/opt` or `/var/opt` today; system
configuration would go to `/etc/opt/gtopt`.

**Versions side by side.**  Two common forms: sibling directories
(`/opt/gurobi1203`, `CPLEX_Studio2211`, `julia-1.11`) and nested ones
with a `current` link (`/opt/<pkg>/<version>`, modulefile trees).
Recommendation: one install per directory, siblings
`~/opt/gtopt-<version>` (releases) or `~/opt/gtopt-<sha>` (development
builds), each a complete `GTOPT_HOME`, installed with
`--prefix ~/opt/gtopt-<v>` (rc files untouched by default; `--shell-setup
none` also skips the env scripts); make `~/opt/gtopt` a
symlink to the one in use (`ln -sfn gtopt-<v> ~/opt/gtopt`).  The rc
block sources `~/opt/gtopt/env`, so switching the link switches every
new shell; the env scripts resolve the link, so `PATH` names the real
version.  This keeps the flat default for the common single install and
replaces today's `~/.local/opt/gtopt-<sha>` side installs.

**Environment variables.**  gtopt's names, by suffix:

| Suffix | Meaning | Examples |
|--------|---------|----------|
| `_HOME` | root of an install | `GTOPT_HOME` (new) |
| `_BIN` | one executable | `GTOPT_BIN` |
| `_DIR` | a directory | `GTOPT_PLUGIN_DIR`, `GTOPT_CASES_DIR`, `GTOPT_DATA_DIR`, `GTOPT_LOG_DIR`, `GTOPT_KEY_DIR`, `GTOPT_RELEASE_TRUST_DIR`, `GTOPT_CASE_TRUST_DIR`, `GTOPT_CUT_TRUST_DIR`, `GTOPT_TEST_CASES_DIR`, `GTOPT_*_DIR` data sets |
| `_ROOT` | a (fake) file-system root or source root | `GTOPT_INSTALL_ROOT` (test hook), `GTOPT_SANDBOX_ROOT`, `GTOPT_TEST_SOURCE_ROOT` |
| `_PREFIX` | an install prefix of a dependency | `GTOPT_TSAN_HIGHS_PREFIX`, `GTOPT_SEALED_PYTHON_PREFIX` |

Inconsistencies, kept as they are (renaming would break users):
`GTOPT_BINARY_PATH` (CMake cache variable) is the same thing as the
environment's `GTOPT_BIN`; `GTOPT_INSTALL_ROOT` is a test hook for a fake
`/`, not CMake's `<Pkg>_ROOT` hint; `GTOPT_AI_SRC` is a checkout like
`GTOPT_TEST_SOURCE_ROOT`.  New names follow the table.

**`GTOPT_HOME` is not a search path.**  gtopt finds its plugins next to
its own binary and the Python tools find gtopt through the install they
belong to (`<venv>/gtopt-bindir`); neither reads `GTOPT_HOME`, so it
cannot point them at another tree (closed by default,
[security.md](security.md#closed-by-default)).  It tells people, job
scripts and `install.sh` (the next run's default prefix) where the
install is.
