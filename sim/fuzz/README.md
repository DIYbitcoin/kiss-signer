# Fuzz targets

Each file here feeds one kind of outside input to the code the device runs,
with memory and number checks on, and stops if the signer breaks a rule of its
own.

| Target | What it plays |
|---|---|
| `psbt` | a coordinator's PSBT: loaded, signed where the signer allows it, and compared with the review |
| `qr` | QR codes shown to the camera, plain and animated |
| `camera` | the picture itself, and one symbol's cells |
| `reader` | a USB card reader or FIDO key that answers with anything |
| `card` | a Satochip or SeedKeeper that answers with anything, outside and inside the encrypted channel |
| `backup` | encrypted backups, sealed seeds, and what an opened backup holds |
| `files` | the usage line, a message to sign, a firmware file |

`.github/workflows/weekly-fuzz.yml` runs them all every week. `seeds.tgz`
holds the inputs a run starts from.

## By hand

On Linux, with clang and its libFuzzer:

```sh
export KISS_SIM_TMP=/tmp/kiss-fuzz
bash sim/fuzz/build.sh psbt
bash sim/fuzz/run.sh psbt 60 /tmp/kiss-fuzz/corpus /tmp/kiss-fuzz/finds
```

A Mac's own clang has no libFuzzer. It can still run saved inputs:

```sh
bash sim/fuzz/build.sh replay psbt
/tmp/kiss-fuzz/replay_psbt <file>
```

## When a run finds something

The run goes red and its log names the target. The input and the report are in
the run's artifact, encrypted, because this repo is public and the find may be
a hole that is not fixed yet. Whoever holds the key opens it with:

```sh
openssl cms -decrypt -binary -inform DER -in finds-psbt.cms -inkey finds-key.pem | tar -xz
```

Found something yourself? [SECURITY.md](../../SECURITY.md) says where to send
it.
