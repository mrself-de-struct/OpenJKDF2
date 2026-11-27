#include "jkFeed.h"

// Added: spectator mode for a dedicated server on the Imperial Network
// Protocol (see jkFeed.h).

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

#include "jk.h"
#include "Dss/sithMulti.h"
#include "General/stdJSON.h"
#include "General/stdString.h"
#include "Main/Main.h"
#include "Main/sithCvar.h"
#include "Platform/Common/stdLog.h"
#include "Platform/Networking/DPlay/dplay_shim.h"
#include "Platform/Networking/DPlay/jkfeed.h"
#include "Platform/Networking/DPlay/stdComm_dplay.h"
#include "Platform/Networking/Hits/stdComm_WSRelay.h"
#include "Win95/stdComm.h"
#include "World/jkPlayer.h"
#include "World/sithWorld.h"
#include "stdPlatform.h"

#include <stdio.h>
#include <string.h>

#define JKFEED_SITE_DEFAULT "https://jediknight.zone"
#define JKFEED_DELAY_MIN    30
#define JKFEED_DELAY_MAX    300
// How long the server stays on its feed with no players: a player who drops
// and comes back, or a level change, doesn't end it.
#define JKFEED_EMPTY_MS     30000

static int jkFeed_bSpectators = 1;
static int jkFeed_delay = JKFEED_DELAY_MIN;

static struct
{
    int bStarted;
    int bOn;                // what jkfeed_Want was last told
    int lastDelay;
    uint32_t emptySinceMs;
    int bKeyframing;
    char aKeyLevel[96];     // "<episode>/<map>" of the last keyframe
} jkFeed;

void jkFeed_StartupCvars(void)
{
    sithCvar_RegisterBool("sv_spectators", 1, &jkFeed_bSpectators, CVARFLAG_GLOBAL);
    sithCvar_RegisterInt("sv_spectatorDelay", JKFEED_DELAY_MIN, &jkFeed_delay, CVARFLAG_GLOBAL);
}

#ifdef PLATFORM_CURL

void jkFeed_StartupDedicated(void)
{
    char aKey[128], aSite[256];
    if (jkFeed.bStarted)
        return;
    stdJSON_GetString(SERVER_FNAME, "spectatorKey", aKey, sizeof(aKey), "");
    if (!aKey[0])
        return;
    stdJSON_GetString(SERVER_FNAME, "spectatorLobby", aSite, sizeof(aSite), JKFEED_SITE_DEFAULT);
    if (!aSite[0])
        stdString_SafeStrCopy(aSite, JKFEED_SITE_DEFAULT, sizeof(aSite));
    jkFeed.bStarted = jkfeed_Start(aSite, aKey);
    memset(aKey, 0, sizeof(aKey));
    if (jkFeed.bStarted)
        stdLog_Printf("server", "spectators: matches watchable on %s (sv_spectators %d, sv_spectatorDelay %d s)",
                      aSite, jkFeed_bSpectators, jkFeed_delay);
}

static int jkFeed_Delay(void)
{
    if (jkFeed_delay < JKFEED_DELAY_MIN)
        return JKFEED_DELAY_MIN;
    if (jkFeed_delay > JKFEED_DELAY_MAX)
        return JKFEED_DELAY_MAX;
    return jkFeed_delay;
}

// Players in the game, without the server's own.
static int jkFeed_NumPlayers(void)
{
    int n = 0;
    for (uint32_t i = 0; i < jkPlayer_maxPlayers && i < JKPLAYER_NUM_INFOS; i++)
        if ((jkPlayer_playerInfos[i].flags & 1) && jkPlayer_playerInfos[i].playerNetId != stdComm_dplayIdSelf)
            n++;
    return n;
}

void jkFeed_Tick(void)
{
    uint32_t now;
    int bWant;

    if (!jkFeed.bStarted)
        return;
    now = stdPlatform_GetTimeMsec();
    if (!jkFeed_bSpectators)
    {
        if (jkFeed.bOn)
        {
            stdLog_Printf("server", "spectators: watching turned off");
            jkfeed_Want(0, NULL, NULL, 0, 1);
            jkFeed.bOn = 0;
        }
        return;
    }

    bWant = sithNet_isMulti && sithNet_isServer && dps_IsRelayActive() && jkFeed_NumPlayers() > 0;
    if (bWant)
        jkFeed.emptySinceMs = 0;
    else if (jkFeed.bOn)
    {
        if (!jkFeed.emptySinceMs)
            jkFeed.emptySinceMs = now ? now : 1;
        if (now - jkFeed.emptySinceMs < JKFEED_EMPTY_MS)
            return;
        jkFeed.emptySinceMs = 0;
        jkfeed_Want(0, NULL, NULL, 0, 0);
        jkFeed.bOn = 0;
        return;
    }
    if (!bWant)
        return;
    if (!jkFeed.bOn || jkFeed.lastDelay != jkFeed_Delay())
    {
        jkFeed.bOn = 1;
        jkFeed.lastDelay = jkFeed_Delay();
        jkfeed_Want(1, jkRes_episodeGobName, jkMain_aLevelJklFname, jkFeed.lastDelay, 0);
    }
}

// A file name for JSON (they're plain, but a quote or backslash would break it).
static void jkFeed_JsonName(char* pOut, size_t cap, const char* pIn)
{
    size_t n = 0;
    for (; *pIn && n + 1 < cap; pIn++)
        if (*pIn != '"' && *pIn != '\\' && (unsigned char)*pIn >= 0x20)
            pOut[n++] = *pIn;
    pOut[n] = 0;
}

void jkFeed_Frame(void)
{
    char aLevel[96], aHead[512], aEpisode[64], aMap[64];
    const char* pTail;

    if (!jkFeed.bStarted || !jkFeed.bOn || !sithNet_isServer || !sithWorld_g_pCurrentWorld || !jkfeed_IsOpen())
        return;
    stdString_snprintf(aLevel, sizeof(aLevel), "%s/%s", jkRes_episodeGobName, jkMain_aLevelJklFname);
    if (!jkfeed_KeyWanted(strcmp(aLevel, jkFeed.aKeyLevel) != 0))
        return;
    stdString_SafeStrCopy(jkFeed.aKeyLevel, aLevel, sizeof(jkFeed.aKeyLevel));

    // JKF1 and the level, as tristamus' wsrelay_js_feed_key_begin; plus the
    // server's own id, which its messages count as sent by.
    jkFeed_JsonName(aEpisode, sizeof(aEpisode), jkRes_episodeGobName);
    jkFeed_JsonName(aMap, sizeof(aMap), jkMain_aLevelJklFname);
    pTail = stdComm_DPlay_HostModTail();
    stdString_snprintf(aHead, sizeof(aHead),
                       "{\"v\":1,\"game\":\"%s\",\"episode\":\"%s\",\"map\":\"%s\",\"t\":%u,\"mode\":%d,\"sum\":%u,\"tail\":\"%s\",\"host\":%u}",
                       Main_bMotsCompat ? "mots" : "jk1", aEpisode, aMap, (unsigned)sithTime_g_msecGameTime,
                       (int)sithNet_MultiModeFlags, (unsigned)sithNet_checksum, pTail ? pTail : "",
                       (unsigned)stdComm_dplayIdSelf);
    jkfeed_KeyBegin(aHead);
    jkFeed.bKeyframing = 1;
    sithMulti_FeedKeyframe(JKFEED_KEY_ID);
    jkFeed.bKeyframing = 0;
    jkfeed_KeyEnd();
}

void jkFeed_Shutdown(void)
{
    if (!jkFeed.bStarted)
        return;
    jkfeed_Stop();
    jkFeed.bStarted = 0;
    jkFeed.bOn = 0;
}

void jkFeed_CopyOwn(const void* pData, uint32_t len)
{
    if (jkFeed.bStarted && jkFeed.bOn && sithNet_isServer)
        jkfeed_Copy((uint32_t)stdComm_dplayIdSelf, pData, len);
}

void jkFeed_CopyFrom(SithMessage* pMsg)
{
    if (!jkFeed.bStarted || !jkFeed.bOn || !sithNet_isServer || !jkfeed_IsOpen())
        return;
    if ((int)pMsg->netMsg.idx == stdComm_dplayIdSelf || sithPlayer_GetPlayerNum(pMsg->netMsg.idx) < 0)
        return;
    switch (pMsg->netMsg.cogMsgId)
    {
        // Only ever sent to the server: joining, pings, acks, and asking it
        // to pick an item up, set a team or a saber (it then tells everyone)
        case DSS_JOINREQUEST:
        case DSS_WELCOME:
        case DSS_JOINING:
        case DSS_ENUMPLAYERS:
        case DSS_LEAVEJOIN:
        case DSS_QUIT:
        case DSS_PING:
        case DSS_PINGREPLY:
        case DSS_RESET:
        case DSS_TAKEITEM1:
        case DSS_SETTEAM:
        case DSS_SABERINFO1:
            return;
        default:
            break;
    }
    // Hit what you see's claims (to the player hit) and anything else past
    // the game's own messages
    if (pMsg->netMsg.cogMsgId >= DSS_MAX)
        return;
    jkfeed_Copy(pMsg->netMsg.idx, &pMsg->netMsg.cogMsgId, pMsg->netMsg.msg_size + 4);
}

int jkFeed_IsKeyframing(void)
{
    return jkFeed.bKeyframing;
}

void jkFeed_KeyPacket(const void* pData, uint32_t len)
{
    if (jkFeed.bKeyframing)
        jkfeed_KeyAdd(pData, len);
}

void jkFeed_Describe(char* pOut, int outLen)
{
    jkfeed_Describe(pOut, (size_t)outLen);
}

#else // no curl: no feed

void jkFeed_StartupDedicated(void) {}
void jkFeed_Tick(void) {}
void jkFeed_Frame(void) {}
void jkFeed_Shutdown(void) {}
void jkFeed_CopyOwn(const void* pData, uint32_t len) { (void)pData; (void)len; }
void jkFeed_CopyFrom(SithMessage* pMsg) { (void)pMsg; }
int jkFeed_IsKeyframing(void) { return 0; }
void jkFeed_KeyPacket(const void* pData, uint32_t len) { (void)pData; (void)len; }
void jkFeed_Describe(char* pOut, int outLen) { stdString_SafeStrCopy(pOut, "not in this build", outLen); }

#endif

#endif
