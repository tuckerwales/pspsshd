# PSP SSH Server

<p align="center">
  <img src="assets/ICON0.PNG" alt="PSP SSH Server icon" width="288">
</p>

<p align="center">
  <a href="https://github.com/tuckerwales/pspsshd/actions/workflows/ci.yml">
    <img src="https://github.com/tuckerwales/pspsshd/actions/workflows/ci.yml/badge.svg" alt="CI status">
  </a>
</p>

A homebrew SSH server for the Sony PlayStation Portable (PSP), built on the
PSPSDK socket stack and [wolfSSH](https://github.com/wolfSSL/wolfssh) /
[wolfSSL](https://github.com/wolfSSL/wolfssl). It brings the PSP up on
infrastructure-mode Wi‑Fi, listens for SSHv2 connections, and exposes a small
built-in file-management shell over an encrypted channel.

It is **not** a Unix login shell — the PSP has no `/bin/sh` and no process model.
Instead the server implements its own minimal command interpreter (`ls`, `cat`,
`cp`, `cd`, …) that operates directly on the Memory Stick and other PSP
filesystem devices. Legacy SCP file transfer is also supported when wolfSSH is
built with SCP enabled.

> ⚠️ This is a hobbyist tool with a tiny attack surface and weak defaults. Read
> the [Security](#security) section before putting it on any network you do not
> fully control, and **never** expose it to the internet.

## Table of contents

- [Features](#features)
- [How it works](#how-it-works)
- [Project layout](#project-layout)
- [Prerequisites](#prerequisites)
- [Building the dependencies (wolfSSL + wolfSSH)](#building-the-dependencies-wolfssl--wolfssh)
- [Building the app](#building-the-app)
- [Continuous integration and releases](#continuous-integration-and-releases)
- [Configuration](#configuration)
- [Host key](#host-key)
- [Deploying to the PSP](#deploying-to-the-psp)
- [Running](#running)
- [The on-screen UI](#the-on-screen-ui)
- [Connecting](#connecting)
- [Shell command reference](#shell-command-reference)
- [Path handling](#path-handling)
- [Security](#security)
- [Troubleshooting](#troubleshooting)
- [Limitations](#limitations)
- [Acknowledgements and licensing](#acknowledgements-and-licensing)

## Features

- **SSHv2 transport** via wolfSSH, with the cipher list restricted to
  `aes128-gcm@openssh.com` and `aes256-gcm@openssh.com`.
- **Password authentication** with a constant-time credential comparison.
- **Interactive shell** with a working-directory prompt and per-session command
  history. Raw/PTY sessions get server-side line editing; no-PTY sessions use
  the local terminal's cooked input and still support history recall.
- **Single-command (`exec`) mode** so `ssh psp@host ls` works without an
  interactive terminal.
- **Legacy SCP upload/download** when wolfSSH is compiled with SCP support.
- **On-device file commands**: `pwd`, `cd`, `ls`, `cat`, `hexdump`, `cp`, `mv`,
  `rm`, `mkdir`, `rmdir`, `df`, `info`, `help`, and `exit`.
- **Hardware entropy** seeded from the PSP's KIRK PRNG, with a software fallback.
- **Infrastructure Wi‑Fi** brought up automatically from a saved network profile.
- **Graphical on-device dashboard** rendered directly to the framebuffer (no
  `pspgu` dependency): a header with a live, colour-coded status LED, info
  panels for the connection and session, the exact ready-to-paste `ssh`
  command, and a scrolling activity log. See [The on-screen UI](#the-on-screen-ui).
- Produces a standard `EBOOT.PBP` with a custom XMB icon that runs from
  `ms0:/PSP/GAME/PSPSSH/`.

## How it works

The application is split into a handful of small, single-purpose modules:

| File | Responsibility |
| --- | --- |
| `assets/ICON0.PNG` | PSP XMB icon embedded into `EBOOT.PBP`. |
| `src/main.c` | Entry point. Initializes the GUI, registers the exit callback (HOME), boosts the CPU/bus clocks, brings up the network, fills in the SSH config, and runs the server loop. Drives the UI state (boot → connecting → listening → client) and polls the **START** button while idle so the server can stop cleanly. |
| `src/ui.c` | The on-device graphical interface: a double-buffered software framebuffer renderer with an embedded 8×12 bitmap font, gradient background, rounded panels, the status LED, and the activity-log ring buffer. All the debug messages that used to print as raw text are routed here via `ui_logf`. |
| `include/font_8x12.h` | Auto-generated 8×12 bitmap font (printable ASCII) used by the renderer. |
| `src/net.c` | Loads the `COMMON`/`INET` net modules, initializes the network stack (`sceNetInit`, `sceNetInetInit`, `sceNetApctlInit`), connects to a saved Wi‑Fi profile, waits for an IP, and reports it back. Also tears everything down on shutdown. |
| `src/ssh_server.c` | The bulk of the program: wolfSSH context setup, the socket I/O callbacks, password auth, the `accept` state machine (including SCP), the command interpreter, and every shell command. Reports client connect/disconnect transitions to the UI. |
| `src/entropy.c` | `psp_ssh_generate_seed()` — the custom RNG seed source wolfSSL calls via `CUSTOM_RAND_GENERATE_SEED`. Uses the KIRK hardware PRNG (`sceUtilsBufferCopyWithRange` / `KIRK_CMD_PRNG`) and falls back to a mixed software PRNG if the hardware call fails. |
| `src/posix_shims.c` | Implements `pread`, `pwrite`, and `utimes`, which wolfSSL/wolfSSH (and the SCP code) reference but PSP newlib does not provide. |

Runtime flow:

1. **Boot** — `main()` sets up the exit callback, raises clocks to 333 MHz
   CPU / 166 MHz bus, and prints the build ID.
2. **Network** — `psp_net_init()` connects to network profile
   `PSP_SSH_NET_CONFIG` and blocks until the PSP has an IP address, printing the
   APCTL state transitions as it goes.
3. **Listen** — `psp_ssh_server_run()` loads the DER host key, initializes
   wolfSSH, creates a server context, binds the listen socket
   (`SO_REUSEADDR`, backlog 1), and accepts clients one at a time.
4. **Per client** — `handle_client()` allocates a `WOLFSSH` session, runs the
   `wolfSSH_accept` handshake (driven by `select()` for non-blocking progress),
   then dispatches to an interactive shell, a single `exec` command, or an SCP
   transfer depending on the negotiated session type.
5. **Shutdown** — pressing **START** while the server is idle stops the accept
   loop; **HOME** triggers the exit callback and returns to the XMB.

The server is **single-threaded and serves one client at a time** (listen
backlog is 1). This keeps the memory footprint small but means a second client
will wait until the first disconnects.

## Project layout

```text
psp-ssh/
├── assets/
│   └── ICON0.PNG                 # XMB icon embedded into EBOOT.PBP
├── Makefile                      # PSPSDK build; produces EBOOT.PBP
├── include/
│   ├── config.h                  # Compile-time defaults (user, port, paths…)
│   ├── net.h                     # Network init/shutdown API
│   ├── ssh_server.h              # Server config struct + entry point
│   ├── ui.h                      # On-device GUI API
│   ├── font_8x12.h               # Generated bitmap font for the GUI
│   └── wolfssl_psp_seed.h        # Header injected into the wolfSSL build
└── src/
    ├── main.c                    # Entry point, callbacks, server loop driver
    ├── ui.c                      # Software-rendered on-device dashboard
    ├── net.c                     # Wi-Fi / network stack bring-up
    ├── ssh_server.c              # wolfSSH server + command shell
    ├── entropy.c                 # KIRK PRNG seed source for wolfSSL
    └── posix_shims.c             # pread/pwrite/utimes for PSP newlib
```

## Prerequisites

- A working **PSPSDK / pspdev toolchain** (`psp-gcc`, `psp-config`, etc.) on
  your `PATH`, with `$PSPDEV` pointing at the install prefix.
- **wolfSSL** and **wolfSSH** cross-compiled for PSP and installed into the PSP
  prefix (see below).
- A **PSP running custom firmware** capable of launching unsigned homebrew.
- A **saved infrastructure (access-point) Wi‑Fi profile** on the PSP. The
  default build connects to profile **1** (the first saved connection).
- OpenSSL (or equivalent) on your computer to generate the host key.

## Building the dependencies (wolfSSL + wolfSSH)

wolfSSH must be built with **server** support. A PSP-oriented build disables
features that assume an OS process model (SFTP, agent forwarding, port
forwarding) and keeps password authentication on. SCP is optional but must be
enabled if you want `scp` upload/download.

### wolfSSL

The stock pspdev wolfSSL package may try to seed its RNG from `/dev/urandom`,
which does not exist on the PSP. If the app prints `wolfSSH_new failed`, rebuild
wolfSSL with the seed function provided by this project
(`include/wolfssl_psp_seed.h` → `psp_ssh_generate_seed`):

```sh
git clone https://github.com/wolfSSL/wolfssl.git
cd wolfssl
git checkout v5.7.0-stable
./autogen.sh
export PSP_SSH_REPO=/path/to/psp-ssh
CPPFLAGS="-include $PSP_SSH_REPO/include/wolfssl_psp_seed.h \
  -DCUSTOM_RAND_GENERATE_SEED=psp_ssh_generate_seed \
  -DWOLFSSL_USER_IO -DWOLFSSL_NO_SOCK -DNO_WRITEV" \
CC=psp-gcc AR=psp-ar RANLIB=psp-ranlib ./configure \
  --host=psp --prefix="$PSPDEV/psp" \
  --enable-wolfssh --enable-static --disable-shared \
  --disable-examples --disable-crypttests
make
make install
```

Set `PSP_SSH_REPO` to the absolute path of this repository before running
`configure`.

The flags do the following:

- `-include wolfssl_psp_seed.h` + `-DCUSTOM_RAND_GENERATE_SEED=psp_ssh_generate_seed`
  route RNG seeding through the app's KIRK-backed seed function.
- `-DWOLFSSL_USER_IO` / `-DWOLFSSL_NO_SOCK` let the app supply its own socket
  callbacks instead of wolfSSL's built-in BSD socket layer.
- `-DNO_WRITEV` avoids `writev`, which PSP newlib lacks.

### wolfSSH

Build wolfSSH from source into the **same** PSP prefix:

```sh
git clone https://github.com/wolfSSL/wolfssh.git
cd wolfssh
./autogen.sh
CPPFLAGS="-DWOLFSSH_USER_IO" \
CC=psp-gcc AR=psp-ar RANLIB=psp-ranlib ./configure \
  --host=psp --prefix="$PSPDEV/psp" \
  --with-wolfssl="$PSPDEV/psp" \
  --enable-server --disable-shared --enable-static \
  --enable-scp \
  --disable-client --disable-term --disable-examples
make
make install
```

Drop `--enable-scp` if you do not need SCP. Depending on the wolfSSH version and
PSPSDK libc support, you may also want to explicitly disable SFTP, agent, or
port-forwarding options.

## Building the app

With the toolchain and libraries in place:

```sh
make
```

This compiles the five source files, links against wolfSSH/wolfSSL and the PSP
system libraries (`pspnet_inet`, `psputility`, `pspsemaphore_660`, `psppower`),
and packages an `EBOOT.PBP` titled **“PSP SSH Server.”** The build stamps a
UTC timestamp into `PSP_SSH_BUILD_ID`, which is shown on screen and via the
`info` command. `assets/ICON0.PNG` is embedded as the PSP XMB icon.

If wolfSSL or wolfSSH are installed outside `$(PSPDEV)/psp`, point the build at
them:

```sh
make WOLFSSL_PREFIX=/opt/pspdev/psp WOLFSSH_PREFIX=/opt/pspdev/psp
```

| Make variable | Default | Purpose |
| --- | --- | --- |
| `WOLFSSL_PREFIX` | `$(PSPDEV)/psp` | Install prefix of the PSP wolfSSL build. |
| `WOLFSSH_PREFIX` | `$(PSPDEV)/psp` | Install prefix of the PSP wolfSSH build. |
| `EXTRA_CFLAGS` | empty | Additional compiler flags, useful for overriding `include/config.h` defaults. |
| `PSPSDK` | `psp-config --pspsdk-path` | PSPSDK location used for `build.mak`. |

Useful targets inherited from the PSPSDK build system: `make` (build), and
`make clean` (remove objects and packaging output).

## Continuous integration and releases

GitHub Actions builds the project in the official
[`pspdev/pspdev`](https://hub.docker.com/r/pspdev/pspdev) toolchain container, so
CI reproduces the same cross-compilation described above without any local
setup.

| Workflow | File | Trigger | What it does |
| --- | --- | --- | --- |
| **CI** | [`.github/workflows/ci.yml`](.github/workflows/ci.yml) | Push to `main`, pull requests, manual dispatch | Builds wolfSSL/wolfSSH and the app, then uploads `EBOOT.PBP` as a build artifact. |
| **Release** | [`.github/workflows/release.yml`](.github/workflows/release.yml) | Push of a `v*` tag (or manual dispatch) | Builds, packages, and publishes a GitHub Release with auto-generated notes. |

Both workflows share [`.github/actions/build`](.github/actions/build), a
composite action that installs the autotools, restores or rebuilds the
wolfSSL/wolfSSH libraries, and runs `make`. The heavyweight dependency build is
handled by [`scripts/build-wolf.sh`](scripts/build-wolf.sh) and cached between
runs (keyed on the wolf versions and the script itself), so most builds skip
straight to compiling the app.

### Cutting a release

Push a semver tag and the release workflow does the rest:

```sh
git tag v1.0.0
git push origin v1.0.0
```

The published release includes:

- `psp-ssh-<tag>-EBOOT.PBP` — the raw EBOOT.
- `psp-ssh-<tag>.zip` — a Memory Stick-ready `PSP/GAME/PSPSSH/EBOOT.PBP`
  layout; unzip it at the root of the PSP's `ms0:`. (You still need to supply
  your own [`hostkey.der`](#host-key) — it is never bundled.)

The dependency versions are configurable via the composite action's
`wolfssl-ref` / `wolfssh-ref` inputs (and the `WOLFSSL_REF` / `WOLFSSH_REF`
environment variables when running `scripts/build-wolf.sh` locally). The release
workflow pins wolfSSH to a `*-stable` tag for reproducible binaries; adjust it
there if you need a different version.

### Testing the workflows locally with act

The workflows run cleanly under [`act`](https://github.com/nektos/act), which is
handy for iterating without pushing. A few notes specific to this setup:

```sh
act -j build                                   # run the CI build
act -j build --artifact-server-path /tmp/act   # ...and exercise the artifact upload
act push -j release                            # run the release build (no publish)
```

- On Apple Silicon, add `--container-architecture linux/amd64`; the pspdev
  image is amd64-only and runs under emulation (slower).
- `--artifact-server-path` is required for the `upload-artifact` step: without
  it, `act` has no artifact backend and that step fails with
  `Unable to get the ACTIONS_RUNTIME_TOKEN`. This is an `act` limitation only —
  it works unconditionally on GitHub-hosted runners.
- `act` does not persist `actions/cache` between runs, so it rebuilds
  wolfSSL/wolfSSH every time; the cache only helps on GitHub.

## Configuration

Compile-time defaults live in [`include/config.h`](include/config.h). Each is a
`#ifndef` guard, so you can override any of them on the `make` command line via
`EXTRA_CFLAGS`, e.g.:

```sh
make EXTRA_CFLAGS='-DPSP_SSH_PASSWORD=\"your-long-password\" -DPSP_SSH_PORT=22'
```

| Macro | Default | Meaning |
| --- | --- | --- |
| `PSP_SSH_USERNAME` | `"psp"` | The only accepted username. |
| `PSP_SSH_PASSWORD` | `"psp"` | The accepted password. **Change this.** |
| `PSP_SSH_PORT` | `2222` | TCP port the server listens on. |
| `PSP_SSH_NET_CONFIG` | `1` | Saved Wi‑Fi profile index to connect with. |
| `PSP_SSH_HOSTKEY_PATH` | `ms0:/PSP/GAME/PSPSSH/hostkey.der` | DER host key location. |
| `PSP_SSH_LIST_BACKLOG` | `1` | `listen()` backlog (one client at a time). |
| `PSP_SSH_MAX_LINE` | `256` | Max interactive command-line length. |
| `PSP_SSH_HISTORY_SIZE` | `16` | Number of commands kept in interactive history. |
| `PSP_SSH_MAX_PATH` | `512` | Max resolved path length. |

> **Change the password before using this on any shared network.** Credentials
> are baked into the binary at compile time; there is no on-device login config.

## Host key

The server needs an **RSA host key in DER (ASN.1) format**, ≤ 64 KB. Generate
one on your computer and convert it:

```sh
openssl genrsa -out hostkey.pem 2048
openssl rsa -in hostkey.pem -outform DER -out hostkey.der
```

Keep `hostkey.pem` private; only `hostkey.der` is copied to the PSP. (The
repository's `.gitignore` already excludes `*.pem`, `*.der`, and `*.key` so you
do not accidentally commit a private key.)

## Deploying to the PSP

Copy the EBOOT and host key into the homebrew's game folder on the Memory Stick:

```text
ms0:/PSP/GAME/PSPSSH/EBOOT.PBP
ms0:/PSP/GAME/PSPSSH/hostkey.der
```

If you change `PSP_SSH_HOSTKEY_PATH`, place the key wherever that points
instead.

## Running

Launch **PSP SSH Server** from the PSP's Game menu. The graphical dashboard
comes up immediately and updates live as the server works.

Controls:

- **START** — stop the server while it is idle at the listen screen. It does not
  interrupt an active SSH/SCP session.
- **HOME** — quit back to the XMB (triggers the exit callback).

If network setup fails, the status LED turns red and the log explains that
Wi‑Fi must be enabled and that the configured profile must exist, then halts.

## The on-screen UI

The app renders a full 480×272 dashboard on the PSP itself rather than the plain
debug-text console. It is a self-contained software framebuffer renderer (double
buffered, ABGR8888, no `pspgu` required) using an embedded 8×12 bitmap font, so
it has no extra runtime dependencies.

Layout:

- **Header** — the title and a status **LED** whose colour tracks the server
  state: blue while booting, amber while joining Wi‑Fi, **green when listening**,
  cyan while a client is connected, grey when stopped, and red on a fatal error.
  A matching state badge sits on the right.
- **Connection panel** — the assigned **IP address**, the **listening port**,
  and the negotiated cipher family.
- **Session panel** — the accepted username, the auth method, and a live peer
  counter (active now / total seen).
- **`ssh` command strip** — the exact command to paste into your client,
  e.g. `ssh -p 2222 psp@192.168.1.42`.
- **Activity log** — a scrolling ring buffer of every event: network bring-up,
  connections, auth attempts, session type, and shutdown codes. The newest line
  is highlighted and older lines fade out.
- **Footer** — the **START**/**HOME** key hints and the build ID.

Every diagnostic message the server produces is routed into the activity log, so
nothing is lost compared with the old text console.

## Connecting

### Interactive shell

```sh
ssh -p 2222 psp@<psp-ip>
```

You'll get a banner and a working-directory prompt (e.g. `ms0:/> `). Type
`help` for the command list.

If pseudo-terminal negotiation gives your wolfSSH build trouble, or if you want
to suppress `PTY allocation request failed`, force a simple session without a
PTY:

```sh
ssh -T -p 2222 psp@<psp-ip>
```

The bundled shell also handles this no-PTY fallback: typed commands are left to
the local terminal echo, and up/down history is repainted when you press Enter.

Because the host key is freshly generated, your client will prompt to trust it
on first connection (and complain if you later regenerate it — clear the old
entry from `~/.ssh/known_hosts`).

### Single command (exec) mode

The server also handles SSH `exec` requests, so you can run one command and get
the output without an interactive session:

```sh
ssh -p 2222 psp@<psp-ip> ls ms0:/PSP/GAME
ssh -p 2222 psp@<psp-ip> info
```

### SCP

Modern OpenSSH `scp` uses SFTP by default, which this server does **not**
implement. Pass `-O` to force the legacy SCP protocol (and make sure wolfSSH was
built with `--enable-scp`):

```sh
# Upload
scp -O -P 2222 local-file.txt psp@<psp-ip>:ms0:/local-file.txt

# Download
scp -O -P 2222 psp@<psp-ip>:ms0:/local-file.txt ./local-file.txt
```

## Shell command reference

All file commands accept PSP-style paths and resolve relative paths against the
current working directory (see [Path handling](#path-handling)).

| Command | Aliases | Description |
| --- | --- | --- |
| `help` | `?` | Show the command list. |
| `info` | | Show title, firmware devkit version, IP, and port. |
| `pwd` | | Print the current working directory. |
| `cd [path]` | | Change directory (defaults to `ms0:/`). Verifies the directory opens. |
| `ls [path]` | | List a directory; shows a `d`/`-` type flag, size, and name. |
| `cat <path>` | | Print a file's contents to the session. |
| `hexdump <path>` | `xxd` | Print a file as an offset/hex/ASCII dump. |
| `cp <src> <dst>` | | Copy a file. If `dst` is a directory, copies into it. |
| `mv <src> <dst>` | | Rename or move a file. If `dst` is a directory, moves into it. |
| `rm <path>` | | Remove a file. |
| `mkdir <path>` | | Create a directory. |
| `rmdir <path>` | | Remove an empty directory. |
| `df [path]` | | Show filesystem block size, total, and free bytes (via `statvfs`). |
| `exit` | `quit` | Close the SSH session. |

With a raw/PTY-capable wolfSSH build, line editing supports **Backspace**
(`0x7F`/`0x08`), **`Ctrl-C`** clears the current line and redraws the prompt,
and **up/down arrows** recall previous commands. With the recommended
`--disable-term` wolfSSH build, OpenSSH falls back to cooked local input:
Backspace is handled by your terminal, and up/down history is repainted after
you press Enter. Unknown commands report `<cmd>: unknown command`.

## Path handling

The shell understands PSP device paths and normalizes them internally:

- **Device-prefixed paths** like `ms0:/PSP/GAME` or `flash0:/` are used as-is.
- **Absolute paths** beginning with `/` are applied to the device of the
  current working directory (e.g. while in `ms0:/PSP`, `cd /MUSIC` →
  `ms0:/MUSIC`).
- **Relative paths** are joined onto the current directory.
- `.` and `..` are resolved, with `..` never escaping above the device root.

The default working directory for each new session is `ms0:/` (the Memory
Stick root). Common devices include `ms0:` (Memory Stick), `flash0:`,
`flash1:`, and `disc0:`.

## Security

This is a homebrew administration shell with a deliberately small surface, but
it makes real trade-offs you should understand:

- **Credentials are compile-time constants** baked into the EBOOT. There is no
  account management, lockout, or rate limiting. Anyone who can read the binary
  can read the password.
- **Defaults are weak** (`psp` / `psp`). Change `PSP_SSH_PASSWORD` (and ideally
  `PSP_SSH_USERNAME`) before deploying anywhere shared.
- **Only password auth** is offered; there is no public-key authentication.
- **The cipher list is restricted** to AES‑GCM, but the overall crypto strength
  still depends on your wolfSSL/wolfSSH build and the 2048-bit RSA host key.
- **Entropy** comes from the KIRK hardware PRNG when available, with a software
  fallback that mixes system time, the libc clock, stack addresses, and
  controller state. The fallback is best-effort, not a guarantee of strong
  randomness.
- The shell can **read, copy, move, and delete files** anywhere the PSP
  filesystem allows. Treat shell access as full access to the Memory Stick.

**Do not expose this to the internet.** Keep it on a trusted LAN, and do not
keep the default password.

## Troubleshooting

The on-screen log is your primary diagnostic. Common issues:

| Symptom | Likely cause / fix |
| --- | --- |
| `Network setup failed` | Wi‑Fi is off, or profile `PSP_SSH_NET_CONFIG` doesn't exist. Enable the wireless switch and confirm a saved infrastructure profile. |
| Stuck at an `APCTL state: N` line | The PSP can't associate or get an IP (wrong password, weak signal, DHCP). |
| `Could not load DER host key` | `hostkey.der` is missing, not at `PSP_SSH_HOSTKEY_PATH`, not DER, or larger than 64 KB. |
| `wolfSSH_new failed` / RNG errors | wolfSSL was built without the PSP seed function — rebuild it with the `CUSTOM_RAND_GENERATE_SEED` flags above. |
| `SSH accept failed … err=…` | Key exchange/cipher/auth mismatch. Check the printed wolfSSH error name; try `ssh -T`. |
| `PTY allocation request failed` | The PSP wolfSSH library was built without terminal support. This is expected with the recommended `--disable-term` build; the shell falls back to cooked input and history still works. |
| `scp` hangs or errors | Use `scp -O`, and confirm wolfSSH was built with `--enable-scp`. |
| Client refuses the host key | Expected after regenerating the key — remove the stale `known_hosts` entry. |

The server prints verbose progress for each connection (auth type, accept
progress, session type, shutdown codes), which is useful when diagnosing client
compatibility.

## Limitations

- One client at a time (listen backlog of 1).
- No SFTP, public-key auth, agent forwarding, or port forwarding.
- Not a real shell: only the built-in commands work; there is no `sh`, no pipes,
  redirection, globbing, or environment variables.
- No quoting or escaping: command arguments are split on whitespace, so paths
  containing spaces are not supported by the shell command parser.
- `cat`/`hexdump` stream raw bytes; the host key loader caps files at 64 KB but
  the shell commands operate on files of any size the filesystem allows.
- Credentials and most behavior are fixed at compile time.

## Acknowledgements and licensing

- Built on [PSPSDK](https://github.com/pspdev/pspsdk),
  [wolfSSL](https://github.com/wolfSSL/wolfssl), and
  [wolfSSH](https://github.com/wolfSSL/wolfssh).
- wolfSSL and wolfSSH are dual-licensed (GPLv2 or a commercial license). If you
  distribute binaries that link them, make sure you comply with whichever
  license you build under.

No license is currently declared for this project's own source. If you intend to
share or redistribute it, add a `LICENSE` file stating your terms.
