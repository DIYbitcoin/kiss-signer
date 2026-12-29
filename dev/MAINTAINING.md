# Maintaining

For people with write access. Contributors only need
[CONTRIBUTING.md](../CONTRIBUTING.md).

Follow the [publication review](PUBLICATION.md) before any external submission.

## Branches

This repo publishes reproducible firmware hashes and invites people to rebuild
and compare them, so `main` has to stay stable.

| | `develop` | `main` |
|---|---|---|
| Desktop CI green | required | required |
| Run on a real device | not required | **required** |
| Tagged | no | yes, at each release |
| Reproducible hashes published | no | yes, at each release |

Everything lands on `develop` first. `main` moves when a release is cut. The
one exception is [text on main](#text-on-main-without-a-release).

## Cutting a release

```bash
git checkout main
git merge --no-ff develop
git tag -a vX.Y.Z -m "..."
```

Pushing this merge triggers `reproducible-build.yml`, which rebuilds both release
lanes in the pinned Docker ESP-IDF toolchain and publishes the firmware hashes.
Only push work you are willing to stand behind.

## Text on main without a release

GitHub shows `README.md` and `CONTRIBUTING.md` from `main`. To update
`CONTRIBUTING.md`, push it to `develop` first. Then copy it to `main` with the
files it links to.

```bash
git switch main
git pull
git checkout develop -- CONTRIBUTING.md dev/MAINTAINING.md dev/PUBLICATION.md
git commit -m "Update the contributing guide" -m "[skip ci]"
git switch develop
git push origin main
```

Push from `develop` as shown, because the push hook needs scripts that `main`
gets at the next release. `[skip ci]` skips every check on GitHub for this push,
the firmware builds too, so copy only text that passed on `develop`. Do not
merge `develop` and do not tag. Nothing is released and the website does not
change.

Edit `README.md` on `main` by hand, because it describes the released firmware,
and put `[skip ci]` in that commit too.
If the next release merge conflicts in a copied file, keep the `develop` version.

## Website and firmware files

Work on `develop` for these.

Pages publishes the validated contents of `docs/` from `develop`. The default
GitHub README and scheduled workflows come from `main`. Verify the first
scheduled run after a workflow reaches the default branch, including weekly
fuzzing and the external link check. A successful push run does not establish
that a scheduled run occurred.

The hosted installer needs one USB image and one SD update per release board
in `docs/installer/firmware/`. `tools/release_boards.sh` lists the boards. Keep
the release metadata, manifests, signatures and checksums together. The
unsigned images in `docs/test/firmware/` have their own revision ranges and
availability in `docs/test/builds.json`.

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
