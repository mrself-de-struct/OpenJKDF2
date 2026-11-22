#include "jkMatch.h"

// Added (from tristamus/OpenJKDF2 3b5177d5, 3b9ecf96, the match record): see
// jkMatch.h. A C copy of packaging/wasm/ladder.js and the engine side in his
// stdComm_WSRelay.c (stdComm_WSRelay_Match*), for the web lobby connection.

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

#include "jk.h"
#include "Cog/jkCog.h"
#include "Dss/sithMulti.h"
#include "Gameplay/sithPlayer.h"
#include "General/stdFnames.h"
#include "General/stdStrTable.h"
#include "Gui/jkGUITitle.h"
#include "Main/jkStrings.h"
#include "Main/sithCvar.h"
#include "Platform/Networking/DPlay/dplay_shim.h"
#include "Platform/Networking/DPlay/stdComm_dplay.h"
#include "Platform/Networking/Hits/stdComm_WSRelay.h"
#include "Platform/wuRegistry.h"
#include "World/sithWorld.h"
#include "stdPlatform.h"
#include "version.h"

#include "General/stdString.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define JKMATCH_KILL_MS     (2000)          // a kill goes within this
#define JKMATCH_BEAT_MS     (30000)         // a report at least this often
#define JKMATCH_RETRY_MS    (1000)          // a report that couldn't go is tried again
#define JKMATCH_MAX_EVENTS  (64)            // kills in one report, as many as the lobby takes
#define JKMATCH_MAX_AT_ONCE (4)             // reports at once
#define JKMATCH_MAX_WAITING (1024)          // kills kept while none can go
#define JKMATCH_MAX_AGO_MS  (10 * 60 * 1000)
#define JKMATCH_MAX_ROWS    (32)
#define JKMATCH_KEY_MS      (4000)          // waiting for the lobby's player key
#define JKMATCH_REPORT_MAX  (16384)

typedef struct jkMatchKill
{
    int n;
    uint32_t at;
    int victim, killer, kind;
} jkMatchKill;

static struct
{
    int bOn;              // in a level that's being reported
    int lv;               // which level of this run it is, from 1
    char aMap[33];
    char aTitle[49 * 3];  // UTF-8
    int bHost, bIdle;
    uint32_t mode;
    int scoreLimit, timeLimitMin;
    uint32_t since;       // when this game got into the level
    int n;                // kills counted in it
    jkMatchKill aWaiting[JKMATCH_MAX_WAITING];
    int numWaiting;
    int32_t aRows[JKMATCH_MAX_ROWS][6];
    int numRows, bHaveRows;
    int32_t aTeams[5];
    int scr;
    uint32_t sentAt, triedAt;
    int kind;             // what killed this game's player, until the kill is counted
} jkMatch;

// What the level's script set of a player's score, on the host; kept from
// before the level's start is reported (a script can do it as the level opens)
// until its end.
static int jkMatch_scripted = 0;

// net_matchName: put this player's name on the lobby's match pages (0: Anonymous,
// and no player key either)
static int jkMatch_bName = 1;
static char jkMatch_aKey[33];
static int jkMatch_bKeyAsked = 0;

void jkMatch_StartupCvars(void)
{
    sithCvar_RegisterBool("net_matchName", 1, &jkMatch_bName, CVARFLAG_GLOBAL);
}

static int jkMatch_Active(void)
{
    return sithNet_isMulti && stdComm_DPlay_IsWebLobby();
}

// The player key, once a run (POST /ladder/key, the one we kept if the lobby
// takes it): only for a lobby that keeps a record, and a player on its pages.
static void jkMatch_AskKey(void)
{
    char aKept[64], aKey[33];

    if (jkMatch_bKeyAsked || !jkMatch_bName || !dps_WebMatchCanSend())
        return;
    jkMatch_bKeyAsked = 1;
    wuRegistry_GetStr("matchPlayerKey", aKept, sizeof(aKept), "");
    if (dps_WebMatchKey(aKept, aKey, JKMATCH_KEY_MS))
    {
        stdString_SafeStrCopy(jkMatch_aKey, aKey, sizeof(jkMatch_aKey));
        if (strcmp(aKept, aKey))
            wuRegistry_SaveStr("matchPlayerKey", aKey);
    }
    else if (strlen(aKept) == 32 && strspn(aKept, "0123456789abcdef") == 32)
    {
        stdString_SafeStrCopy(jkMatch_aKey, aKept, sizeof(jkMatch_aKey));
    }
}

// ---- JSON

typedef struct jkMatchOut
{
    char* p;
    size_t len, cap;
} jkMatchOut;

static void jkMatch_Put(jkMatchOut* o, const char* fmt, ...)
{
    va_list ap;
    int k;
    if (o->len >= o->cap)
        return;
    va_start(ap, fmt);
    k = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    o->len = (k < 0 || (size_t)k >= o->cap - o->len) ? o->cap : o->len + (size_t)k;
}

// A UTF-8 string (ours, valid) as a JSON string.
static void jkMatch_PutStr(jkMatchOut* o, const char* s)
{
    jkMatch_Put(o, "\"");
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            jkMatch_Put(o, "\\%c", c);
        else if (c < 0x20)
            jkMatch_Put(o, "\\u%04x", c);
        else
            jkMatch_Put(o, "%c", c);
    }
    jkMatch_Put(o, "\"");
}

// Up to maxUnits UTF-16 units of a title as UTF-8 (lone surrogates dropped).
static void jkMatch_Utf8(char* pOut, size_t cap, const char16_t* pIn, int maxUnits)
{
    size_t k = 0;
    for (int i = 0; pIn && pIn[i] && i < maxUnits; i++)
    {
        uint32_t c = pIn[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < maxUnits && pIn[i + 1] >= 0xDC00 && pIn[i + 1] < 0xE000)
        {
            c = 0x10000 + ((c - 0xD800) << 10) + (pIn[i + 1] - 0xDC00);
            i++;
        }
        else if (c >= 0xD800 && c < 0xE000)
            continue;
        if (c < 0x80 && k + 1 < cap)
            pOut[k++] = (char)c;
        else if (c < 0x800 && k + 2 < cap)
        {
            pOut[k++] = (char)(0xC0 | (c >> 6));
            pOut[k++] = (char)(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000 && k + 3 < cap)
        {
            pOut[k++] = (char)(0xE0 | (c >> 12));
            pOut[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            pOut[k++] = (char)(0x80 | (c & 0x3F));
        }
        else if (c >= 0x10000 && k + 4 < cap)
        {
            pOut[k++] = (char)(0xF0 | (c >> 18));
            pOut[k++] = (char)(0x80 | ((c >> 12) & 0x3F));
            pOut[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            pOut[k++] = (char)(0x80 | (c & 0x3F));
        }
        else
            break;
    }
    pOut[k] = 0;
}

// The level's title as the loading screen shows it, or the level's name where it
// has none (as his wsrelay_matchTitle).
static char16_t* jkMatch_Title(char* pJklFname)
{
    char aKey[64];
    char16_t* pTitle;

    stdFnames_CopyShortName(aKey, 64, pJklFname);
    jkGuiTitle_sub_4189A0(aKey);
    pTitle = stdStrTable_GetValue(&jkStrings_tableExtOver, aKey);
    if (!pTitle)
        pTitle = stdStrTable_GetValue(&jkCog_strings, aKey);
    if (!pTitle)
        pTitle = jkStrings_GetUniStringWithFallback(aKey);
    return pTitle;
}

// One report: up to JKMATCH_MAX_EVENTS of the waiting kills, and pEnd ("level",
// "left" or ""). Returns how many kills it has, -1 if it couldn't go.
static int jkMatch_SendOne(const char* pEnd)
{
    static char aJson[JKMATCH_REPORT_MAX];
    jkMatchOut o = { aJson, 0, sizeof(aJson) };
    uint32_t now = stdPlatform_GetTimeMsec();
    int numKills = jkMatch.numWaiting < JKMATCH_MAX_EVENTS ? jkMatch.numWaiting : JKMATCH_MAX_EVENTS;

    jkMatch_Put(&o, "{\"v\":1,\"lv\":%d,\"map\":", jkMatch.lv);
    jkMatch_PutStr(&o, jkMatch.aMap);
    jkMatch_Put(&o, ",\"title\":");
    jkMatch_PutStr(&o, jkMatch.aTitle);
    jkMatch_Put(&o, ",\"t\":%u,\"build\":", (unsigned)(now - jkMatch.since));
    jkMatch_PutStr(&o, openjkdf2_aReleaseCommitShort ? openjkdf2_aReleaseCommitShort : "");
    jkMatch_Put(&o, ",\"ev\":[");
    for (int i = 0; i < numKills; i++)
    {
        jkMatchKill* k = &jkMatch.aWaiting[i];
        uint32_t ago = now - k->at;
        if (ago > JKMATCH_MAX_AGO_MS)
            ago = JKMATCH_MAX_AGO_MS;
        jkMatch_Put(&o, "%s[%d,%u,%d,%d,%d]", i ? "," : "", k->n, (unsigned)ago, k->victim, k->killer, k->kind);
    }
    jkMatch_Put(&o, "]");
    if (!jkMatch_bName)
        jkMatch_Put(&o, ",\"anon\":1");
    else if (jkMatch_aKey[0])
        jkMatch_Put(&o, ",\"pk\":\"%s\"", jkMatch_aKey);
    if (jkMatch.bIdle)
        jkMatch_Put(&o, ",\"idle\":1");
    if (jkMatch.bHost)
    {
        jkMatch_Put(&o, ",\"rules\":{\"mode\":%u,\"sl\":%d,\"tl\":%d}", (unsigned)jkMatch.mode,
                    jkMatch.scoreLimit > 0 ? jkMatch.scoreLimit : 0, jkMatch.timeLimitMin > 0 ? jkMatch.timeLimitMin : 0);
        if (jkMatch.bHaveRows)
        {
            jkMatch_Put(&o, ",\"sb\":[");
            for (int i = 0; i < jkMatch.numRows; i++)
            {
                int32_t* r = jkMatch.aRows[i];
                jkMatch_Put(&o, "%s[%d,%d,%d,%d,%d,%d]", i ? "," : "", r[0], r[1], r[2], r[3], r[4], r[5]);
            }
            jkMatch_Put(&o, "],\"teams\":[%d,%d,%d,%d,%d]", jkMatch.aTeams[0], jkMatch.aTeams[1], jkMatch.aTeams[2],
                        jkMatch.aTeams[3], jkMatch.aTeams[4]);
        }
        if (jkMatch.scr)
            jkMatch_Put(&o, ",\"scr\":%d", jkMatch.scr);
        // The host's game clock, which its time limit goes by: only while the
        // level's on
        if (!pEnd[0])
            jkMatch_Put(&o, ",\"gt\":%u", (unsigned)sithTime_g_msecGameTime);
    }
    if (pEnd[0])
        jkMatch_Put(&o, ",\"end\":\"%s\"", pEnd);
    jkMatch_Put(&o, "}");
    if (o.len >= o.cap || !dps_WebMatchSend(aJson, o.len))
        return -1;
    return numKills;
}

// Sends what's waiting, and the level's end with the last of it if pEnd says so.
// 0 if the lobby can't be reached or keeps no record.
static int jkMatch_Send(const char* pEnd)
{
    uint32_t now = stdPlatform_GetTimeMsec();
    int drop = 0;

    jkMatch.triedAt = now;
    if (!dps_WebMatchCanSend())
        return 0;
    // What's too old to place is dropped.
    while (drop < jkMatch.numWaiting && now - jkMatch.aWaiting[drop].at > JKMATCH_MAX_AGO_MS)
        drop++;
    if (drop)
    {
        jkMatch.numWaiting -= drop;
        memmove(jkMatch.aWaiting, jkMatch.aWaiting + drop, jkMatch.numWaiting * sizeof(jkMatchKill));
    }
    for (int i = 0; i < JKMATCH_MAX_AT_ONCE; i++)
    {
        int bLast = jkMatch.numWaiting <= JKMATCH_MAX_EVENTS;
        int sent = jkMatch_SendOne(bLast ? pEnd : "");
        if (sent < 0)
            return 0;
        jkMatch.numWaiting -= sent;
        memmove(jkMatch.aWaiting, jkMatch.aWaiting + sent, jkMatch.numWaiting * sizeof(jkMatchKill));
        jkMatch.sentAt = now;
        if (bLast)
            return 1;
    }
    return !pEnd[0];
}

// ---- What the engine calls

void jkMatch_Start(void)
{
    const char* pMap;
    int k = 0;

    if (!jkMatch_Active() || !sithWorld_g_pCurrentWorld)
        return;
    jkMatch_AskKey();
    pMap = sithWorld_g_pCurrentWorld->map_jkl_fname;
    for (; pMap[k] && k < 32; k++)
    {
        char c = pMap[k];
        jkMatch.aMap[k] = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-') ? c : '_';
    }
    jkMatch.aMap[k] = 0;
    if (!k)
        strcpy(jkMatch.aMap, "unknown");
    jkMatch_Utf8(jkMatch.aTitle, sizeof(jkMatch.aTitle), jkMatch_Title(sithWorld_g_pCurrentWorld->map_jkl_fname), 48);
    jkMatch.bOn = 1;
    jkMatch.lv++;
    jkMatch.bHost = sithNet_isServer;
    jkMatch.bIdle = sithNet_isServer && jkGuiNetHost_bIsDedicated;
    jkMatch.mode = sithNet_MultiModeFlags;
    jkMatch.scoreLimit = sithNet_scorelimit;
    jkMatch.timeLimitMin = sithNet_multiplayer_timelimit / 60000;
    jkMatch.since = stdPlatform_GetTimeMsec();
    jkMatch.n = 0;
    jkMatch.numWaiting = 0;
    jkMatch.bHaveRows = 0;
    jkMatch.scr = 0;
    jkMatch.sentAt = jkMatch.triedAt = 0;
    jkMatch.kind = 0;
    jkMatch_Scores();
    jkMatch_Send("");
}

void jkMatch_Dying(SithThing* pVictim, SithThing* pSource, int damageType)
{
    if (jkMatch.bOn && pVictim && pVictim == sithPlayer_g_pLocalPlayerThing)
        jkMatch.kind = pSource ? stdComm_WSRelay_HitKind(pSource, damageType) : STDCOMM_WSRELAY_KIND_OTHER;
}

void jkMatch_Kill(SithPlayer* pVictim, SithThing* pVictimThing, SithThing* pKiller)
{
    jkMatchKill* k;

    if (!jkMatch.bOn || !pVictim || !pVictim->playerNetId)
        return;
    if (jkMatch.numWaiting >= JKMATCH_MAX_WAITING)
    {
        jkMatch.numWaiting--;
        memmove(jkMatch.aWaiting, jkMatch.aWaiting + 1, jkMatch.numWaiting * sizeof(jkMatchKill));
    }
    k = &jkMatch.aWaiting[jkMatch.numWaiting++];
    k->n = ++jkMatch.n;
    k->at = stdPlatform_GetTimeMsec();
    k->victim = (int)pVictim->playerNetId;
    // Nobody's kill, as the game scores it: a fall, the level, the player's own doing.
    k->killer = 0;
    if (pKiller && pKiller != pVictimThing && pKiller->type == SITH_THING_PLAYER && pKiller->actorParams.pPlayer)
        k->killer = (int)pKiller->actorParams.pPlayer->playerNetId;
    // Only the victim's own game knows what killed them.
    k->kind = 0;
    if (pVictimThing == sithPlayer_g_pLocalPlayerThing)
    {
        k->kind = jkMatch.kind ? jkMatch.kind : STDCOMM_WSRELAY_KIND_OTHER;
        jkMatch.kind = 0;
    }
}

void jkMatch_Scores(void)
{
    if (!jkMatch.bOn || !jkMatch.bHost)
        return;
    jkMatch.numRows = 0;
    for (int i = 0; i < jkPlayer_maxPlayers && i < JKMATCH_MAX_ROWS; i++)
    {
        SithPlayer* pPlayer = &jkPlayer_playerInfos[i];
        int32_t* r;
        if (!(pPlayer->flags & 1) || !pPlayer->playerNetId)
            continue;
        r = jkMatch.aRows[jkMatch.numRows++];
        r[0] = (int32_t)pPlayer->playerNetId;
        r[1] = pPlayer->score;
        r[2] = pPlayer->numKills;
        r[3] = pPlayer->numKilled;
        r[4] = pPlayer->numSuicides;
        r[5] = (int32_t)pPlayer->teamNum;
    }
    for (int i = 0; i < 5; i++)
        jkMatch.aTeams[i] = sithNet_teamScore[i];
    jkMatch.bHaveRows = 1;
    // The mode flags as they are now, which a level's script can add to.
    jkMatch.mode = sithNet_MultiModeFlags;
    jkMatch.scr |= jkMatch_scripted & 15;
}

void jkMatch_Scripted(int what)
{
    // The host's only: its scoreboard is the one the others take over.
    if (sithNet_isMulti && sithNet_isServer)
        jkMatch_scripted |= what;
}

void jkMatch_Tick(void)
{
    uint32_t now;

    if (!jkMatch.bOn)
        return;
    now = stdPlatform_GetTimeMsec();
    if (now - jkMatch.triedAt < JKMATCH_RETRY_MS && jkMatch.triedAt != jkMatch.sentAt)
        return;
    if ((jkMatch.numWaiting && now - jkMatch.aWaiting[0].at >= JKMATCH_KILL_MS) || now - jkMatch.sentAt >= JKMATCH_BEAT_MS)
        jkMatch_Send("");
}

void jkMatch_End(int bLeft)
{
    if (jkMatch.bOn)
    {
        jkMatch_Scores();
        jkMatch_Send(bLeft ? "left" : "level");
        jkMatch.bOn = 0;
        jkMatch.numWaiting = 0;
    }
    // The next level's script starts with nothing set.
    jkMatch_scripted = 0;
}

#endif
