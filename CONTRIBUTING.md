# Contributing

> **Found a vulnerability?** Do not open a pull request or an issue for it.
> [SECURITY.md](SECURITY.md) says where to send it privately.

Install local checks with `sh tools/install_hooks.sh`. Follow the full
[publication review](dev/PUBLICATION.md) before any external submission.

## Branches

Two long-lived branches. The split exists because this repo publishes
reproducible firmware hashes and invites you to rebuild and compare them, so
`main` has to mean something stable.

| | `develop` | `main` |
|---|---|---|
| Desktop CI green | required | required |
| Run on a real device | not required | **required** |
| Tagged | no | yes |
| Reproducible hashes published | no | yes, automatically |

- **`develop`** is the trunk. Everything lands here first. It must always
  pass `desktop-tests.yml`: generator drift, crypto vectors, sim smoke
  walks, BlueWallet interop. It may still be unproven on a device.
- **`main`** is the release line. It only moves when a release is cut,
  merged `--no-ff` from `develop` and tagged. Never commit to it directly.

**Base your pull requests on `develop`.** One open pull request at a time,
and one fix or feature in each: GitHub limits contributors without write access
to one open pull request (drafts do not count), so the next waits until the
last is merged or closed.

```bash
git checkout develop
git checkout -b feat/my-change
# ... work, keep desktop CI green ...
gh pr create -B develop
```

## Device testing

Desktop CI runs everything that proves correctness *without* hardware. That
is deliberately not enough for `main`. Anything touching display, QR or
animation, camera, SD card, buttons, or touch must be run on a real device
before it crosses -- on each board the change touches, and a change under
`main/board_*.c`, `main/kiss_board.h` or `sdkconfig.ws35` needs the 3.5in
board's verdict as well as the Guition's. A missing glyph draws a blank
placeholder box, and CI cannot see that.

## Cutting a release

```bash
git checkout main
git merge --no-ff develop
git tag -a vX.Y.Z -m "..."
```

Pushing `main` triggers `reproducible-build.yml`, which rebuilds both
release lanes in the pinned Docker ESP-IDF toolchain and publishes the
firmware hashes. Only push work you are willing to stand behind.

### Website and firmware files

Pages publishes the validated contents of `docs/` from `develop`. The default
GitHub README and scheduled workflows come from `main`. Verify the first
scheduled run after a workflow reaches the default branch, including weekly
fuzzing and the external link check. A successful push run does not establish
that a scheduled run occurred.

The hosted installer needs one USB image and one SD update per release board
in `docs/installer/firmware/`. Keep the release metadata, manifests, signatures
and checksums together. The unsigned images in `docs/test/firmware/` have
their own revision ranges and availability in `docs/test/builds.json`.

1. Edit models, chip revisions and product links in `docs/boards.json`.
   Run `python3 tools/gen_boards.py` to update the README, guide and installer.
2. Keep the guide matched to the commit in `installer/release.json`.
   Verify the setup, update and recovery steps on each release board.
   Run `python3 tools/check_doc_labels.py --refresh-media` to refresh release
   frames from that commit. Keep development demos clearly labeled.
3. Write the change summary and update advice in `CHANGELOG.md`. Regenerate
   the notes with `python3 tools/make_release_notes.py --write`. Each new
   offline release zip includes its matching guide and media.
4. Run `sh tools/site/validate.sh` in a full checkout with Python 3, Node and
   GnuPG. For browser checks, run `npm ci --ignore-scripts --prefix tools/site`,
   then `node tools/site/browser.mjs` with Chrome installed. Set `CHROME_PATH`
   to the executable to use another Chromium installation.
