---
name: ant-deploy
description: Copy the current markee tree to the Linux computer "ant" on the home LAN, build and install it there, restart the markee systemd user service, and send a test frame.
disable-model-invocation: true
argument-hint: "[--host ant] [--dir src/markee] [--no-restart] [--check]"
---

# Deploy markee to "ant"

Run the helper script from the repository root:

```bash
bash .claude/skills/ant-deploy/scripts/deploy.sh $ARGUMENTS
```

The script does these steps and stops at the first error:

1. Checks that `ssh <host>` works without a password prompt.
2. Copies the source tree with `rsync` (it skips `.git`, `build/`, binaries
   and object files).
3. Runs `make` and `make install` on the host (installs to `~/.local`).
4. Restarts the `markee` systemd user service (unless `--no-restart`).
5. Reads `GET /info` and shows "DEPLOYED" on the display.

`--check` does only step 1 and step 5.

Defaults: host `ant` (or `$ANT_HOST`), remote folder `src/markee` in the remote
home folder (or `$ANT_DIR`).

## If a step fails

- **ssh asks for a password or fails:** tell the user to set up an SSH key
  (`ssh-copy-id ant`). Do not type a password.
- **raylib not found:** tell the user to run
  `.github/scripts/install-raylib.sh 6.2` on ant one time.
- **No markee service:** the first time, the user must run on ant:
  `systemctl --user enable --now markee` from a graphical login.
- **Build errors:** fix them on this computer first (`make test`), then run
  the skill again. Do not edit files on ant.

Report the output of `GET /info` (resolution and version) to the user.
