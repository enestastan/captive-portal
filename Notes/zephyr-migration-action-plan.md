# Zephyr Migration — Action Plan

Separate, from-scratch Zephyr port of the captive-portal firmware, for learning purposes.
The existing `captive-portal` repo (ESP-IDF) stays untouched. This plan targets a new
project directory (e.g. `~/Workspace/ESP`), built and developed inside a Docker devcontainer.

Decisions already made:
- Workspace topology: **T2** (app repo is the west manifest repo; Zephyr + modules fetched
  as siblings via `west update`, not committed to the app's git repo).
- Toolchain delivery: **Docker**, based on the official Zephyr CI image
  (`ghcr.io/zephyrproject-rtos/ci`) rather than a hand-rolled Dockerfile per board — one
  image covers any board/architecture, since the image only provides the toolchain layer;
  the per-project Zephyr version is pinned separately via each project's `west.yml`.
- Board: ESP32-C6 (RISC-V core, not Xtensa — relevant for toolchain selection).

Nothing below has been executed yet.

---

## Phase 1 — Get the Docker image

1. Find the current tag for the official Zephyr CI image on `ghcr.io/zephyrproject-rtos/ci`
   (check the package's tags page directly rather than guessing a version — these tags track
   Zephyr release branches and change over time).
2. Pull it: `docker pull ghcr.io/zephyrproject-rtos/ci:<chosen-tag>`
3. Sanity-check it: `docker run --rm ghcr.io/zephyrproject-rtos/ci:<chosen-tag> west --version`
   — confirms west and the toolchains are present before building anything on top of it.
4. Record the exact tag somewhere durable (it goes into the Dockerfile in Phase 2) — this is
   the reproducibility pin, equivalent to what `west.yml` does for Zephyr source.

## Phase 2 — Build a thin image on top of it

Wrap the CI image in a small project Dockerfile to add what it doesn't include: a non-root
user matching the host UID/GID (clean bind-mount permissions), `dialout`/serial group
membership for flashing, any VS Code server prerequisites. This wrapper is generic — not
board- or project-specific — so it's reusable as-is by future Zephyr projects.

1. `Dockerfile`:
   ```dockerfile
   FROM ghcr.io/zephyrproject-rtos/ci:<pinned-tag>
   ARG USERNAME=dev
   ARG USER_UID=1000
   ARG USER_GID=1000
   RUN groupadd --gid $USER_GID $USERNAME \
       && useradd --uid $USER_UID --gid $USER_GID -m $USERNAME \
       && usermod -aG dialout $USERNAME
   USER $USERNAME
   ```
   (UID/GID should match the host user — check with `id -u` / `id -g` — so files created in
   the bind-mounted workspace aren't root-owned on the host.)
2. Build it: `docker build -t zephyr-dev:local .`
3. Smoke-test: `docker run --rm -it zephyr-dev:local west --version` as the non-root user.

## Phase 3 — Create the project folder (future git repo)

1. `mkdir -p ~/Workspace/ESP && cd ~/Workspace/ESP`
2. `git init`
3. Add a `.gitignore` covering `build/` (the directory `west build` creates inside the app).
   The fetched `zephyr/`/`modules/` siblings live *outside* this repo per the T2 layout, so
   they don't need ignoring here.

## Phase 4 — Devcontainer configuration

1. `.devcontainer/Dockerfile` — the Phase 2 Dockerfile, moved here (or referenced via
   `build.dockerfile` in devcontainer.json).
2. `.devcontainer/devcontainer.json` — key pieces:
   - `"build": { "dockerfile": "Dockerfile" }`
   - `runArgs` including device passthrough for flashing, e.g.
     `["--device=/dev/ttyACM0"]` (confirm the actual device node once the board is plugged
     in — may enumerate differently).
   - A mount for the workspace's sibling directories (`zephyr/`, `modules/`) so
     `west update`'s multi-GB fetch persists across container rebuilds — e.g. mount the
     parent `~/Workspace` (not just the app folder) into the container, so `.west/`,
     `zephyr/`, and `modules/` land somewhere durable on the host.
   - `remoteUser`: the non-root user from Phase 2.
   - `customizations.vscode.extensions`: at minimum a Zephyr/C-Cpp toolchain extension
     (e.g. Nordic's "nRF Connect for VS Code" or plain C/C++ + CMake Tools), so builds and
     IntelliSense work from inside VS Code.

## Phase 5 — Sample app that builds via the devcontainer

1. Inside `~/Workspace/ESP` (on host, or once the container is up):
   - `west.yml` — manifest importing a specific Zephyr revision (pin a tag compatible with
     the SDK bundled in the chosen CI image tag from Phase 1).
   - `CMakeLists.txt`, `prj.conf`, `src/main.c` — minimal "hello world"/blink app.
2. Open the folder in VS Code, "Reopen in Container" — builds/starts the devcontainer from
   Phase 4.
3. Inside the container: `west init -l . && west update` — fetches Zephyr + `hal_espressif`
   as siblings.
4. `west build -b <esp32c6-board-target> .` — confirm the exact board identifier via
   `west boards | grep -i esp32c6` first; Zephyr's board naming (especially for multi-core
   SoCs like the C6's HP/LP cores) varies by version.
5. If a board is attached and passed through via Phase 4's `runArgs`: `west flash` to
   confirm the serial passthrough works end-to-end.
