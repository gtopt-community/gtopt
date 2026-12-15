# Installing gtopt step by step (Windows, macOS)

*Versión en español: [install-step-by-step.es.md](install-step-by-step.es.md).*

This guide is for people who have never compiled a program or used Linux.
gtopt runs on Linux. On Windows it runs inside **WSL** (Windows Subsystem
for Linux), a small Ubuntu Linux that Microsoft ships with Windows. You do
not need to know Linux: you only copy and paste a few commands.

There are two ways:

- **Case 1:** install WSL, then install gtopt yourself (about 15 minutes).
- **Case 2:** install WSL, install an AI assistant (Claude Code or Kimi
  Code), and ask it to install gtopt for you, explaining each step.

Both start with the same part A.

## What you need

- Windows 10 (version 22H2) or Windows 11, 64-bit.
- An administrator account on the PC. Only enabling WSL needs it, once.
- About 10 GB of free disk space and an internet connection.
- At least 8 GB of RAM. Large studies need 16–32 GB.

## How to copy and paste in the terminal

- **PowerShell** (Windows): paste with right-click or `Ctrl+V`.
- **Ubuntu** (the Linux window): paste with right-click or
  `Ctrl+Shift+V`. `Ctrl+C` there does **not** copy: it stops the running
  command.
- Paste one command at a time, press `Enter`, and wait until the prompt
  (`$`) shows again before the next one.
- When Linux asks for your *password*, nothing shows while you type,
  not even dots. That is normal: type it and press `Enter`.

## Part A: install WSL with Ubuntu

1. Open the Start menu and type **PowerShell**. Right-click
   *Windows PowerShell* → **Run as administrator** → *Yes*.
2. Paste this command and press `Enter`:

   ```powershell
   wsl --install -d Ubuntu-24.04
   ```

   It downloads about 1 GB. When it finishes, **restart Windows** if it
   asks you to.
3. After the restart, an *Ubuntu* window opens by itself. If it does not,
   open the Start menu and type **Ubuntu**. The first time it asks for:
   - a **user name** in lower case, without spaces or accents (for
     example `ana`);
   - a **password**, twice. Write it down: Ubuntu asks for it when it
     installs software. It does not need to be your Windows password.
4. When you see a line ending in `$`, Ubuntu is ready. From now on,
   "open Ubuntu" means: Start menu → **Ubuntu**.

If `wsl --install` says that virtualization is disabled, enable it in the
PC's BIOS/UEFI (it is often called *Intel VT-x*, *AMD-V* or *SVM*) or ask
your IT support. If it says that WSL is already installed, run
`wsl --update` and then `wsl --install -d Ubuntu-24.04`.

## Case 1: install gtopt yourself

1. Open Ubuntu and paste:

   ```bash
   curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --python
   ```

   - The installer downloads the prebuilt gtopt (no compiling needed on
     Ubuntu 24.04) and its Python tools, and installs them in
     `~/opt/gtopt`.
   - It may ask for your Ubuntu password to install system packages.
   - It takes a few minutes.
2. **Close the Ubuntu window and open it again**, so that the new
   commands are found.
3. Check the installation:

   ```bash
   gtopt --version
   gtopt --solvers
   ```

   The first command prints the version. The second one lists the
   solvers; it must include `highs`.

That's it. To keep gtopt up to date, run the step 1 command again.
`install.sh --help` lists every option; the
[Building Guide](../BUILDING.md) covers other systems and building from
source.

### Optional: example cases, GUI and the AI workspace

The `--ai` option also installs example cases, the graphical interface
(GUI) and a working folder `~/gtopt-workspace`. It asks before each step;
press `Enter` to accept the default:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --ai
```

## Case 2: let an AI assistant (Claude or Kimi) install gtopt for you

Claude Code (Anthropic) and Kimi Code (Moonshot AI) are AI assistants
that work in the terminal. They can run the installation, explain each
step and fix problems. The steps below say "Claude"; with Kimi they are
the same, with `kimi` instead of `claude`.

1. Complete part A.
2. Open Ubuntu and install **one** assistant, Claude Code or Kimi Code,
   with its official installer:

   ```bash
   # Claude Code (Anthropic)
   curl -fsSL https://claude.ai/install.sh | bash
   ```

   ```bash
   # or Kimi Code (Moonshot AI)
   curl -fsSL https://code.kimi.com/kimi-code/install.sh | bash
   ```

   Close the Ubuntu window and open it again.
3. Start the assistant:

   ```bash
   claude      # or: kimi
   ```

   The first time, it asks you to log in to your account (Claude needs a
   paid plan or an Anthropic Console account; Kimi a Kimi account). If it
   shows a link, open it in the Windows browser, sign in and come back.
   Log in yourself: never paste passwords or keys into the chat.
4. Write this to the assistant (copy and paste it; you can also write it in
   your own words, in any language):

   ```text
   Set up gtopt on this computer and become my gtopt assistant.
   I use Windows with WSL (Ubuntu) and I don't know Linux.

   1. Install gtopt with its official installer, in AI mode, with the
      analyst profile and the MCP server:
        curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --ai --profile analyst --mcp
      That installs gtopt, the Python tools (plp2gtopt, run_gtopt, ...),
      the gtopt assistant package (instructions and skills) in the
      workspace ~/gtopt-workspace, the example cases, the graphical
      interface (GUI) and the MCP server, and registers the MCP server
      with Claude Code.
   2. Before each command, explain in simple words what it does and wait
      for my OK. Never ask me for passwords or keys in the chat: when
      sudo needs my Ubuntu password I type it in the terminal.
   3. MCP server: let it run solves (--mcp-allow-run) with at most 2
      solves at a time; no network downloads.
   4. GUI: start it on port 5001, bound to localhost only, and make it
      start by itself when Ubuntu starts (systemd user unit), if WSL has
      systemd. Then tell me the address to open in the Windows browser.
   5. Verify everything: gtopt --version, gtopt --solvers (HiGHS must be
      there), solve the example case ieee_4b_ori with HiGHS, open the GUI,
      and check the MCP server (claude mcp get gtopt).
   6. At the end, give me a short summary: what was installed and where,
      how to start you again in the workspace, how to open the GUI, and
      three things I can ask you next.
   ```

5. Claude asks for permission before running each command. Read the
   explanation and accept. When the installer asks for the Ubuntu
   password, type it **in the terminal**, not in the chat.
6. When it finishes, quit the assistant (type `/exit`) and start it again
   **inside the workspace**, so that it loads the gtopt skills and the
   MCP server:

   ```bash
   cd ~/gtopt-workspace
   claude      # or: kimi
   ```

   From now on, always start the assistant this way.

**With Kimi:** the installer registers the MCP server only with Claude
Code, Claude Desktop, Cursor and Codex. After the installation, start
`kimi` inside `~/gtopt-workspace` and ask it: "Read AGENTS.md and the
skills in .claude/skills/ and follow them. Register the gtopt MCP server
(`gtopt-mcp --root ~/gtopt-workspace --allow-run`) in your MCP
configuration, as docs/mcp.md of gtopt describes."

### What Claude installs for you

| Piece | What it is for |
|---|---|
| `gtopt` in `~/opt/gtopt` | The solver, with the HiGHS and CBC/CLP solvers |
| Python tools | `plp2gtopt`, `run_gtopt`, `gtopt_check_json`, ... to convert, run and check cases |
| `~/gtopt-workspace` | Your working folder: example cases in `cases/`, under git |
| Assistant package | `CLAUDE.md`, `AGENTS.md` and the skills in `.claude/skills/` |
| GUI | A web page to edit cases, run them and see results, at `http://localhost:5001` |
| MCP server `gtopt-mcp` | Gives Claude (and Claude Desktop, Cursor, Codex) direct gtopt tools: list, check and run cases, read results |

The skills teach Claude how to work with gtopt:

| Skill | Claude uses it to |
|---|---|
| `gtopt-install` | install, update or repair gtopt and its solvers |
| `gtopt-wsl-setup` | set up WSL: memory, files, the GUI from the Windows browser |
| `gtopt-cases` | prepare cases: fetch or build them, convert them from PLP, PLEXOS, pandapower/MATPOWER or PSS/E, check and run them |
| `gtopt-results` | read the results: dispatch, marginal costs, costs, investments; compare runs, export to Excel |
| `gtopt-gui` | start and use the graphical interface |
| `gtopt-team-repo` | share cases with your team in a git repository |
| `gtopt-contribute` | report a problem or suggest an improvement to gtopt |

To refresh the package later, ask Claude "update the gtopt assistant
package" (it runs `install.sh --ai --update`; your own notes outside the
marked blocks are kept).

### Using it

Ask Claude in your own words, for example:

- "Run the ieee_9b example and explain the dispatch and the marginal
  costs."
- "Prepare a case with 3 buses, a 100 MW solar plant, a battery and a
  diesel unit, and solve it."
- "Convert the PLP case in this folder to gtopt and compare the results."
- "Open the GUI and show me where to change the demand."
- "Why is the marginal cost so high at bus b3 in block 5?"

The GUI also works without Claude: open `http://localhost:5001` in the
Windows browser. If it does not open, ask Claude "start the gtopt GUI".

## Useful tips

- **Where are my files?** Keep your cases inside Ubuntu (for example in
  `~/gtopt-workspace`): it is much faster than `C:\`. To see them from
  Windows Explorer, type `explorer.exe .` in Ubuntu, or open
  `\\wsl$\Ubuntu-24.04\home\<your user>`.
- **Memory:** WSL uses at most half of the PC's RAM by default. For large
  cases you can raise it in a file `C:\Users\<your user>\.wslconfig`:

  ```ini
  [wsl2]
  memory=24GB
  ```

  Then run `wsl --shutdown` in PowerShell and open Ubuntu again.
- **GUI:** start it in Ubuntu with `gtopt_guisrv --port 5001` and open
  `http://localhost:5001` in the Windows browser.
- **Uninstall gtopt:**

  ```bash
  curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --uninstall
  ```

## Advanced: native Windows (without WSL) and macOS

These routes **build gtopt from source**. They are for people who already
compile C++ programs. They are **experimental**: the WSL route above, or
Linux, is the supported one. Please report what works and what does not
in [GitHub Discussions](https://github.com/gtopt-community/gtopt/discussions).

### Native Windows (MSYS2 UCRT64, MinGW-w64 GCC)

Status: gtopt and the HiGHS plugin build and solve the example cases
natively. There is no Windows installer yet, and the commercial solver
plugins (CPLEX, Gurobi) and the Python tools are not ported yet. Details:
[the Windows port design note](design/windows-port.md).

1. Install MSYS2 from <https://www.msys2.org> and open the
   **MSYS2 UCRT64** terminal (not "MSYS" or "MINGW64").
2. Update it, repeating the command until it reports nothing to do (the
   window may close after the first round: open it again):

   ```bash
   pacman -Syu
   ```

3. Install the compiler and the dependencies:

   ```bash
   pacman -S --needed git mingw-w64-ucrt-x86_64-{gcc,lld,cmake,ninja,ccache,pkgconf,arrow,boost,highs,openblas,zstd,lz4,snappy,zlib,libsodium,doctest}
   ```

4. Clone and build **inside your Windows user folder**. gtopt refuses
   option and plugin files in folders that other users can modify, and
   folders such as `C:\msys64` or `D:\` often are.

   ```bash
   cd "/c/Users/$USERNAME"
   git clone https://github.com/gtopt-community/gtopt.git
   cd gtopt
   cmake -S all --preset windows-msys2
   cmake --build build-windows-msys2
   ```

5. Check it with an example case:

   ```bash
   build-windows-msys2/standalone/gtopt.exe --solver highs cases/ieee_4b_ori/ieee_4b_ori.json -d out_4b
   cat out_4b/solution.csv     # status optimal, obj_value 5000
   ```

   `gtopt.exe` runs from that folder: the runtime DLLs are copied next to
   it. To run it from another folder, add the `build-windows-msys2/standalone`
   folder to `PATH`.

Smart App Control (Windows 11) can block unsigned programs built
locally. If Windows blocks `gtopt.exe`, use WSL instead.

### macOS (Homebrew)

Status: not tested regularly. gtopt needs a C++26 compiler: Homebrew's
GCC 15 or newer. Apple's Clang is too old.

1. Install the Xcode command line tools and Homebrew:

   ```bash
   xcode-select --install
   /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
   ```

2. Install the compiler and the dependencies:

   ```bash
   brew install gcc cmake ninja ccache pkgconf boost apache-arrow highs cbc zstd lz4 snappy libsodium
   ```

3. Clone and build. Homebrew's Arrow version usually differs from the one
   gtopt pins on Linux, hence `GTOPT_ALLOW_UNPINNED_ARROW`:

   ```bash
   git clone https://github.com/gtopt-community/gtopt.git
   cd gtopt
   gccver=$(brew list --versions gcc | awk '{print $2}' | cut -d. -f1)
   cmake -S all -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_C_COMPILER="gcc-$gccver" -DCMAKE_CXX_COMPILER="g++-$gccver" \
     -DGTOPT_ALLOW_UNPINNED_ARROW=ON
   cmake --build build
   ```

4. Check it with an example case:

   ```bash
   build/standalone/gtopt --solver highs cases/ieee_4b_ori/ieee_4b_ori.json -d out_4b
   cat out_4b/solution.csv     # status optimal, obj_value 5000
   ```

The [Building Guide](../BUILDING.md) lists every build option.

## If something fails

- `gtopt: command not found`: close Ubuntu and open it again, or run
  `. ~/opt/gtopt/env`.
- The installer stopped with an error: copy the last lines and open a
  question in [GitHub Discussions](https://github.com/gtopt-community/gtopt/discussions)
  (Q&A), or paste them to Claude (case 2).
- More detail for experienced users: [install-wsl.ps1](../install-wsl.ps1)
  automates part A plus `install.sh --ai` from PowerShell, and
  [the install layout](install-layout.md) describes what goes where.
