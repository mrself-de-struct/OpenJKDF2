#ifndef _JKFEED_GAME_H
#define _JKFEED_GAME_H

#include "types.h"

// Added: spectator mode for a dedicated server on the Imperial Network
// Protocol: it sends its match to jediknight.zone's lobby (tristamus'
// jkdf2mp-bb-server, cloudflare/src/imperial-feed.js), whose pages and
// browser games watch it a delay behind, as they watch a lobby room's match.
// Only servers the lobby gave a key may (server.json "spectatorKey"; the
// lobby's site "spectatorLobby", https://jediknight.zone by default). The
// network side is Platform/Networking/DPlay/jkfeed.c.
//
// What it sends follows tristamus' browser host (web-mp f847dcf0 and on):
// every message to everyone, once, and a keyframe (the world as a player
// joining now gets it, sithMulti_FeedKeyframe) when the feed opens, at each
// new level, every minute and when a page asks. A browser host only has its
// own messages to send; ours has its players' too, so each goes with the id
// of the player who sent it (the feed's chunk kind 3).
//
// Players send their messages to everyone one player at a time, so the
// server can't see which of the ones it gets went to everyone: it leaves out
// the kinds that only ever go to it (jkFeed_CopyFrom).
//
// The feed is on while players are on (and ends JKFEED_EMPTY_MS after the
// last one leaves, so an empty server costs the lobby nothing) and
// sv_spectators is 1; sv_spectatorDelay is how far behind pages watch
// (30-300 s).

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

// sv_spectators, sv_spectatorDelay (jkServer_StartupCvars).
void jkFeed_StartupCvars(void);
// A dedicated server with its settings read: starts the feed's thread if
// server.json has a key.
void jkFeed_StartupDedicated(void);
// Every frame (jkServer_Tick): whether the feed should be on.
void jkFeed_Tick(void);
// Every frame in a level (sithMain): keyframes that are due.
void jkFeed_Frame(void);
// The game quits.
void jkFeed_Shutdown(void);

// The server's own message to everyone (stdComm_SendToPlayer), from cogMsgId on.
void jkFeed_CopyOwn(const void* pData, uint32_t len);
// A player's message, as the server takes it (sithMessage_ProcessMessages).
void jkFeed_CopyFrom(SithMessage* pMsg);
// Whether a keyframe is being made: DirectPlay_Send hands its messages
// (to JKFEED_KEY_ID) to the feed.
int jkFeed_IsKeyframing(void);
void jkFeed_KeyPacket(const void* pData, uint32_t len);

// For gameinfo/status.
void jkFeed_Describe(char* pOut, int outLen);

#endif

#endif // _JKFEED_GAME_H
