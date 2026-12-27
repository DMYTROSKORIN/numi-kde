# Release and Contribution Rules

This project is public. Keep commits, releases, and metadata clean.

## Authorship

All commits must use the project owner as both author and committer:

```sh
git config user.name "DMYTROSKORIN"
git config user.email "dev@skorin.online"
```

Do not add `Co-Authored-By` lines for AI systems or individual models. Multiple AI
tools may help develop the project, but GitHub contributors must reflect the
repository owner only.

Merge commits that GitHub makes for a pull request (`gh pr merge --merge`) carry the owner's GitHub noreply
address as author and `GitHub <noreply@github.com>` as committer; that is expected.

Before committing, verify:

```sh
git log -1 --format='%an <%ae> / %cn <%ce>'
git shortlog -sne --all
```

## Workflow (GitHub Flow)

Every change goes through a branch and a pull request; `main` receives only merges and the
version-bump commit of a release.

```sh
git checkout main && git pull
git checkout -b feature/short-description   # or fix/...
# work, commit — tests green before each commit
git push -u origin feature/short-description
gh pr create --base main --head feature/short-description --title "..." --body "..."
# wait for CI (Build & Test, Static Analysis, ThreadSanitizer), then
gh pr merge <n> --merge --delete-branch
```

## Tests

Run the whole suite before every commit. The D-Bus contract test needs a session bus:

```sh
cmake -S kde -B kde/build -DCMAKE_BUILD_TYPE=Debug -GNinja
cmake --build kde/build -j$(nproc)
dbus-run-session -- ctest --test-dir kde/build --output-on-failure --timeout 300
```

Targets: `qalc-math`, `documentmodel`, `editor-keyhandlers`, `kwinrules`, `kwinscript-dbus`, `kde-integration`
(global shortcut policy, settings accessibility), `golden`, `golden-de_DE`, `golden-es_ES`, `golden-ru_RU` (skipped when the locale is
not installed), `engine-stress`, `engine-process`, `history`, `install-helper`, `semgrep-wrapper`, `uninstall-purge`,
`qmllint` (registered only when qmllint is found). Golden documents: `./kde/build/numi-kde-tests golden --record`
regenerates `kde/tests/fixtures/golden/*.expected` after an intended output change — review the diff.
Exchange rates in tests come from `kde/tests/fixtures/rates.json`, never from the network.

Before a release that touches window handling, run the live check on a Plasma Wayland session:
`scripts/e2e-window-position.sh`.

## Semgrep

Use the tracked hook path:

```sh
git config core.hooksPath .githooks
```

The pre-commit hook runs `scripts/check-semgrep.sh` on staged source files with the repository-local
`.semgrep.yml` (`system()`, `popen()`, `strcpy()`, `sprintf()` are forbidden). Neither the hook nor the
build use the online registry (`--config auto`): builds must not depend on network access.

Only rule findings block a commit. A semgrep that cannot run (not installed, `semgrep-core exited with -11`,
timeout) prints a warning and is skipped; `SEMGREP_STRICT=1` turns that into a failure. The script lifts the stack
limit (`ulimit -s unlimited`), which is what semgrep-core needs on this code base. Semgrep is not part of the
default CMake build: `cmake --build kde/build --target semgrep-check` runs it on demand, `-DNUMI_KDE_SEMGREP=ON`
makes it a dependency of `numi-kde` again. CI runs it on every PR.

## Packaging

The project ships **RPM only** (Fedora). DEB packages are not built or distributed.

- `CPACK_GENERATOR "RPM"` in `kde/CMakeLists.txt` — only RPM is configured.
- `install.sh` / `uninstall.sh` support Fedora (`dnf`) only.
- For other distributions, users build from source (see README).
- `scripts/check-rpm-contents.sh` lists every file and dependency the RPM must carry (both binaries, desktop file,
  AppStream metadata, notifyrc, polkit policy, KWin script, public key, all icon sizes); it runs on every PR and
  in the release job. It also enforces the Fedora packaging rules the CPack spec has to follow:
  - no `Qt_6.x_PRIVATE_API` requirement — QML is compiled to byte code only (`QT_QMLCACHEGEN_ARGUMENTS
    --only-bytecode`); the qmlcachegen C++ (AOT) path links private Qt symbols and would make every Qt minor
    update in Fedora uninstall or block the package;
  - `Release: 1%{?dist}`, not relocatable, `LICENSE` as `%license`, no ownership of system directories
    (`/usr/libexec`, `/usr/share/icons/hicolor/*/apps`, `/usr/share/kwin/scripts`, `/etc/pki/rpm-gpg`… —
    `CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION`), real file mtimes (CPack's built-in changelog is dated 2010);
  - hardened, stripped binaries: PIE, full RELRO (`BIND_NOW`), CET (`IBT, SHSTK`), FORTIFY (`__*_chk`) —
    `NUMI_KDE_HARDENING` (default ON) adds the flags Fedora's `%optflags`/`%build_ldflags` would.
- The release RPM is built once on Fedora 44 (the oldest supported release); the `install-test` job installs the
  signed package with dnf and runs `numi-kde --probe` on Fedora 44 and 45 before anything is published. CI builds,
  tests and packages on both.

> Do not add `CPACK_GENERATOR "DEB"` back. There is no CI job to build or test DEB,
> and `install.sh` would fail on Ubuntu/Debian with a 404 when trying to download a
> non-existent release asset.

## Signing

Every release RPM is signed in CI (`.github/workflows/release.yml`, step "Sign RPM").

- Key: `Numi-KDE Release Signing <dev@skorin.online>`, RSA 4096, fingerprint
  `7022A791 58931F41 31646599 411C68B8 56CEC16E`, expires 2029-09-04.
- Secrets: `RPM_SIGNING_KEY` (armored private key, no passphrase) and `RPM_SIGNING_KEY_ID` (fingerprint).
  The private key is stored nowhere else than GitHub secrets and the owner's password manager.
- Public key: `packaging/RPM-GPG-KEY-numi-kde` — committed, installed to `/etc/pki/rpm-gpg/`, uploaded with each release.
- Consumers verify with `rpmkeys --checksig` (must report `signatures OK`; an unsigned RPM prints only `digests OK`
  and exits 0) and check the signer key id `411c68b856cec16e` (`rpm -qp --qf '%{RSAHEADER:pgpsig}'`): the update
  helper, `install.sh`, and the release job itself.

Rotation: generate a new key, update the secrets, replace `packaging/RPM-GPG-KEY-numi-kde`, update `EXPECTED_KEY_ID`
in `kde/resources/numi-kde-install-update.sh` and `packaging/install.sh`, release. Installed clients verify the next
release with the key shipped by the *previous* package, so ship the new public key one release before switching the signer.

## Build Artifacts Policy

Build directories and packaged files are **gitignored** and must never be committed:

```
_CPack_Packages/
kde/build/
kde/build-*/
*.rpm  *.deb
release-*/
SHA256SUMS  (generated by CI during release — not a source file)
```

If you accidentally staged a build artifact, remove it with:

```sh
git rm -r --cached _CPack_Packages/ kde/build/ kde/build-release/
git rm --cached *.rpm *.deb SHA256SUMS 2>/dev/null || true
```

## Release Checklist

Runs **after** the feature PR is merged into `main`. The `CHANGELOG.md` entry and the
`<release>` element in `kde/resources/online.skorin.numi-kde.metainfo.xml` belong in the feature PR.

1. Bump `project(... VERSION X.Y.Z ...)` in `kde/CMakeLists.txt`.
2. Commit on `main` (version bump only):

```sh
git checkout main && git pull
git add kde/CMakeLists.txt
git commit -m "vX.Y.Z: <description>"
git push origin main
```

3. Tag and push — **this triggers CI and publishes the release:**

```sh
git tag vX.Y.Z
git push origin vX.Y.Z
```

The release job builds the RPM in a clean Fedora container, runs all tests under `dbus-run-session`,
signs the RPM, verifies the signature against the committed public key, verifies the RPM contents,
installs the RPM and runs `numi-kde --probe` (which spawns the real engine), then publishes the GitHub
Release with `numi-kde-X.Y.Z-x86_64.rpm`, `RPM-GPG-KEY-numi-kde`, `install.sh`, `uninstall.sh` and
`SHA256SUMS` in one step.

> **Never** use `gh release create <file>` or upload the RPM manually.
> Doing so creates a race condition: the local RPM is uploaded immediately, then CI
> replaces it with the CI-built one while generating SHA256SUMS — leaving a window
> where `install.sh` downloads the RPM but gets a 404 on SHA256SUMS.

### If the release job fails

Nothing was published (the release is created in the last step). Fix the cause through a normal PR,
then move the tag to the new `main` head — the tag never pointed at a published release:

```sh
git checkout main && git pull
git tag -d vX.Y.Z
git push origin :refs/tags/vX.Y.Z
git tag vX.Y.Z
git push origin vX.Y.Z
```

Tags that were never released stay in history only if they predate this rule (e.g. `v0.1.77`).

## Version Numbers

Patch releases (`0.1.X`) for everything so far; the version in `kde/CMakeLists.txt` is the single source,
compiled into both binaries (`numi-kde --version`, `numi-kde-engine --version`) and used by the RPM.
