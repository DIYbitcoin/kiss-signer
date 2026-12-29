#!/bin/sh
# Run from the repository root in a full Git checkout.
set -eu
export PYTHONDONTWRITEBYTECODE=1
python3 tools/check_vocab.py
python3 tools/check_doc_labels.py --selftest
python3 tools/check_doc_labels.py
python3 tools/check_links.py
python3 tools/gen_boards.py --check
python3 tools/gen_docs_shots.py --check
python3 tools/check_installer_version.py
python3 tools/make_release_notes.py --check
python3 tools/make_offline_zip.py --check
node --test tools/test_installer_speed.mjs

# Check the release manifests and SD updates as well as the browser images.
# Use an isolated keyring. Never import release keys into a user's keyring.
python3 - <<'PY'
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

root = Path('docs/installer')
meta = json.loads((root / 'release.json').read_text())
expected = meta['authenticity']['gpgFingerprint']
with tempfile.TemporaryDirectory() as home:
    def gpg(*args):
        return subprocess.check_output(['gpg', '--homedir', home, '--batch',
                                        '--no-options', *args], cwd=root, text=True)
    gpg('--dearmor', '--output', str(Path(home) / 'release.gpg'), 'kiss_signer_pgp.asc')
    status = gpg('--no-default-keyring', '--keyring', str(Path(home) / 'release.gpg'),
                 '--no-auto-key-retrieve', '--status-fd', '1', '--verify', 'SHA256SUMS.asc', 'SHA256SUMS')
    valid = [line.split() for line in status.splitlines() if line.startswith('[GNUPG:] VALIDSIG ')]
    if len(valid) != 1 or expected not in (valid[0][2], valid[0][-1]):
        raise SystemExit('Unexpected signer of SHA256SUMS')
files = {}
for board in meta['boards']:
    image = Path(board['browserFirmware']['path'])
    for path in (image, image.with_name(image.stem + '-update.bin'), Path(board['manifest'])):
        files[path.name] = hashlib.sha256((root / path).read_bytes()).hexdigest()
lines = (root / 'SHA256SUMS').read_text().splitlines()
if sorted(lines) != sorted(f'{digest}  {name}' for name, digest in files.items()):
    raise SystemExit('Release files differ from signed checksums')
print(f"Verified {len(files)} signed files for {meta['version']}")
PY
