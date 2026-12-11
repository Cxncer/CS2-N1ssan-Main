// n1ssan-radar / src/radar_observation.cpp
//
// Rada's observation component: read-only game state for the tournament host,
// published as one small document per tick for the Bridge to ingest.
//
// Faithful to the CS2 Rada prototype that proved these reads in this game build.
// Every field is resolved through the schema by the class and field name the
// prototype uses, so the offsets follow Valve's layouts instead of a table that
// goes stale. What the prototype did:
//
//   position   pawn scene node's m_vecAbsOrigin
//   eye angle  C_CSPlayerPawn->m_angEyeAngles, the SECOND float (yaw, not pitch)
//   armour     C_CSPlayerPawn->m_ArmorValue
//   name       CCSPlayerController->m_sSanitizedPlayerName
//   colour     CCSPlayerController->m_iCompTeammateColor (-1 -> white)
//   money      CCSPlayerController_InGameMoneyServices->m_iAccount
//   helmet/defuser  CCSPlayer_ItemServices
//   weapons    pawn -> CPlayer_WeaponServices -> m_hMyWeapons, each weapon's
//              CCSWeaponBaseVData->m_szName and m_WeaponType
//   model      scene node -> CSkeletonInstance->m_modelState -> CModelState->m_ModelName
//   map        global vars' m_pszMapName
//   bomb       C_C4 (carried, owner handle) and C_PlantedC4 (blow/defuse countdown)
//
// Entity identification is the schema class name (CEntityIdentity -> class info),
// with the designer name as a fallback for player controllers only: one pass then
// covers controllers, the carried bomb and the planted bomb at once.
//
// Reuse (compiled from ..\CS2-n1ssan\src by n1ssan-radar.vcxproj, not copied):
//   memory/scanner.cpp      GetModule / GetClientModule / ScanPattern
//   memory/access.cpp       SafeRead* - every read is fault-isolated with SEH
//   config/auto_offsets.cpp AutoOffsets::Resolve(), the same dwEntityList / local
//                           controller / local pawn signatures the DLL uses, so a
//                           CS2 patch breaks one dataset and both components see it
//   config/offsets.h        the FB_* field constants (header-only, no link cost)
//   diagnostics/log.h       Log's signature; implemented locally in rada_logging.cpp
//
// Not used, deliberately: hooks/frame_stage and MinHook (no hooking), skin/,
// inventory/ and sdk/entities.cpp (its other half writes inventory). An
// administrator observation tool must not be able to change what a player wears,
// so it links no code that can.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "rada/rada_interface.h"
#include "memory/access.h"
#include "memory/scanner.h"
#include "config/auto_offsets.h"
#include "config/offsets.h"
#include "inventory/engine_schema_diagnostic.h"
#include "rada_logging.h"

// The reused schema resolver stores its resolved field offsets in this global.
// config/offsets.cpp owns that definition inside n1ssan-dll; linking that file here
// would pull the DLL's whole offset table - and with it skin/ and inventory/ code -
// into an observation component that must not be able to write anything. Plain
// storage is provided instead, and Rada reads back only what ResolveEngineSchemaField
// wrote for its own fields.
Offsets g_off{};

namespace
{
    // ASCII paths only (%LOCALAPPDATA% plus an installed file name), widened by
    // hand because this project compiles with UNICODE defined.
    std::wstring WidePath(const std::string& value)
    {
        std::wstring out;
        for (const char entry : value)
            out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(entry)));
        return out;
    }

    std::atomic<bool> g_running{ false };
    std::atomic<bool> g_workerDone{ true };
    std::thread g_worker;

    /**
     * Stops the worker and retires its handle.
     *
     * The stop request is honoured inside Tick()'s 100 ms cadence, so three
     * seconds covers a tick that is mid-scan; past that the handle is released
     * rather than held. Detaching is the last resort: a thread left running
     * against a module the loader is unmapping faults on its next instruction,
     * which is how a clean exit used to die in ucrtbase.
     */
    void RetireWorker()
    {
        g_running.store(false);

        if (!g_worker.joinable())
            return;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!g_workerDone.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

        if (g_workerDone.load())
            g_worker.join();
        else
            g_worker.detach();
    }

    /**
     * Releases the worker when the DLL detaches with it still joinable.
     *
     * A joinable std::thread destroyed by a static destructor calls
     * std::terminate, which aborts the whole game process - and the CRT's
     * teardown during DLL_PROCESS_DETACH is exactly such a destructor. CS2's
     * normal close never calls RadaShutdown (n1ssan-dll only shuts Rada down on
     * an explicit unload, because the loader lock is held during process exit),
     * so the worker was still joinable at every clean exit and the process died
     * with 0xC0000409 in ucrtbase, which Windows records as cs2.exe crashing in
     * ucrtbase.dll.
     *
     * Declared after g_worker so it is destroyed before it. During detach the
     * other threads are no longer running, and the process is ending anyway, so
     * dropping the handle is the correct release.
     */
    struct WorkerRelease
    {
        ~WorkerRelease()
        {
            // Detaching a worker that is still inside Tick() releases this
            // module's code out from under a running thread: the fault lands on
            // the next instruction it executes, and the game dies on the way
            // out. Ask it to stop, give it a bounded moment to leave, then go.
            RetireWorker();
        }
    } g_workerRelease;

    std::string g_agent;
    std::string g_stateFile;   // ...\n1ssan\radar\state-<pid>.json
    uint32_t g_sequence = 0;

    // One line the first time a tick finds nobody: an empty feed and a broken
    // scan look identical on the page, so the log has to say which this is.
    bool g_firstEmptyTick = true;

    /**
     * One field Rada reads, named the way the schema names it.
     *
     * A zero offset means "not resolved for this build": the field is omitted from
     * the document and named in the health report rather than guessed at - a wrong
     * constant reads another member and shows up as plausible nonsense.
     *
     * The class name must be the class that DECLARES the field: the resolver
     * matches it exactly and does not walk base classes. The prototype's working
     * keys are reproduced verbatim, which is why the pawn fields say C_CSPlayerPawn
     * and not C_CSPlayerPawnBase.
     */
    struct RadarField
    {
        const char* key;       // the name used in the health report
        const char* className; // declaring class, as the schema lists it
        const char* fieldName;
        uintptr_t offset;      // 0 = unresolved for this build: omitted, reported
    };

    RadarField g_fields[] = {
        // transforms and vitals
        { "origin",             "CGameSceneNode",      "m_vecAbsOrigin",       0 },
        { "eyeAngles",          "C_CSPlayerPawn",      "m_angEyeAngles",       0 },
        { "armor",              "C_CSPlayerPawn",      "m_ArmorValue",         0 },
        { "sceneNode",          "C_BaseEntity",        "m_pGameSceneNode",     0 },
        { "health",             "C_BaseEntity",        "m_iHealth",            0 },
        { "teamNum",            "C_BaseEntity",        "m_iTeamNum",           0 },
        { "ownerHandle",        "C_BaseEntity",        "m_hOwnerEntity",       0 },
        { "subclassId",         "C_BaseEntity",        "m_nSubclassID",        0 },
        // controller identity
        { "pawnHandle",         "CBasePlayerController", "m_hPawn",            0 },
        { "steamId",            "CBasePlayerController", "m_steamID",          0 },
        { "playerName",         "CCSPlayerController", "m_sSanitizedPlayerName", 0 },
        { "teammateColor",      "CCSPlayerController", "m_iCompTeammateColor", 0 },
        { "moneyServices",      "CCSPlayerController", "m_pInGameMoneyServices", 0 },
        { "account",            "CCSPlayerController_InGameMoneyServices", "m_iAccount", 0 },
        // scoreboard totals: controller -> action tracking -> inline match stats.
        // m_iKills/m_iDeaths/m_iAssists are declared by CSPerRoundStats_t (the base
        // of CSMatchStats_t), and the resolver matches the declaring class only.
        { "actionTracking",     "CCSPlayerController", "m_pActionTrackingServices", 0 },
        { "matchStats",         "CCSPlayerController_ActionTrackingServices", "m_matchStats", 0 },
        { "kills",              "CSPerRoundStats_t",  "m_iKills",              0 },
        { "deaths",             "CSPerRoundStats_t",  "m_iDeaths",             0 },
        { "assists",            "CSPerRoundStats_t",  "m_iAssists",            0 },
        // equipment
        { "weaponServices",     "C_BasePlayerPawn",    "m_pWeaponServices",    0 },
        { "itemServices",       "C_BasePlayerPawn",    "m_pItemServices",      0 },
        { "helmet",             "CCSPlayer_ItemServices", "m_bHasHelmet",      0 },
        { "defuser",            "CCSPlayer_ItemServices", "m_bHasDefuser",     0 },
        { "myWeapons",          "CPlayer_WeaponServices", "m_hMyWeapons",      0 },
        { "activeWeapon",       "CPlayer_WeaponServices", "m_hActiveWeapon",   0 },
        { "weaponType",         "CCSWeaponBaseVData",  "m_WeaponType",         0 },
        { "weaponName",         "CCSWeaponBaseVData",  "m_szName",             0 },
        // model, for the scoreboard portrait
        { "modelState",         "CSkeletonInstance",   "m_modelState",         0 },
        { "modelName",          "CModelState",         "m_ModelName",          0 },
        // the bomb
        { "bombTicking",        "C_PlantedC4",         "m_bBombTicking",       0 },
        { "bombBlow",           "C_PlantedC4",         "m_flC4Blow",           0 },
        { "bombDefused",        "C_PlantedC4",         "m_bBombDefused",       0 },
        { "bombBeingDefused",   "C_PlantedC4",         "m_bBeingDefused",      0 },
        { "bombDefuseCountdown","C_PlantedC4",         "m_flDefuseCountDown",  0 },
    };

    /** Offset of a resolved field, or 0 when this build could not name it. */
    uintptr_t Field(const char* key)
    {
        for (const RadarField& field : g_fields)
            if (std::strcmp(field.key, key) == 0)
                return field.offset;

        return 0;
    }

    void ResolveFields()
    {
        int resolved = 0;
        std::string missing;

        for (RadarField& field : g_fields)
        {
            uintptr_t offset = 0;

            if (ResolveEngineSchemaField(field.className, field.fieldName, offset))
            {
                field.offset = offset;
                ++resolved;
                continue;
            }

            if (!missing.empty())
                missing += ',';

            missing += field.key;
        }

        RadaLog::NoteFieldHealth(static_cast<int>(std::size(g_fields)), resolved, missing.c_str());

        // The card prints a dash per scoreboard field, and a card full of dashes
        // must not be read as a scoreboard of zeros: name the missing half once,
        // here, where the schema resolver already knows which names this build
        // does not have.
        const char* const statsKeys[] = {
            "actionTracking", "matchStats", "kills", "deaths", "assists"
        };

        std::string statsMissing;

        for (const char* key : statsKeys)
        {
            if (Field(key))
                continue;

            if (!statsMissing.empty())
                statsMissing += ',';

            statsMissing += key;
        }

        if (!statsMissing.empty())
        {
            Log("[rada] scoreboard stats unavailable: unresolved fields [%s] - "
                "the player cards will show dashes for kills/deaths/assists\n",
                statsMissing.c_str());
        }
    }

    // ---------------------------------------------------------------- readers

    /**
     * A NUL-terminated C string at `address`.
     *
     * Every string field here is a pointer to plain characters, not to an MSVC
     * std::string object: the prototype reads each one as a bounded byte copy cut
     * at the first zero (utils/memory.hpp, read_t<std::string>). Reading them as an
     * std::string instead - inline buffer, size at +0x10 - picks up neighbouring
     * bytes as a length and returns nothing, which is how the name, map, model and
     * weapon fields all came back empty at once.
     */
    /**
     * A value that can plausibly be dereferenced in this process.
     *
     * The old guard was "at least 0x10000", which accepts sentinels: a field that
     * holds (uint32)-1 reads as 0xFFFFFFFF and every reader then probed it. Those
     * probes are SEH-guarded and harmless, but they were logged as crashes and
     * mis-attributed, so the cheap range test is worth stating once. Anything in
     * the canonical 64-bit user range (up to 0x7FFF'FFFF'FFFF) can still be stale
     * and is caught by the guard; this only rejects what can never be a pointer.
     */
    bool PlausiblePointer(uintptr_t value)
    {
        return value >= 0x10000 && value <= 0x00007FFFFFFFFFFFULL;
    }

    bool ReadCString(uintptr_t address, char* out, size_t capacity)
    {
        if (!address || !out || capacity < 2)
            return false;

        out[0] = 0;

        for (size_t i = 0; i + 1 < capacity; ++i)
        {
            uint8_t character = 0;
            if (!SafeReadU8(address + i, character) || character == 0)
                break;

            out[i] = static_cast<char>(character);
            out[i + 1] = 0;
        }

        return out[0] != 0;
    }

    /**
     * The entity's schema class name, read the way the prototype reads it
     * (CEntityIdentity -> class info -> name). This is what tells a player
     * controller from the two bomb entities in one pass.
     */
    bool ReadSchemaClassName(uintptr_t identity, char* out, size_t capacity)
    {
        out[0] = 0;

        if (!identity)
            return false;

        uintptr_t classInfo = 0;
        if (!SafeReadQword(identity + 0x08, classInfo) || !PlausiblePointer(classInfo))
            return false;

        uintptr_t nameHolder = 0;
        if (!SafeReadQword(classInfo + 0x58, nameHolder) || !PlausiblePointer(nameHolder))
            return false;

        uintptr_t nameObject = 0;
        if (!SafeReadQword(nameHolder + 0x08, nameObject) || !PlausiblePointer(nameObject))
            return false;

        return ReadCString(nameObject, out, capacity) && out[0] != 0;
    }

    /** The designer name in place, bounded. Fallback when the schema chain fails. */
    void ReadDesignerName(uintptr_t identity, char* out, size_t capacity)
    {
        out[0] = 0;

        uintptr_t nameAddress = 0;
        if (!SafeReadQword(identity + 0x20, nameAddress) || !PlausiblePointer(nameAddress))
            return;

        for (size_t i = 0; i + 1 < capacity; ++i)
        {
            uint8_t character = 0;
            if (!SafeReadU8(nameAddress + i, character) || character == 0)
                break;

            out[i] = static_cast<char>(character);
            out[i + 1] = 0;
        }
    }

    /** Fixed-point, locale-independent: the Bridge parses these as JSON numbers. */
    std::string Number(float value)
    {
        char buffer[32]{};
        if (!std::isfinite(value))
            value = 0.f;

        std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(value));
        return buffer;
    }

    void EscapeAppend(std::string& out, const char* value)
    {
        for (const unsigned char entry : std::string(value ? value : ""))
        {
            switch (entry)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            default:
                out += (entry >= 0x20 && entry < 0x7f)
                    ? std::string(1, static_cast<char>(entry))
                    : "?";
                break;
            }
        }
    }

    std::string Quoted(const char* value)
    {
        std::string out = "\"";
        EscapeAppend(out, value);
        out += "\"";
        return out;
    }

    /** Entity system value from its global slot (the slot holds the pointer). */
    uintptr_t EntitySystem()
    {
        if (!AutoOffsets::g_entityList)
            return 0;

        uintptr_t entitySystem = 0;
        if (!SafeReadQword(AutoOffsets::g_entityList, entitySystem))
            return 0;

        return PlausiblePointer(entitySystem) ? entitySystem : 0;
    }

    /** Resolves an entity handle through the entity list, as the DLL does. */
    uintptr_t EntityByHandle(uintptr_t entitySystem, uint32_t handle)
    {
        const uint32_t index = handle & 0x7FFF;
        if (!entitySystem || index == 0 || index == 0x7FFF)
            return 0;

        uintptr_t chunk = 0;
        if (!SafeReadQword(entitySystem + static_cast<size_t>(index >> 9) * 8 + 0x10, chunk) || !chunk)
            return 0;

        uintptr_t entity = 0;
        if (!SafeReadQword(chunk + static_cast<size_t>(index & 0x1FF) * 0x70, entity) || !PlausiblePointer(entity))
            return 0;

        return entity;
    }

    /** The local player's controller, for `localTeam`. 0 in the menu. */
    uintptr_t LocalController()
    {
        if (!AutoOffsets::g_localPlayerController)
            return 0;

        uintptr_t controller = 0;
        if (!SafeReadQword(AutoOffsets::g_localPlayerController, controller))
            return 0;

        return PlausiblePointer(controller) ? controller : 0;
    }

    /**
     * The slot that publishes CGlobalVars.
     *
     * The store instruction that fills it never moves inside a process; only the
     * pointer it holds is replaced when a level loads. Resolving the slot once and
     * reading it each tick therefore follows a new CGlobalVars for one guarded
     * read, instead of re-walking the whole client image at exactly the moment a
     * map was loading.
     */
    uintptr_t g_globalVarsSlot = 0;

    uintptr_t ResolveGlobalVarsSlot()
    {
        if (g_globalVarsSlot)
            return g_globalVarsSlot;

        const ModuleInfo client = GetClientModule();
        if (!client.valid())
            return 0;

        // mov [rip+disp32], rdx : the same `48 89 15 ... 48 89 42` store the
        // community offset dumpers publish as dwGlobalVars.
        const uintptr_t hit = ScanPattern(client, "48 89 15 ? ? ? ? 48 89 42");
        if (!hit)
            return 0;

        // The displacement starts at the third byte.
        int32_t displacement = 0;
        std::memcpy(&displacement, reinterpret_cast<const void*>(hit + 3), sizeof(displacement));

        g_globalVarsSlot = hit + 3 + 4 + static_cast<intptr_t>(displacement);

        Log("[rada] global vars slot at client+0x%zX\n",
            static_cast<size_t>(g_globalVarsSlot - client.base));

        return g_globalVarsSlot;
    }

    /** CGlobalVars for the current level, 0 until the engine publishes one. */
    uintptr_t GlobalVars()
    {
        if (!g_globalVarsSlot)
            return 0;

        uintptr_t object = 0;
        if (!SafeReadQword(g_globalVarsSlot, object) || !PlausiblePointer(object))
            return 0;

        return object;
    }

    /** Prototype offset inside CGlobalVars: m_curtime 0x30. */
    constexpr uintptr_t GLOBAL_CURTIME = 0x30;

    /**
     * Nothing but a map name passes: the basename after any workshop path starts
     * with de_/cs_/ar_/dz_ and contains only lowercase letters, digits and
     * underscores. This is what keeps an unrelated pointer from being published -
     * on this client build the prototype's m_pszMapName offset (0x188) points at
     * static source text ("C:\buildworker\...\c_te_effect"), which reached the page
     * because the rejected value was left in the caller's buffer.
     */
    bool LooksLikeMapName(const char* value)
    {
        if (!value || !*value)
            return false;

        const char* base = value;
        for (const char* cursor = value; *cursor; ++cursor)
            if (*cursor == '/' || *cursor == '\\')
                base = cursor + 1;

        const bool prefix =
            std::strncmp(base, "de_", 3) == 0 || std::strncmp(base, "cs_", 3) == 0 ||
            std::strncmp(base, "ar_", 3) == 0 || std::strncmp(base, "dz_", 3) == 0;

        if (!prefix || !*base)
            return false;

        for (const char* cursor = base; *cursor; ++cursor)
            if (!std::islower(static_cast<unsigned char>(*cursor)) &&
                !std::isdigit(static_cast<unsigned char>(*cursor)) &&
                *cursor != '_')
                return false;

        return true;
    }

    // Where m_pszMapName sits in this client build, found once and then reused.
    uintptr_t g_mapNameOffset = 0;

    // Ticks to skip the wide rescan after a miss: the scan walks hundreds of
    // guarded reads of a half-loaded object, and a level change can repeat the
    // miss for seconds. Two seconds of skipped ticks is enough for the string
    // to land, and it keeps the scan off the hot path during a match.
    int g_mapScanCooldown = 0;
    constexpr int kMapScanCooldownTicks = 20;

    float CurrentTime(uintptr_t globalVars)
    {
        float value = 0.f;
        if (!globalVars || !SafeReadFloat(globalVars + GLOBAL_CURTIME, value))
            return 0.f;

        // A patch that moved the field would give nonsense; a match never runs
        // longer than a few hours, so anything outside that is treated as unknown
        // and the bomb countdown is omitted rather than published wrong.
        return (std::isfinite(value) && value > 0.f && value < 200000.f) ? value : 0.f;
    }

    /**
     * Copies the map name out of CGlobalVars, or leaves `out` empty.
     *
     * The prototype's constant for this field is from an older client build, so the
     * slot is located instead: the object's pointer members are walked once for a
     * value that reads as a map name, and that offset is reused for the session. A
     * match is strong evidence - a pointer to a string shaped like `de_dust2` inside
     * the global-vars object is the map name - and a miss simply means no map is
     * published rather than a wrong one.
     */
    bool MapName(uintptr_t globalVars, char* out, size_t capacity)
    {
        out[0] = 0;

        if (!globalVars || capacity < 2)
            return false;

        char value[64]{};

        if (g_mapNameOffset)
        {
            uintptr_t nameObject = 0;
            if (SafeReadQword(globalVars + g_mapNameOffset, nameObject) &&
                PlausiblePointer(nameObject) &&
                ReadCString(nameObject, value, sizeof(value)) &&
                LooksLikeMapName(value))
            {
                std::snprintf(out, capacity, "%s", value);
                return true;
            }

            // The cached offset is only a shortcut: the level can reallocate the
            // string the field points at, and a game update moves the field. A miss
            // drops it so the scan below takes over again - but not this tick:
            // the wide scan runs on a cooldown instead of ten times a second.
            g_mapNameOffset = 0;
            g_mapScanCooldown = kMapScanCooldownTicks;
        }

        if (g_mapScanCooldown > 0)
        {
            --g_mapScanCooldown;
            return false;
        }

        for (uintptr_t offset = 0x40; offset < 0x800; offset += sizeof(uintptr_t))
        {
            uintptr_t nameObject = 0;
            if (!SafeReadQword(globalVars + offset, nameObject) || !PlausiblePointer(nameObject))
                continue;

            if (!ReadCString(nameObject, value, sizeof(value)) || !LooksLikeMapName(value))
                continue;

            g_mapNameOffset = offset;
            g_mapScanCooldown = 0;
            Log("[rada] map name field located at global vars +0x%zX\n",
                static_cast<size_t>(offset));

            std::snprintf(out, capacity, "%s", value);
            return true;
        }

        // A miss is as likely to repeat as the first: hold the wide scan off
        // for the cooldown instead of walking the object ten times a second.
        g_mapScanCooldown = kMapScanCooldownTicks;
        return false;
    }

    /** Pawn's scene node, resolved through the schema rather than a constant. */
    uintptr_t SceneNodeOf(uintptr_t pawn, uintptr_t sceneNodeOffset)
    {
        if (!pawn || !sceneNodeOffset)
            return 0;

        uintptr_t sceneNode = 0;
        if (!SafeReadQword(pawn + sceneNodeOffset, sceneNode))
            return 0;

        return PlausiblePointer(sceneNode) ? sceneNode : 0;
    }

    /** World x/y at the scene node, when both reads succeed. */
    bool PositionOf(uintptr_t sceneNode, float& x, float& y)
    {
        const uintptr_t origin = Field("origin");
        if (!sceneNode || !origin)
            return false;

        return SafeReadFloat(sceneNode + origin, x) &&
               SafeReadFloat(sceneNode + origin + sizeof(float), y);
    }

    /**
     * The pawn's model base name, for the scoreboard portrait: the prototype
     * strips the directory and the extension off CModelState::m_ModelName.
     */
    void ModelNameOf(uintptr_t sceneNode, char* out, size_t capacity)
    {
        out[0] = 0;

        const uintptr_t modelState = Field("modelState");
        const uintptr_t modelName = Field("modelName");
        if (!sceneNode || !modelState || !modelName)
            return;

        uintptr_t nameObject = 0;
        if (!SafeReadQword(sceneNode + modelState + modelName, nameObject) || !PlausiblePointer(nameObject))
            return;

        char path[192]{};
        if (!ReadCString(nameObject, path, sizeof(path)))
            return;

        const char* slash = std::strrchr(path, '/');
        const char* base = slash ? slash + 1 : path;

        std::snprintf(out, capacity, "%s", base);

        if (char* dot = std::strrchr(out, '.'))
            *dot = 0;
    }

    // ------------------------------------------------------------- weapons

    /**
     * Weapon classes, matching the prototype's e_weapon_type enum order. Only the
     * groups the radar distinguishes are named; the rest fall through.
     */
    enum class WeaponGroup
    {
        other,
        knife,
        pistol,
        smg,
        rifle,
        shotgun,
        sniper,
        machinegun,
        c4,
        taser,
        grenade,
        melee,
    };

    WeaponGroup GroupOfType(int32_t type)
    {
        switch (type)
        {
        case 0: return WeaponGroup::knife;
        case 1: return WeaponGroup::pistol;
        case 2: return WeaponGroup::smg;
        case 3: return WeaponGroup::rifle;
        case 4: return WeaponGroup::shotgun;
        case 5: return WeaponGroup::sniper;
        case 6: return WeaponGroup::machinegun;
        case 7: return WeaponGroup::c4;
        case 8: return WeaponGroup::taser;
        case 9: return WeaponGroup::grenade;
        case 13: return WeaponGroup::grenade;   // breach charge renders as one
        case 16: return WeaponGroup::melee;
        default: return WeaponGroup::other;
        }
    }

    struct Loadout
    {
        std::string primary;
        std::string secondary;
        std::string active;
        std::vector<std::string> melee;
        std::vector<std::string> utilities;
        bool hasC4 = false;
    };

    /** One weapon entity: its vdata name (without "weapon_") and class. */
    bool ReadWeapon(uintptr_t entitySystem, uint32_t handle, std::string& name, WeaponGroup& group)
    {
        const uintptr_t subclassId = Field("subclassId");
        const uintptr_t weaponType = Field("weaponType");
        const uintptr_t weaponName = Field("weaponName");
        if (!subclassId || !weaponType || !weaponName)
            return false;

        const uintptr_t weapon = EntityByHandle(entitySystem, handle);
        if (!weapon)
            return false;

        // The prototype reaches the vdata through m_nSubclassID + 0x08; the offset
        // itself comes from the schema, because this build moved it.
        uintptr_t vdata = 0;
        if (!SafeReadQword(weapon + subclassId + 0x08, vdata) || !PlausiblePointer(vdata))
            return false;

        int32_t type = 0;
        if (!SafeReadI32(vdata + weaponType, type))
            return false;

        uintptr_t nameObject = 0;
        if (!SafeReadQword(vdata + weaponName, nameObject) || !PlausiblePointer(nameObject))
            return false;

        char raw[64]{};
        if (!ReadCString(nameObject, raw, sizeof(raw)))
            return false;

        const char* trimmed = std::strncmp(raw, "weapon_", 7) == 0 ? raw + 7 : raw;
        if (!*trimmed)
            return false;

        name = trimmed;
        group = GroupOfType(type);
        return true;
    }

    /** Everything the pawn is carrying, plus the bomb flag. */
    Loadout ReadLoadout(uintptr_t entitySystem, uintptr_t pawn)
    {
        Loadout loadout;

        const uintptr_t weaponServicesOffset = Field("weaponServices");
        const uintptr_t myWeaponsOffset = Field("myWeapons");
        const uintptr_t activeWeaponOffset = Field("activeWeapon");

        uintptr_t services = 0;
        if (!weaponServicesOffset ||
            !SafeReadQword(pawn + weaponServicesOffset, services) ||
            !PlausiblePointer(services))
        {
            return loadout;
        }

        uint32_t activeHandle = 0;
        if (activeWeaponOffset)
            SafeReadU32(services + activeWeaponOffset, activeHandle);

        const uint32_t activeIndex = activeHandle & 0x7FFF;

        uint32_t count = 0;
        uintptr_t elements = 0;

        if (myWeaponsOffset &&
            SafeReadU32(services + myWeaponsOffset, count) &&
            SafeReadQword(services + myWeaponsOffset + 0x08, elements) &&
            PlausiblePointer(elements))
        {
            // A corrupted vector must not turn into a 4-billion-entry loop.
            count = std::min<uint32_t>(count, 64);

            for (uint32_t index = 0; index < count; ++index)
            {
                uint32_t handle = 0;
                if (!SafeReadU32(elements + static_cast<size_t>(index) * sizeof(uint32_t), handle))
                    continue;

                if (handle == 0 || handle == 0xFFFFFFFF)
                    continue;

                std::string name;
                WeaponGroup group = WeaponGroup::other;
                if (!ReadWeapon(entitySystem, handle, name, group))
                    continue;

                if ((handle & 0x7FFF) == activeIndex)
                    loadout.active = name;

                switch (group)
                {
                case WeaponGroup::rifle:
                case WeaponGroup::smg:
                case WeaponGroup::shotgun:
                case WeaponGroup::sniper:
                case WeaponGroup::machinegun:
                    loadout.primary = name;
                    break;

                case WeaponGroup::pistol:
                    loadout.secondary = name;
                    break;

                case WeaponGroup::knife:
                case WeaponGroup::taser:
                case WeaponGroup::melee:
                    if (std::find(loadout.melee.begin(), loadout.melee.end(), name) == loadout.melee.end())
                        loadout.melee.push_back(name);
                    break;

                case WeaponGroup::grenade:
                    if (std::find(loadout.utilities.begin(), loadout.utilities.end(), name) == loadout.utilities.end())
                        loadout.utilities.push_back(name);
                    break;

                case WeaponGroup::c4:
                    loadout.hasC4 = true;
                    break;

                default:
                    break;
                }
            }
        }

        return loadout;
    }

    // ------------------------------------------------------------- document

    struct BombObservation
    {
        bool carried = false;
        bool planted = false;
        uint32_t carriedOwnerIndex = 0;
        float x = 0.f;
        float y = 0.f;
        bool hasPosition = false;
        bool ticking = false;
        bool defused = false;
        bool beingDefused = false;
        float blowAt = 0.f;
        float defuseAt = 0.f;
    };

    void AppendWeaponList(std::string& out, const std::vector<std::string>& values)
    {
        out += "[";
        for (size_t index = 0; index < values.size(); ++index)
        {
            if (index) out += ",";
            out += Quoted(values[index].c_str());
        }
        out += "]";
    }

    /** The scoreboard line the card shows. Absent when its fields did not resolve. */
    struct PlayerStats
    {
        bool known = false;
        int32_t kills = 0;
        int32_t deaths = 0;
        int32_t assists = 0;
    };

    std::string PlayerDocument(
        uint32_t index,
        uint64_t steamId,
        const char* teamName,
        int32_t health,
        int32_t armor,
        int32_t colorIndex,
        int32_t money,
        bool hasHelmet,
        bool hasDefuser,
        const char* name,
        const char* model,
        bool hasPosition,
        float x,
        float y,
        bool hasYaw,
        float yaw,
        const PlayerStats& stats,
        const Loadout& loadout,
        bool carryingBomb)
    {
        std::string out = "{";

        out += "\"entityIndex\":" + std::to_string(index);
        out += ",\"steamId\":\"" + std::to_string(steamId) + "\"";
        out += ",\"team\":" + Quoted(teamName);
        out += ",\"health\":" + std::to_string(health);

        if (*name) out += ",\"name\":" + Quoted(name);
        if (*model) out += ",\"model\":" + Quoted(model);

        out += ",\"colorIndex\":" + std::to_string(colorIndex);
        out += ",\"armor\":" + std::to_string(armor > 0 ? armor : 0);
        out += ",\"money\":" + std::to_string(money > 0 ? money : 0);
        out += ",\"hasHelmet\":";
        out += hasHelmet ? "true" : "false";
        out += ",\"hasDefuser\":";
        out += hasDefuser ? "true" : "false";

        if (stats.known)
        {
            out += ",\"stats\":{\"kills\":" + std::to_string(stats.kills);
            out += ",\"deaths\":" + std::to_string(stats.deaths);
            out += ",\"assists\":" + std::to_string(stats.assists) + "}";
        }

        if (hasPosition)
            out += ",\"position\":{\"x\":" + Number(x) + ",\"y\":" + Number(y) + "}";

        if (hasYaw)
            out += ",\"eyeYaw\":" + Number(yaw);

        out += ",\"weapons\":{";
        out += "\"primary\":" + Quoted(loadout.primary.c_str());
        out += ",\"secondary\":" + Quoted(loadout.secondary.c_str());
        out += ",\"active\":" + Quoted(loadout.active.c_str());
        out += ",\"melee\":";
        AppendWeaponList(out, loadout.melee);
        out += ",\"utilities\":";
        AppendWeaponList(out, loadout.utilities);
        out += "}";

        if (carryingBomb)
            out += ",\"carryingBomb\":true";

        out += "}";
        return out;
    }

    /** One observation tick: walk entity storage and emit the document. */
    void Tick()
    {
        const uintptr_t entitySystem = EntitySystem();
        if (!entitySystem)
            return;

        // CGlobalVars is replaced when a map loads. Only the slot lookup needs the
        // full-image scan, and it is retried slowly because that scan is the one
        // expensive read here. Sixty attempts is five minutes: enough to cover an
        // injection made in the menu before the first level, after which the
        // signature is wrong for this build and scanning again cannot help.
        constexpr int kGlobalVarsScanLimit = 60;

        static int scanTicks = 0;
        static int scanAttempts = 0;

        if (!g_globalVarsSlot && --scanTicks <= 0 && scanAttempts < kGlobalVarsScanLimit)
        {
            scanTicks = 50;
            ++scanAttempts;
            ResolveGlobalVarsSlot();
        }

        const uintptr_t globalVars = GlobalVars();

        // A level change empties CGlobalVars for a moment; republishing the last
        // name keeps the map art and its markers on screen instead of flashing to
        // "map unknown" every time a round ends.
        static char lastMap[64]{};

        char map[64]{};
        if (MapName(globalVars, map, sizeof(map)) && map[0])
            std::snprintf(lastMap, sizeof(lastMap), "%s", map);
        else
            std::snprintf(map, sizeof(map), "%s", lastMap);

        static bool mapLogged = false;
        if (!mapLogged && map[0])
        {
            mapLogged = true;
            Log("[rada] map name resolved: '%s'\n", map);
        }

        const float now = CurrentTime(globalVars);

        const uintptr_t sceneNodeOffset = Field("sceneNode");
        const uintptr_t healthOffset = Field("health");
        const uintptr_t teamOffset = Field("teamNum");
        const uintptr_t pawnHandleOffset = Field("pawnHandle");
        const uintptr_t steamIdOffset = Field("steamId");
        const uintptr_t nameOffset = Field("playerName");
        const uintptr_t colorOffset = Field("teammateColor");
        const uintptr_t moneyServicesOffset = Field("moneyServices");
        const uintptr_t accountOffset = Field("account");
        const uintptr_t itemServicesOffset = Field("itemServices");
        const uintptr_t helmetOffset = Field("helmet");
        const uintptr_t defuserOffset = Field("defuser");
        const uintptr_t eyeAnglesOffset = Field("eyeAngles");
        const uintptr_t armorOffset = Field("armor");
        const uintptr_t ownerHandleOffset = Field("ownerHandle");
        const uintptr_t actionTrackingOffset = Field("actionTracking");
        const uintptr_t matchStatsOffset = Field("matchStats");
        const uintptr_t killsOffset = Field("kills");
        const uintptr_t deathsOffset = Field("deaths");
        const uintptr_t assistsOffset = Field("assists");

        BombObservation bomb;

        std::string players;
        int playerCount = 0;
        int positionedCount = 0;
        int teamT = 0;
        int teamCT = 0;

        // A match has at most 20 players. During a map load the entity storage can
        // read as thousands of half-released slots; publishing them all would build
        // multi-megabyte documents ten times a second for no benefit, so the sweep
        // is bounded like the weapon list is.
        constexpr int kMaxPlayers = 64;

        for (uint32_t index = 1; index <= 0x3FFF && playerCount < kMaxPlayers; ++index)
        {
            uintptr_t chunk = 0;
            if (!SafeReadQword(entitySystem + static_cast<size_t>(index >> 9) * 8 + 0x10, chunk) || !chunk)
                continue;

            uintptr_t entity = 0;
            if (!SafeReadQword(chunk + static_cast<size_t>(index & 0x1FF) * 0x70, entity) || !PlausiblePointer(entity))
                continue;

            // Same identity discipline as ForEachEntity in the DLL: a slot is only
            // taken when its own handle names it, so a released entity cannot be
            // read as a live one.
            uintptr_t identity = 0;
            if (!SafeReadQword(entity + 0x10, identity) || !PlausiblePointer(identity))
                continue;

            uint32_t handle = 0;
            if (!SafeReadU32(identity + 0x10, handle) || (handle & 0x7FFF) != index)
                continue;

            char className[64]{};
            if (!ReadSchemaClassName(identity, className, sizeof(className)))
            {
                // The schema chain is one indirection deep in client.dll; when a
                // patch moves it, the designer name still identifies controllers.
                char designer[64]{};
                ReadDesignerName(identity, designer, sizeof(designer));

                if (std::strcmp(designer, "cs_player_controller") == 0)
                    std::snprintf(className, sizeof(className), "CCSPlayerController");
            }

            if (std::strcmp(className, "C_PlantedC4") == 0)
            {
                bool ticking = false;
                bool defused = false;
                bool beingDefused = false;
                float blowAt = 0.f;
                float defuseAt = 0.f;

                const uintptr_t tickingOffset = Field("bombTicking");
                const uintptr_t blowOffset = Field("bombBlow");
                const uintptr_t defusedOffset = Field("bombDefused");
                const uintptr_t beingDefusedOffset = Field("bombBeingDefused");
                const uintptr_t defuseCountdownOffset = Field("bombDefuseCountdown");

                uint8_t flag = 0;
                if (tickingOffset && SafeReadU8(entity + tickingOffset, flag)) ticking = flag != 0;
                flag = 0;
                if (defusedOffset && SafeReadU8(entity + defusedOffset, flag)) defused = flag != 0;
                flag = 0;
                if (beingDefusedOffset && SafeReadU8(entity + beingDefusedOffset, flag)) beingDefused = flag != 0;
                if (blowOffset) SafeReadFloat(entity + blowOffset, blowAt);
                if (defuseCountdownOffset) SafeReadFloat(entity + defuseCountdownOffset, defuseAt);

                if (ticking)
                {
                    bomb.planted = true;
                    bomb.ticking = ticking;
                    bomb.defused = defused;
                    bomb.beingDefused = beingDefused;
                    bomb.blowAt = blowAt;
                    bomb.defuseAt = defuseAt;

                    float x = 0.f;
                    float y = 0.f;
                    if (PositionOf(SceneNodeOf(entity, sceneNodeOffset), x, y))
                    {
                        bomb.x = x;
                        bomb.y = y;
                        bomb.hasPosition = true;
                    }
                }

                continue;
            }

            if (std::strcmp(className, "C_C4") == 0)
            {
                if (ownerHandleOffset)
                {
                    uint32_t owner = 0;
                    if (SafeReadU32(entity + ownerHandleOffset, owner))
                        bomb.carriedOwnerIndex = owner & 0x7FFF;
                }

                // The entity's presence is the carry; the position is a bonus.
                // Gating the flag on the position read left a bomb carried
                // through a spawn or a scene-node gap unpublished entirely.
                bomb.carried = true;

                float x = 0.f;
                float y = 0.f;
                if (PositionOf(SceneNodeOf(entity, sceneNodeOffset), x, y))
                {
                    bomb.x = x;
                    bomb.y = y;
                    bomb.hasPosition = true;
                }

                continue;
            }

            if (std::strcmp(className, "CCSPlayerController") != 0)
                continue;

            uint32_t pawnHandle = 0;
            if (!pawnHandleOffset || !SafeReadU32(entity + pawnHandleOffset, pawnHandle) || !(pawnHandle & 0x7FFF))
                continue;

            const uintptr_t pawn = EntityByHandle(entitySystem, pawnHandle);
            if (!pawn)
                continue;

            uint64_t steamId = 0;
            if (steamIdOffset)
                SafeReadQword(entity + steamIdOffset, steamId);

            int32_t team = 0;
            if (teamOffset)
                SafeReadI32(pawn + teamOffset, team);

            if (team < 0 || team > 4)
                continue;

            // The Bridge names sides as strings; the engine's number is translated
            // once, here, so a document can never read as "everyone is on neither
            // side".
            const char* teamName =
                team == 2 ? "T"
                : team == 3 ? "CT"
                : team == 1 ? "spectator"
                : "none";

            int32_t health = 0;
            if (healthOffset)
                SafeReadI32(pawn + healthOffset, health);

            if (team == 2) ++teamT;
            else if (team == 3) ++teamCT;

            int32_t armor = 0;
            if (armorOffset)
                SafeReadI32(pawn + armorOffset, armor);

            const uintptr_t sceneNode = SceneNodeOf(pawn, sceneNodeOffset);
            float x = 0.f;
            float y = 0.f;
            const bool hasPosition = PositionOf(sceneNode, x, y);

            // Counted only when the read yields a real world position: a field that
            // resolved to the wrong member reads as (0,0) and every marker would then
            // stack in one spot, which is not a position worth publishing silently.
            if (hasPosition && (x != 0.f || y != 0.f)) ++positionedCount;

            // m_angEyeAngles is a QAngle {x = pitch, y = yaw, z = roll}: the yaw is
            // the SECOND float, which is what the prototype reads and what the
            // radar rotates the dot by.
            float yaw = 0.f;
            const bool hasYaw =
                eyeAnglesOffset &&
                SafeReadFloat(pawn + eyeAnglesOffset + sizeof(float), yaw);

            char name[64]{};
            if (nameOffset && *className)
            {
                uintptr_t nameObject = 0;
                if (SafeReadQword(entity + nameOffset, nameObject) && PlausiblePointer(nameObject))
                    ReadCString(nameObject, name, sizeof(name));
            }

            int32_t colorIndex = 5;
            if (colorOffset)
            {
                int32_t color = -1;
                if (SafeReadI32(entity + colorOffset, color))
                    colorIndex = (color >= 0 && color <= 5) ? color : 5;
            }

            int32_t money = 0;
            if (moneyServicesOffset && accountOffset)
            {
                uintptr_t moneyServices = 0;
                if (SafeReadQword(entity + moneyServicesOffset, moneyServices) && PlausiblePointer(moneyServices))
                    SafeReadI32(moneyServices + accountOffset, money);
            }

            bool hasHelmet = false;
            bool hasDefuser = false;
            if (itemServicesOffset)
            {
                uintptr_t itemServices = 0;
                if (SafeReadQword(pawn + itemServicesOffset, itemServices) && PlausiblePointer(itemServices))
                {
                    uint8_t value = 0;
                    if (helmetOffset && SafeReadU8(itemServices + helmetOffset, value))
                        hasHelmet = value != 0;
                    value = 0;
                    if (defuserOffset && SafeReadU8(itemServices + defuserOffset, value))
                        hasDefuser = value != 0;
                }
            }

            char model[64]{};
            ModelNameOf(sceneNode, model, sizeof(model));

            // Kills, deaths and assists for the card. m_matchStats is an inline
            // struct (+0xA8 on this build), so its fields are read at
            // matchStats + offset, not through another pointer.
            PlayerStats stats;
            if (actionTrackingOffset && matchStatsOffset &&
                killsOffset && deathsOffset && assistsOffset)
            {
                uintptr_t tracking = 0;

                if (!SafeReadQword(entity + actionTrackingOffset, tracking) || !PlausiblePointer(tracking))
                {
                    // The offsets resolved but the controller has no tracking
                    // object (or it moved). Once per session: a per-tick line would
                    // bury everything else, and the reason does not change.
                    static bool notedTrackingMiss = false;

                    if (!notedTrackingMiss)
                    {
                        notedTrackingMiss = true;
                        Log("[rada] scoreboard stats unavailable: controller %u "
                            "action tracking pointer unreadable (field +0x%zX, value %p) - "
                            "cards show dashes\n",
                            index,
                            static_cast<size_t>(actionTrackingOffset),
                            reinterpret_cast<void*>(tracking));
                    }
                }
                else
                {
                    const uintptr_t matchStats = tracking + matchStatsOffset;

                    stats.known =
                        SafeReadI32(matchStats + killsOffset, stats.kills) &&
                        SafeReadI32(matchStats + deathsOffset, stats.deaths) &&
                        SafeReadI32(matchStats + assistsOffset, stats.assists);

                    if (!stats.known)
                    {
                        static bool notedStatsMiss = false;

                        if (!notedStatsMiss)
                        {
                            notedStatsMiss = true;
                            Log("[rada] scoreboard stats unavailable: match stats at %p "
                                "unreadable (tracking +0x%zX, kills/deaths/assists +0x%zX/+0x%zX/+0x%zX) - "
                                "cards show dashes\n",
                                reinterpret_cast<void*>(matchStats),
                                static_cast<size_t>(matchStatsOffset),
                                static_cast<size_t>(killsOffset),
                                static_cast<size_t>(deathsOffset),
                                static_cast<size_t>(assistsOffset));
                        }
                    }
                }
            }

            const Loadout loadout = ReadLoadout(entitySystem, pawn);

            const uint32_t pawnIndex = pawnHandle & 0x7FFF;
            const bool carryingBomb =
                team == 2 && health > 0 && bomb.carriedOwnerIndex != 0 &&
                bomb.carriedOwnerIndex == pawnIndex;

            if (!players.empty()) players += ",";
            players += PlayerDocument(
                index,
                steamId,
                teamName,
                health,
                armor,
                colorIndex,
                money,
                hasHelmet,
                hasDefuser,
                name,
                model,
                hasPosition,
                x,
                y,
                hasYaw,
                yaw,
                stats,
                loadout,
                carryingBomb);

            ++playerCount;
        }

        // localTeam: the side the observing machine is on, so the page can tell a
        // team-mate from an opponent. Absent in the menu, which the Bridge accepts.
        int32_t localTeam = 0;
        if (const uintptr_t controller = LocalController())
        {
            uint32_t localPawnHandle = 0;
            if (pawnHandleOffset && SafeReadU32(controller + pawnHandleOffset, localPawnHandle))
            {
                if (const uintptr_t localPawn = EntityByHandle(entitySystem, localPawnHandle))
                {
                    if (teamOffset)
                        SafeReadI32(localPawn + teamOffset, localTeam);
                }
            }
        }

        char stamp[32]{};
        RadaLog::UtcStamp(stamp, sizeof(stamp));

        std::string document;
        document += "{";
        document += "\"schemaVersion\":1";
        document += ",\"seq\":" + std::to_string(++g_sequence);
        document += ",\"observedAtUtc\":" + Quoted(stamp);
        document += ",\"emitterPid\":" + std::to_string(GetCurrentProcessId());
        document += ",\"agent\":" + Quoted(g_agent.c_str());
        document += ",\"map\":" + Quoted(map);
        document += ",\"localTeam\":";

        if (localTeam == 2) document += "\"T\"";
        else if (localTeam == 3) document += "\"CT\"";
        else if (localTeam == 1) document += "\"spectator\"";
        else document += "null";

        document += ",\"counts\":{\"T\":" + std::to_string(teamT) + ",\"CT\":" + std::to_string(teamCT) + "}";

        if (bomb.planted || bomb.carried)
        {
            const bool planted = bomb.planted;

            float fuse = 0.f;
            if (planted && now > 0.f && bomb.blowAt > 0.f)
            {
                fuse = bomb.blowAt - now;
                if (!std::isfinite(fuse) || fuse < 0.f || fuse > 60.f)
                    fuse = 0.f;
            }

            document += ",\"bomb\":{";
            document += std::string("\"kind\":\"") + (planted ? "planted" : "carried") + "\"";
            document += ",\"planted\":";
            document += planted ? "true" : "false";
            document += ",\"ticking\":";
            document += (planted && bomb.ticking) ? "true" : "false";
            document += ",\"defused\":";
            document += (planted && bomb.defused) ? "true" : "false";

            if (planted && bomb.beingDefused)
            {
                document += ",\"defusing\":true";
                if (now > 0.f && bomb.defuseAt > 0.f)
                {
                    const float remaining = bomb.defuseAt - now;
                    if (std::isfinite(remaining) && remaining >= 0.f && remaining <= 60.f)
                        document += ",\"defuseSeconds\":" + Number(remaining);
                }
            }

            if (fuse > 0.f)
                document += ",\"fuseSeconds\":" + Number(fuse);

            if (bomb.hasPosition)
                document += ",\"position\":{\"x\":" + Number(bomb.x) + ",\"y\":" + Number(bomb.y) + "}";

            document += "}";
        }

        document += ",\"players\":[" + players + "]";
        document += "}";

        // Atomic replace, so the Bridge never reads a half-written snapshot.
        const std::string temp = g_stateFile + ".tmp";
        FILE* file = nullptr;
        if (fopen_s(&file, temp.c_str(), "wb") != 0 || !file)
            return;

        fwrite(document.data(), 1, document.size(), file);
        fclose(file);

        MoveFileExW(WidePath(temp).c_str(), WidePath(g_stateFile).c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);

        if (playerCount == 0 && g_firstEmptyTick)
        {
            g_firstEmptyTick = false;
            Log("[rada] first tick found no players (entity system %p, map '%s')\n",
                reinterpret_cast<void*>(entitySystem), map);
        }

        // A board with players and no markers is either a feed without positions or
        // a map without art, and the two look identical on the page. Said once, so
        // the log names which this is instead of leaving it to be guessed.
        static int unpositionedTicks = 0;
        static bool unpositionedLogged = false;

        if (!unpositionedLogged && playerCount > 0 && positionedCount == 0 && ++unpositionedTicks == 50)
        {
            unpositionedLogged = true;
            Log("[rada] %d players observed, none with a position (scene node field +0x%zX, origin field +0x%zX)\n",
                playerCount,
                static_cast<size_t>(Field("sceneNode")),
                static_cast<size_t>(Field("origin")));
        }

        // The same for the other half of a blank board: a match is being observed
        // and no map name came with it. The pointer and clock are printed because
        // they tell "no CGlobalVars" from "a CGlobalVars without a map field".
        static int mapMissTicks = 0;
        static bool mapMissLogged = false;

        if (!mapMissLogged && !map[0] && playerCount > 0 && ++mapMissTicks == 50)
        {
            mapMissLogged = true;
            Log("[rada] %d players observed with no map name (global vars %p, curtime %.2f, "
                "cached field +0x%zX)\n",
                playerCount,
                reinterpret_cast<void*>(globalVars),
                static_cast<double>(now),
                static_cast<size_t>(g_mapNameOffset));
        }
    }

    void Worker()
    {
        RadaLog::NoteState("RUNNING", "observation loop active");
        g_workerDone.store(false);

        while (g_running.load())
        {
            Tick();
            Sleep(100);
        }

        RadaLog::NoteState("STOPPED", "Rada withdrawn by the Bridge switch");
        g_workerDone.store(true);
    }
}

extern "C" __declspec(dllexport) uint32_t __cdecl RadaInitialize(const RadaInterface::Request* request)
{
    if (!request || request->size != sizeof(RadaInterface::Request))
        return static_cast<uint32_t>(RadaInterface::RefusedBadSchema);

    if (request->processId != GetCurrentProcessId())
        return static_cast<uint32_t>(RadaInterface::RefusedNoProcess);

    if (!*request->configDirectory)
        return static_cast<uint32_t>(RadaInterface::RefusedNoDirectory);

    RadaLog::Initialize((std::string(request->configDirectory) + "n1ssan-radar.log").c_str(), request->statusDirectory);
    RadaLog::NoteState("STARTING", "component loaded");

    if (!AutoOffsets::Resolve())
    {
        // Named in the reused resolver's own log lines; this is the reason the
        // Bridge must not show a blank radar as "no players".
        RadaLog::NoteState("FAILED", "a required signature did not resolve", "E_SIGNATURES_STALE");
        return static_cast<uint32_t>(RadaInterface::RefusedBadSchema);
    }

    if (g_running.load())
        return static_cast<uint32_t>(RadaInterface::AlreadyRunning);

    // Assigning a std::thread over a joinable one calls std::terminate. A
    // joinable handle with the flag false can only come from a session that
    // stopped without joining, so retire it before the handle is replaced.
    RetireWorker();

    g_agent = request->agent;

    // state-<pid>.json lives under %LOCALAPPDATA%\n1ssan\radar: a directory of its
    // own, so it is never confused with the DLL's status files.
    //
    // configDirectory arrives as "%LOCALAPPDATA%\n1ssan\configs\" WITH its trailing
    // separator (EnsureRuntimeDirectory appends it), so trailing separators are
    // trimmed first: cutting at the trailing one would leave "configs" in the path
    // and write the document where the Bridge never looks.
    std::string root(request->configDirectory);
    while (!root.empty() && (root.back() == '\\' || root.back() == '/'))
        root.pop_back();

    const auto separator = root.find_last_of('\\');
    if (separator != std::string::npos)
        root = root.substr(0, separator);

    g_stateFile = root + "\\radar\\state-" + std::to_string(GetCurrentProcessId()) + ".json";

    CreateDirectoryW(WidePath(root + "\\radar").c_str(), nullptr);

    ResolveFields();

    g_running = true;
    g_worker = std::thread(Worker);

    return static_cast<uint32_t>(RadaInterface::Started);
}

extern "C" __declspec(dllexport) void __cdecl RadaShutdown()
{
    RetireWorker();
}
