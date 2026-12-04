# n1ssan — Component Contracts

Maintained reference for every document, file, and endpoint one component consumes
from another. Failure codes live in [failure-taxonomy.md](failure-taxonomy.md);
diagnostics transport is documented here and in that file.

Versioning rule for all persisted documents: **additive only**. A reader must accept
a document whose `version`/`schemaVersion` it knows, and must reject (not silently
repair) a document from a newer version. Renaming or re-typing an existing field
requires a new version and a migration that preserves user data.

## 1. Armory inventory document

| | |
| --- | --- |
| Writer | Bridge (`bridge/armory-store.ts`) |
| Readers | Bridge API, Armory UI, native `ArmoryInventory` |
| File | `%LOCALAPPDATA%\n1ssan\configs\armory-inventory.json` |
| Version | `schemaVersion: 1` |
| Validation | `src/armory/contracts.ts` (structural, revision, profile identity, container links) |

Owned item instances. `revision` increases on every accepted write; a write carrying
a stale revision is rejected with a conflict error rather than overwriting.
Every attachment and slot references an instance ID, never a catalogue key.

### Item kinds and Storage Units

`skin`, `sticker`, `charm`, `graffiti`, `music_kit` and `storage_unit`. A storage unit
is CS2's casket tool (definition 1201): it is a single instance, carries no
customization, and is projected first so the stored items can name it. An instance
may carry `containerId`, the instance id of the `storage_unit` holding it. Only a
storage unit may be named, an item cannot contain itself, and a storage unit cannot
be stored in another. Stored items stay in the document, remain counted in the
workspace totals, and are hidden from `All items` in the Armory. CS2's own storage
screen is not mirrored back yet: storing in game does not change the document.

## 2. Armory equipment document

| | |
| --- | --- |
| Writer | Bridge (`bridge/armory-equipment-store.ts`) |
| Readers | Bridge API, native equipment projection |
| File | `%LOCALAPPDATA%\n1ssan\configs\armory-equipment.json` |
| Version | equipment document version 1 |
| Validation | `src/armory/equipment.ts` |

Assignments reference owned instance IDs plus the inventory revision and active
profile they were resolved against. Equipment is not a loadout: it never contains
catalogue selections.

## 3. Loadout runtime projection

| | |
| --- | --- |
| Writer | Bridge (`projectLoadoutRuntime` in `src/armory/runtime-config.ts`) |
| Reader | Native DLL (`PlanA`, `loadout.cpp`) |
| File | `%LOCALAPPDATA%\n1ssan\configs\n1ssan-data.json` |
| Version | document version 3, attachment projection version 1, containers version 1 |

Version 3 adds `containerInstanceId` (the Storage Unit an item is stored in, given as
the unit's Armory instance id) and `itemsCount` on a storage unit. A reader that does
not know version 3 must reject the document rather than project stored items as loose.

Loadout mode's items. The legacy `/skins` snapshot lives in a separate file
(`n1ssan-legacy-loadout.json`) and must never be mixed into this document: the DLL
would read items CS2 cannot create.

## 4. Loadout profiles

| | |
| --- | --- |
| Writer | UI through `bridge/loadout-profiles-store.ts` |
| Reader | Bridge API, Loadout UI |
| File | `%LOCALAPPDATA%\n1ssan\configs\loadout-profiles.json` |
| Validation | `LoadoutValidationError` on structural mismatch |

Catalogue selections and equipment intent per profile. A newly created profile is
empty; duplicating is the explicit copy operation. Legacy browser-stored loadouts
migrate into a separate profile during `config-migration`.

## 5. Integration snapshot and simulator

| | |
| --- | --- |
| Writer | Bridge (`src/integration/local-snapshot.ts`) |
| Reader | `GET /integration/snapshot`, `GET /integration/simulator` |
| Version | snapshot schema version 3 |

Local hand-off validation only. It confirms the documents are internally consistent;
it does not prove in-game application.

## 6. Runtime mode

| | |
| --- | --- |
| Writer | Bridge (`runtime_mode.cpp` watcher on the native side) |
| Reader | DLL activation thread, Loadout preflight |
| File | `%LOCALAPPDATA%\n1ssan\configs\runtime-mode.json` |

`loadout` or `armory`. The DLL starts mode-neutral and only adopts a source after
this file names one and the compatibility preflight passes.

## 7. DLL status record

| | |
| --- | --- |
| Writer | DLL (`src/diagnostics/log.cpp`) |
| Readers | Launcher (`DllStatusMonitor`), Bridge (`bridge/diagnostics.ts`), status harness |
| File | `%LOCALAPPDATA%\n1ssan\status\cs2-<pid>.status` (TEMP fallback) |
| Version | protocol 2 (protocol 1 still accepted) |

`N1SSAN_STATUS|2|<utc>|<pid>|<build>|<state>|reason=<text>|code=<CODE>`, replaced
atomically. States: `INITIALIZING`, `CHECKS_PASSED`, `READY`, `DEGRADED`, `FAILED`.
The heartbeat interval is 10s; anything older than 30s is stale, never READY.
The `reason` of `READY`/`DEGRADED` carries the signature health summary
(`signatures=<resolved>/<total>`), so an outdated build is visible before an apply
fails.

## 8. Injector outcome

| | |
| --- | --- |
| Writer | `development/n1ssan-injectorv2` (stdout, captured by the launcher) |
| Reader | Launcher `InjectorRunner` |

`RESULT=OK pid=<pid> status=injected dll="<path>"` or
`RESULT=FAIL code=<n> name=<CODE>`. Exit codes stay numeric for process-level
consumers; `name=` is the taxonomy code.

The same outcome is written as `%LOCALAPPDATA%\n1ssan\status\injector.json`
(`code`, `ok`, `pid`, `message`, `atUtc`). The Bridge reads that file for the loader
source of `GET /diagnostics`; it is replaced on every injector run and never appended to.

## 9. Apex offset dataset

| | |
| --- | --- |
| Writer | `development/n1ssan-apex` (`n1ssan-apex.exe`, the `Update Offset` action) |
| Readers | Apex (`Find Offset`), `release\n1ssan-release.bat` staging, `tools/verify-package.ps1` |

The signature and offset dataset ships with the release as `data/offsets.json`
(beside the two executables, never loose at the package root), and lives in
`development/n1ssan-apex/definitions/offsets.json` in the workspace. `N1SSAN_APEX_DATASET`
overrides the lookup; otherwise Apex searches `offsets.json`, `data/`, `resources/`
and `definitions/` from its own folder upward.

```json
{
  "schemaVersion": 1,
  "dataset": "n1ssan-offsets",
  "version": "2026.11.13.1",
  "updatedAt": "2026-11-13T00:00:00Z",
  "entries": [
    {
      "name": "dwEntityList",
      "module": "client.dll",
      "pattern": "48 8B 1D ? ? ? ? 48 89 1D ? ? ? ?",
      "displacement": 3,
      "rva": null
    }
  ]
}
```

- `pattern` is the same IDA-style text the native DLL scans for, so a hit in Apex
  means the DLL's own `AutoOffsets::Resolve` will hit too.
- `displacement` is the byte index of the `rel32` field inside the matched
  instruction; `rva` is the resulting module-relative address of the global.
- `rva` is `null` until verified. Apex reports a `null` baseline as `new` and an
  unchanged address as `match`, so an unverified value is never presented as current.
- `confidence` and `verifiedAt` are written by Apex when it applies a value. A
  signature hit alone is not trusted: Apex reads the pointer held at the resolved
  RVA and records `high` (aligned user-mode pointer), `medium` (unaligned pointer),
  or `low` (null, unreadable, or not a user-mode pointer).
- `Update Offset` only writes `high`/`medium` results; `low` and unresolved entries
  are reported as blocked and left as they were.
- `Update Offset` bumps `version` (last component + 1), rewrites `updatedAt`, and
  keeps the previous file as `offsets.json.bak`. A failed write leaves the old file
  intact.
- `verify-package` refuses a release whose dataset has an entry without `rva` or
  with `confidence: "low"`, so unverified findings cannot ship.

### Definition fetch

The source is configured, not hard-coded: `N1SSAN_APEX_SOURCE` (URL or path), or
`%LOCALAPPDATA%\n1ssan\configs\apex-source.json`:

```json
{ "url": "https://example.invalid/n1ssan/offsets.json" }
```

`file`/`path` is accepted instead of `url`. The fetched document must parse as this
schema with dataset name `n1ssan-offsets`; it replaces the dataset only after that
validation, keeping the previous file as `offsets.json.bak`, and clears the stored
scan so findings from the old dataset cannot be applied to the new one. HTTP uses
the bundled Windows `curl.exe`; no credentials are stored by the app.
- Readers accept schema version 1 and reject anything newer. Additive fields are
  allowed; renaming or dropping a field needs a version bump and a migration.

## 10. Bridge HTTP API

Bound to `127.0.0.1:3210`. All responses are `no-store` where they describe live
state.

| Endpoint | Method | Contract |
| --- | --- | --- |
| `/health` | GET | Bridge liveness, runtime mode, armory revision, item count |
| `/diagnostics` | GET | Consolidated diagnostics document (protocol 2) |
| `/armory` | GET/PUT | Armory inventory document (schema 1), revision-checked |
| `/armory/equipment` | GET/PUT | Equipment document |
| `/armory/apply` | POST | Push the active inventory into the native runtime |
| `/armory/events` | GET | SSE notifications: `armory`, `equipment` |
| `/loadout/profiles` | GET | Stored loadout profiles |
| `/loadout/apply` | POST | Push a Loadout selection into the runtime document |
| `/runtime-mode` | POST | Publish `loadout`/`armory`; reset clears the choice |
| `/integration/snapshot`, `/integration/simulator` | GET | Local contracts |
| `/session/heartbeat`, `/session/active` | POST/GET | Browser session tracking |
| `/radar/login`, `/radar/logout` | POST | Administrator session: scrypt-verified credential → HttpOnly cookie, throttled |
| `/radar/session` | GET | The signed-in administrator's identity and issued agent token |
| `/radar/enable`, `/radar/disable` | POST | Write or withdraw the native Rada switch for that session only |
| `/radar/state`, `/radar/health`, `/radar/diagnostics` | GET | Rada state, health, diagnostics — `401` until a session exists |
| `/radar/events` | GET | SSE observation feed |

The UI validates every document it accepts (`isDiagnosticsDocument`,
`parseArmoryDocument`); an unknown shape is a rejection, not a best-effort read.

## 11. Rada observation component

| | |
| --- | --- |
| Writers | `development/n1ssan-radar` (`n1ssan-radar.dll`, loaded into the game process by n1ssan-dll's trigger) and Bridge (`bridge/radar-auth.ts` writes the switch) |
| Readers | Bridge (`bridge/radar-feed.ts`, `/radar/*`) and the Armory Rada panel |
| Switch | `%LOCALAPPDATA%\n1ssan\configs\n1ssan-rada.json` — written only by an authenticated Bridge session |
| State document | `%LOCALAPPDATA%\n1ssan\radar\state-<pid>.json` (TEMP fallback) |
| Status record | `radar-<pid>.status`, protocol 2, in the DLL's status directory |

The native boundary is one struct: `development/CS2-n1ssan/src/rada/rada_interface.h`, included by both
projects so a changed field breaks one compile instead of becoming a runtime mismatch between two hand-written
copies. It carries its own size, and the module refuses a host whose size differs — that check **is** the version
mechanism for this contract; there is no separate number to bump, and `n1ssan-dll.dll` carries none of Rada's
observation code.

`state-<pid>.json`: `{ schemaVersion, seq, observedAtUtc, emitterPid, agent, map, localTeam, counts{T,CT},
bomb?, players: [{ entityIndex, steamId, team, health, name, model, colorIndex, armor, money, hasHelmet,
hasDefuser, position{x,y}, eyeYaw, weapons{primary, secondary, active, melee[], utilities[]}, carryingBomb }] }`.
`team` is `T` / `CT` / `none` / `spectator` (the engine's 2/3 is translated in the native module, never in the Bridge);
`localTeam` is one of those or `null`; `eyeYaw` is the **second** component of `C_CSPlayerPawn::m_angEyeAngles`
(yaw, not pitch); `bomb` is `{ kind: carried|planted, planted, ticking, defused, defusing?, fuseSeconds?,
defuseSeconds?, position{x,y} }`. Every field is read through the class and field name the CS2 Rada prototype proved
(`C_CSPlayerPawn`, `CCSPlayerController`, `CPlayer_WeaponServices`, `CCSWeaponBaseVData`, `CSkeletonInstance`,
`C_PlantedC4`, ...). The resolver matches the declaring class exactly and does not walk base classes, so
`C_CSPlayerPawnBase` is wrong for armour and eye angles even though it looks plausible.

Entities are identified by schema class name (`CEntityIdentity` → class info), which is what lets one pass find
`CCSPlayerController`, `C_C4` and `C_PlantedC4`; the designer name (`cs_player_controller`) is the fallback for
controllers only, because a patch that moves the class-info indirection must not empty the radar.

A field whose schema name does not resolve in the current build is **omitted** from the object rather than reported
as zero, so an older client shows fewer fields, not wrong ones: `[rada] field health: N/M fields resolved missing=…`
naming any that did not. `map` is empty when global vars could not be read, and the page must then draw no map rather
than a wrong one. The Bridge validates every document (unknown shape = rejection with a reason), and a feed older
than the stale window is `STALE`, never `LIVE`.

`agent` is the token the Bridge issued when it wrote the switch; Rada echoes it into every snapshot, which is how
the Bridge decides that this emitter was enrolled by an administrator rather than merely being some process on the
machine. Because the Bridge enrols one token per login, n1ssan-dll restarts the loaded module when the switch names
a different token: a stale emitter keeps a valid-looking feed that the Bridge would otherwise reject. Separation is deliberate in both directions: `radar-<pid>.status` never uses the `cs2-<pid>.status` name,
state documents live in their own directory, and the injector's "already injected" prefix scan excludes
`n1ssan-radar.dll` — so Rada can neither be mistaken for an n1ssan session nor make one look present.

Rada is off unless the switch file says otherwise. That gate is separate from feature flags on purpose:
`config/feature_flags.h` treats an absent key as ON, which is right for inventory and wrong for observation.

## 12. Change checklist

1. Bump the document/record version and keep the previous one readable.
2. Add a migration that preserves user data; never rewrite in place without backup.
3. Update the writer, every reader, this file, and the tests that assert the shape
   (`bridge/*.test.ts`, `supporting/n1ssan-status-tests` for status records).
4. If a component gains or renames a shipped artifact, update all three places that know
   about packaging: the staging block in `release\n1ssan-release.bat`, `artifactNames` in
   `tools/release.ps1`, and the required-file plus x64 checks in `tools/verify-package.ps1`.
   A component nobody builds is a component that silently stops working in a release.
5. Record the change in the operation roadmap.
