# kaarne

kaarne is a self-hosted memory and context engine for AI coding agents. It reads your code into a searchable index of
symbols, keeps the decisions and lessons your team writes down next to that code, and hands both to any agent that
speaks the Model Context Protocol (MCP), such as Claude Code or Codex. kaarne keeps its data in a SQLite database on
your own machine or server, and it only talks to other services (for example an embedding server) when you configure
it to. It also tracks the work itself as plans, tasks and questions that a person answers, and it can launch and supervise agent sessions that carry that work out.

![The kaarne board: the session graph, ordered by an organisation chart of Chief, Overseer, Implementer, Verifier and Investigator sessions, with the Needs you rail of open questions on the right and an open thread with the Chief below it.](docs/images/board.png)

It is for developers who work with coding agents and are tired of re-explaining their code base in every session, and
for small teams that want one shared, self-hosted place for that knowledge.

## What it does today

- **Reads source code into symbols.** Using tree-sitter grammars, kaarne parses C++, GDScript, Rust, TypeScript
  and JavaScript (including TSX and JSX), Java and Markdown, and records classes, functions and the other named
  symbols with their line ranges. A file type it does not know is stored as plain text instead of being rejected.
- **Indexes a directory and follows the code's structure.** It walks a folder in the background, using git's own
  ignore rules when the folder is a git repository, and stores the result in a graph. The graph has containment
  (a class and its members) and call, inheritance and import edges. Call edges are incomplete by design: virtual
  dispatch, function pointers and ambiguous overloads are not resolved.
- **Searches code and notes together.** Search combines full-text search (SQLite FTS5) with exact-name matching over
  symbols, memories, files and work items, and shows the score of each part instead of one opaque number. Semantic
  (embedding) scoring is optional and off until you configure an embedding endpoint; without one, that part of the
  score is reported as absent, not as zero.
- **Remembers what you decide.** Facts, decisions, lessons and preferences are saved with a title and body, scoped to
  one repository, to a workspace or to everything. A newer memory can supersede an older one, which stays readable
  by id. Memories can be exported to JSON and imported again.
- **Tracks the work.** Plans, tasks and questions live in the same database as the code index and the memories. An
  agent asks a question with options; a person answers it, and the answer is kept as a decision.
- **Orchestrates agent sessions.** kaarne launches coding-agent sessions in defined roles (a lead that plans, workers
  that implement, a verifier that checks), each in its own git worktree, and shows them on a web dashboard. A change
  reaches the main branch only after a verifier has run the build and the tests on that exact commit. It drives
  Claude Code today; Codex support is optional.
- **Works for one person or a small team.** Run it as a stdio server that an agent starts itself, or as an HTTP
  daemon with bearer tokens, workspaces and three roles (viewer, contributor, maintainer). Tokens are created on the
  command line of the machine that runs the server, not through an agent tool.
- **Stays under your control.** The database is one SQLite file in a `.kaarne` folder, `kaarne --backup <dir>` writes a
  snapshot of it, and an embedding endpoint on another machine is refused unless you explicitly allow it. Embeddings
  can come from a local Ollama server or any OpenAI-compatible server.

## Build and run from source

This first release is source only: there are no prebuilt binaries yet (see "What is not here yet"), so kaarne is built
from source.

You need Git, CMake, Ninja, a C++ compiler (Visual Studio with the C++ tools on Windows, GCC on Linux) and a network
connection for the first configure, which downloads the dependencies (tree-sitter and its grammars, SQLite,
nlohmann::json, cpp-httplib). Git is also used during configure, to fetch most of them. The build is intended to work
with C++23 onwards and with the settings this repository provides; no minimum version of any tool is claimed.
kaarne is built on Windows with Visual Studio and on Linux with GCC (the Linux package is built with GCC 13 on Ubuntu
24.04, the `Dockerfile` uses the GCC of Debian 13); nothing else has been tried. On Windows it was built and tested with CMake 4.2.3, Ninja 1.13.2 and
Visual Studio 18 (MSVC 19.51); these are the versions it was built with, not proven minimums.

On Windows, run these in an "x64 Native Tools Command Prompt for Visual Studio", or in any shell where `vcvars64.bat`
has been run, so that the Visual Studio environment (`INCLUDE`, `LIB`) is set; `cl.exe` on the `PATH` alone is not
enough. On Linux, run them in a normal shell.

The first configure takes a few minutes, nearly all of it downloads (about three and a half on the check machine). The
build runs many compile jobs at once; on a shared machine add `-- -j <jobs>` at the end of the build command.

```sh
git clone https://github.com/kaarneio/kaarne
cd kaarne
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target kaarne-programs
```

The `kaarne-programs` target builds every program kaarne needs, side by side in `build` (with `.exe` on Windows):
`kaarne`, the server and its command line; `kaarne-index`, a command-line tool that indexes a directory into a local
database or sends it to a running server; `kaarne-agent-host`, the host the server can run each agent session in; and, on
Windows, `kaarne-interrupt-helper`, which the server uses to interrupt a running agent. Keep them in one folder. Check the
build:

```sh
build/kaarne --version
```

It prints `kaarne <version> (<commit>, built <timestamp>)`; a build from source carries a `-dev` version suffix.

### Tests

The test suite is not part of this release.

### Connect an agent over stdio

The simplest set-up is one person on one machine: the agent starts kaarne itself and no token is involved. For Claude
Code, add this to the `.mcp.json` of your project, with the real paths (on Windows the command is
`build\kaarne.exe`):

```json
{
  "mcpServers": {
    "kaarne": {
      "type": "stdio",
      "command": "/path/to/kaarne/build/kaarne",
      "args": [],
      "env": { "KAARNE_PROJECT_ROOT": "/path/to/your/project" }
    }
  }
}
```

With `KAARNE_PROJECT_ROOT` set like this, the database is created in `<your project>/.kaarne/`; without it, kaarne uses
`.kaarne` in your home directory. Then ask your agent to index the project with the `index` tool (`action` `directory`,
the project's path, and a `repo` name of the form `workspace/name`, for example `main/myproject`), and use `search`,
`graph` and `remember` from then on. Over stdio kaarne creates the workspace and repository on first use. Codex is
wired the same way in its own configuration file; see [docs/codex-mcp.md](docs/codex-mcp.md).

### Run it as a server for a team

```sh
build/kaarne --add-principal admin --admin                               # first: makes the administrator and prints its bearer token once; keep it safe
build/kaarne --add-workspace team
build/kaarne --add-repo team myproject
build/kaarne --add-principal alice --workspace team --role contributor   # prints a bearer token once; keep it safe
build/kaarne --detach --port 8779                                        # starts the HTTP daemon in the background
build/kaarne --stop --port 8779                                          # stops it again
```

8779 is only an example: `--detach` needs a port, either `--port <number>` or the environment variable `KAARNE_HTTP_PORT`,
and `--stop` takes the same number. The database, `kaarne.db`, is in a `.kaarne` folder: in your home directory, or in the
checkout itself when you run kaarne from inside it. To keep it somewhere else, for example to try kaarne without touching an
existing install, set the environment variable `KAARNE_HOME` to an empty folder before the first command; the database is
then `<KAARNE_HOME>/.kaarne/kaarne.db`. [docs/install.md](docs/install.md) lists more of the settings.

Every API and MCP request needs `Authorization: Bearer <token>`, except a few public ones such as `/healthz` and
`/api/version`; the start page at `http://127.0.0.1:8779/` is served without a token. The server listens on `127.0.0.1`
unless you change that.
Roles are `viewer`, `contributor` and `maintainer`; `--set-member` changes a role later. Over HTTP the workspace and
repository must exist before anything is indexed into them. A project on any machine can then be sent to the server
with the other binary:

```sh
build/kaarne-index --server http://127.0.0.1:8779 --token <token> --workspace team --repo myproject --extension .cpp .
```

The first line of the block makes an administrator (`--add-principal <name> --admin`). Every command except `--version`,
`--detach`, `--stop` and the others marked `(*)` in `build/kaarne --help` needs one to exist; `build/kaarne --backup <dir>` is
among them.

Running it in Docker is experimental: see [docs/docker.md](docs/docker.md).

## Privacy and data retention

kaarne stores full agent session transcripts in its database. Instance administrators can read every transcript; any other signed-in member can read the transcripts of sessions in the workspaces they belong to. If you run kaarne for a team, you are responsible for complying with the privacy and data-retention laws that apply to you. Agree with everyone on the instance that transcripts are retained and visible to administrators and to the members of the session's workspace before they use it.

## What is not here yet

- **Binaries and installers.** Prebuilt packages and installers come with a first tagged release, after one dry run of
  the release process in this organisation.
- **Contributions.** Contributions are not accepted yet; the terms are being finalised. Issues are welcome.
- **Registered trademarks.** The name and logo are not registered trademarks; registration is being sought. See
  [TRADEMARK.md](TRADEMARK.md).
- **Why.** The public release was brought forward, so these parts follow later.

## Licence

kaarne is free software under the GNU Affero General Public License, version 3 or later (`AGPL-3.0-or-later`). The
source code in this repository is published under that licence. You may use, study,
change and share it under those terms; if you run a modified version as a network service, the AGPL requires you to
offer that version's source to its users. The full text is in [LICENSE](LICENSE); copyright and notices are in [NOTICE](NOTICE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The licence grants no trademark rights. The name and logo are covered by the [trademark policy](TRADEMARK.md).

Copyright (C) 2026 Juri Malinen and kaarne contributors.

To report a security problem, see [SECURITY.md](SECURITY.md).

## Acknowledgements

Parts of the storage and symbol model were designed after studying bitloops (Apache-2.0), including its source. The code is written independently; none was copied.
