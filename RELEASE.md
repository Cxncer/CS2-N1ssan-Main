# n1ssan — Release Procedure

How a version is built, named, verified, and published. Environment setup is in
[DEVELOPMENT.md](DEVELOPMENT.md); cross-component contracts are in
[contracts.md](contracts.md) and failure codes in [failure-taxonomy.md](failure-taxonomy.md).

## Versioning

`VERSION` at the repository root holds the release version in the form
`<channel>.Build.v<MAJOR>.<MINOR>.<PATCH>` — for the first release:
`Beta.Build.v1.0.0`.

| Change | Bump |
| --- | --- |
| New operation or user-facing capability | vMAJOR.MINOR+1.0 |
| Bug fix, diagnostics, packaging, docs | vMAJOR.MINOR.PATCH+1 |
| Contract break (a component can no longer read another's document) | vMAJOR+1.0.0 |

`channel` is `Alpha`, `Beta`, or `Release`; moving to a stable build renames the
channel without changing the numbers (`Beta.Build.v1.4.2` → `Release.Build.v1.4.2`).

### Building a release

One command asks for the version, writes `VERSION`, builds everything, and records the
release:

```powershell
release\n1ssan-release.bat                      # prompts for the new version
release\n1ssan-release.bat Beta.Build.v1.0.1    # unattended
```

The build refuses the current version, invalid formats, and writes nothing when the
prompt is cancelled or the build fails. `release\n1ssan-release.bat build` re-uses
whatever `VERSION` already contains (useful for a rebuild of the same version).

Component repositories carry no version of their own; a release is defined by the
commit set recorded in its manifest.

## Artifacts

A release build produces one staged folder and one archive:

```
release/
  n1ssan/                         staged runtime layout
    n1ssan-launcher.exe           single-file, self-contained (DOMINATE)
    assets/icons/                 launcher window art
    data/manifest.json            build manifest: commits, contracts, artifact hashes
    data/offsets.json             offset dataset the launcher checks and rewrites
    dll/n1ssan-dll.dll
    dll/MinHook.x64.dll
    dll/n1ssan-radar.dll          Rada observation component (administrator-only)
    injector/n1ssan-injector.exe
    runtime/node.exe
    runtime/bridge/server.js
    runtime/package.json
    runtime/node_modules/
    web/dist/index.html
    web/dist/obsidian.html
    web/dist/assets/
  n1ssan-<version>-win64.zip      the same folder, compressed
  n1ssan-delta-from-<old>-to-<new>.zip   changed files from an older archive
  n1ssan-build.json               build marker: version and build number
```

Each build also writes one delta archive for every previous release archive still in
`release/` whose launcher can read deltas (v1.0.4 and newer). A delta holds only the
files that changed plus a `delta.json` list of removed paths. The launcher downloads
the delta that matches its installed version and falls back to the full archive when
no match exists.

Only the launcher executable sits at the package root — everything it needs is in a
folder — and `verify-package` fails the build if a stray file appears there. The
launcher is published as a single-file executable for that reason;
`AppContext.BaseDirectory` still resolves to the folder holding the exe, so its
`dll\`, `injector\`, `runtime\` and `web\` discovery is unchanged.

Naming: `n1ssan-<version>-win64.zip` — for example
`n1ssan-Beta.Build.v1.0.0-win64.zip`. Never republish a version that has shipped; bump
instead. Keep every published archive: it is the rollback target. Each build also adds
one line to `## Release History` in `Operation Roadmap.md`.

The staged DLL folder holds one runtime plus the Rada observation component. Never add
`n1ssan-gloves`, `n1ssan-matchdetect`, or `n1ssan-attribdetect` binaries from
`supporting/` — those are development references, and a second copy hooking
FrameStageNotify crashes the client during a match. `n1ssan-radar.dll` is not in that
class: it installs no hooks at all (it only reads), and n1ssan-dll's trigger resolves it
as a sibling path, so omitting it would ship an Armory whose Rada panel can never activate.
`tools/verify-package.ps1` enforces both halves — the component must be present, and any
other `n1ssan*.dll` still fails the package.

## Build

```powershell
release\n1ssan-release.bat build    # build, stage, write manifest, create the archive
release\n1ssan-release.bat verify   # builds + every automated check, nothing staged
release\n1ssan-release.bat dll      # one component, no staging/archiving
```

The script builds in this order: native DLL (MSBuild x64 Release) → injector
(`dotnet publish` win-x64 self-contained) → launcher (`dotnet publish` win-x64
self-contained) → Bridge + web bundle (`npm run build:production`, including the packaged
Bridge output and production `node_modules`) → staging → manifest → archive.

`manifest.json` records the product version, platform, build time, the main repository and
every component commit, the contract versions in force, and the size and SHA-256 of every
runtime artifact. A build is only reproducible when the manifest's commit set is used:
check out those commits in the main repository and each submodule before rebuilding.

## Compatibility rules

All components in a release must come from the same commit set. The contracts they must
agree on (also recorded in the manifest):

| Contract | Version | Writer → Reader |
| --- | --- | --- |
| DLL status record | protocol 2 (accepts 1) | DLL → Launcher, Injector watcher, Bridge, status harness |
| Injector outcome | `code=<n> name=<CODE>` | Injector → Launcher |
| Armory inventory | schema 1 | Bridge → UI, native inventory |
| Armory equipment | document 1 | Bridge → native projection |
| Loadout runtime document | 2 (attachments 1) | Bridge → DLL |
| Integration snapshot | 3 | Bridge → UI |
| Loadout profiles | 1 | Bridge → UI |
| Rada component interface | struct size check (no version number) | n1ssan-dll trigger → n1ssan-radar module |

A newer component must keep reading the previous document version; a reader must reject a
document from a newer version instead of guessing. When a contract changes, update
`contracts.md`, the writer, every reader, and the tests in the same change.

## Verification checklist

Before publishing:

1. `release\n1ssan-release.bat verify` — native DLL and the Rada component build, status harness 38/38, launcher and
   injector build, Bridge `tsc -b` clean, `npm test` 177/177, `npm run build` clean.
2. `release\n1ssan-release.bat build` — packaging succeeds and writes only
   `release/n1ssan-<version>-win64.zip`; inspect `n1ssan/data/manifest.json` inside the archive and
   confirm the component commits are the intended ones.
3. `release\n1ssan-release.bat verify-package` (`tools/verify-package.ps1`) — required files
   present including `dll/n1ssan-radar.dll`, every binary x64, only the runtime and known components in
   `dll/`, manifest version matching `VERSION`, and every recorded artifact hash still matching disk.
4. Unpack the archive and launch `n1ssan/n1ssan-launcher.exe` on a clean data directory
   (`%LOCALAPPDATA%\n1ssan` moved aside) and confirm the launcher reaches READY.
5. In game: apply a Loadout profile and an Armory inventory; confirm skins, stickers, and
   one charm per gun; confirm the Diagnostics panel shows READY or DEGRADED with a code.
6. Confirm no `FAILED` status record or `RESULT=FAIL` line remains from the test session.

Steps 3–5 require a machine with CS2 and cannot be performed by the build script.

## Publishing

1. Commit and push every component, then the main repository's submodule pointers.
2. Run the release build and keep `release/n1ssan-<version>-win64.zip` (its
   `n1ssan/data/manifest.json` travels inside the archive).
3. Run `release\n1ssan-release.bat publish`. It uploads the archive, its
   matching delta archives, and `n1ssan-build.json` to the GitHub release for
   `VERSION` and generates
   `release/release-notes-<version>.md` from the commits since the previous
   version tag. An existing release gets the new archives in place of the old
   ones, stale archives are removed, and its notes are replaced. Supply a
   hand-written notes file with `tools/publish-release.ps1 -NotesFile <path>`
   when the generated list needs editing. Use `-DryRun` to check the paths
   without uploading.
4. Record the release (version, manifest commit set, verification notes) in
   `Operation Roadmap.md`. The build already adds the Release History line.

## Rollback

Restore the previous archive over the installed folder. User data in
`%LOCALAPPDATA%\n1ssan` is never touched by a release build or rollback, and no migration
is allowed to delete it; keep a copy before any data-layout change.
