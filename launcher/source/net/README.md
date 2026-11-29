# Launcher updater: release signing

The updater (`update_service.cpp`) asks the GitHub API for this repo's newest release
(`api.github.com/repos/KawaiiBunga/KartPadNX/releases`, drafts skipped, pre-releases count, as for the
web builder). Only that release is considered: if it has no update files, the launcher is up to date,
so an older launcher is never offered. It downloads two of its assets:

| File | Content |
|---|---|
| `manifest.json` | release metadata: `schema` (1), `version`, `channel`, `released`, `changelog`, and `components` with the launcher's `file`, `size`, `sha256`, `code_sha256` and `url` |
| `manifest.json.sig` | base64 (standard alphabet) of the 64-byte Ed25519 signature of the **exact bytes** of `manifest.json`; trailing whitespace is ignored |

It verifies the signature against the public key pinned in `release_key.h` before parsing the
manifest, then checks the downloaded NRO's size and SHA-256 against the manifest. A release
build refuses to compile with `MKW_UPDATER_ALLOW_UNSIGNED`.

`code_sha256` covers the NRO without its assets section (icon, NACP, RomFS). The PC builder packs the
games into the RomFS of the same launcher ELF, so a player's launcher compares equal to its release and
an update is offered only when the launcher code changed.

The release launcher carries no games. Before it replaces itself, the updater unpacks every game the
current launcher bundles into `.games/`; the new launcher lists and starts games found there
(`state.json`), and "Free up space" only removes games it can unpack again. Games themselves never
come from a release: they change only with the next build from the player's own disc.

Never edit or reformat `manifest.json` after signing: the signature covers its raw bytes.

## Making a release

`aio\publish.ps1` does it with every release: it builds the game-free `mkw-launcher.nro` from the same
launcher ELF as the builder, then writes, signs and attaches `manifest.json` and `manifest.json.sig`.
The key is `private\release\mkw-release-ed25519.key` (or the file `KPNX_RELEASE_KEY` names); the first
run makes it with `sign-manifest.py --gen-key KEY --write-header`, which also pins it in `release_key.h`.
By hand (`builder/build-release.sh` prints the same):

```bash
python3 builder/make-manifest.py build/release/<tag>/mkw-launcher.nro <version> --output manifest.json
python3 builder/sign-manifest.py manifest.json --key <private key> --output manifest.json.sig
python3 builder/sign-manifest.py manifest.json --output manifest.json.sig --verify-only
```

The private key stays outside the repository; keep a backup (a lost key means players install the
next launcher by hand). `sign-manifest.py --gen-key KEY` alone makes a throwaway test key pair (CI uses
one with `--public-key`); a test-key signature does not verify against the pinned release key.
