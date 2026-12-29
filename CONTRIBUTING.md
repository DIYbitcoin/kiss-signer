# Contributing

> **Found a vulnerability?** Do not open an issue or a pull request for it.
> [SECURITY.md](SECURITY.md) says where to send it privately.

## Issue or pull request?

| | Issue | Pull request |
|---|---|---|
| What it is | A message that reports a problem or asks for something | A change to the files, ready for review |
| Open one when | Something is broken, or you want a feature | You have made the fix or feature yourself |
| Start here | [Bug report](https://github.com/DIYbitcoin/kiss-signer/issues/new?template=bug_report.yml) or [feature request](https://github.com/DIYbitcoin/kiss-signer/issues/new?template=feature_request.yml) | [Send a pull request](#send-a-pull-request) |

For a new feature, open a feature request before you build it. Some are
declined because the signer stays small on purpose. For help using the signer,
ask in the [Telegram group](https://t.me/KISS_signer).

## Never post these

Issues and pull requests are public. Never post any of these.

- seed words, passphrases or private keys
- public keys, such as an xpub, which show your balance and history
- wallet QR codes or real transaction files
- photos or screenshots that show addresses

Use a test wallet to show a problem.

## Send a pull request

Base it on `develop`, never on `main`. This repo's rule is one open pull
request per person, with one fix or feature in it. Drafts do not count.

Without write access, work in your own fork. Install the
[GitHub CLI](https://cli.github.com), sign in once with `gh auth login`,
then run these commands.

```bash
gh repo fork DIYbitcoin/kiss-signer --clone
cd kiss-signer
git switch -c my-change upstream/develop
# make your change, commit it, then run the checks below
git push -u origin my-change
gh pr create --base develop
```

With write access, clone this repo instead of forking it and start the branch
from `origin/develop`.

Do not name coding tools or agents in branch names, commits, files or the pull
request. The checks refuse them.

## Run the checks

```bash
bash tools/preflight.sh
```

This one command runs the local checks. It takes 10 to 30 minutes and
needs the following.

- Git, clang and Python 3. On a Mac, `xcode-select --install` installs all three.
- The Python package Pillow.
- LVGL, the screen library, at the version this repo uses. Get it once
  with the commands below.

```bash
LV=$(awk '/^  lvgl\/lvgl:/{f=1} f&&/version:/{print $2; exit}' dependencies.lock)
git clone --depth 1 --branch "v$LV" https://github.com/lvgl/lvgl.git managed_components/lvgl__lvgl
```

Pull requests also run checks on GitHub, with a firmware build for each release
board unless only text changed.

## Device testing

The checks run without a board, so they cannot see a real screen, camera or
touch. Any change to the display, QR codes, animation, camera, SD card, buttons
or touch must run on a real device before it reaches `main`, on each release
board it affects. These are the release boards.

- Guition 4.3in (`guition`)
- Waveshare 3.5in (`ws35`)
- Guition 7in (`jc1060`)

A change to `main/kiss_board.h`, or to a release board's `main/board_*.c` or
`sdkconfig` file, needs all three. In the pull request, say which boards you
tested. If you have none, say so.

## Branches

- **`develop`** takes all new work. Its checks must pass, but it may not have
  run on a device yet.
- **`main`** holds the latest release.

Maintainers can read about releases and website files in
[dev/MAINTAINING.md](dev/MAINTAINING.md).
