#ifndef _JKFEED_H
#define _JKFEED_H

// Added: a dedicated server's match feed for jediknight.zone's spectator mode
// (tristamus' lobby, jkdf2mp-bb-server: cloudflare/src/imperial-feed.js asks
// for one, cloudflare/src/feed.js carries it). The network side: asking the
// lobby for a feed, its WebSocket and the chunks, on a thread of its own so the
// game never waits on the network. src/Main/jkFeed.c is the game's side.
//
// A feed: POST <site>/imperial-feed (Authorization: Bearer <key>) with
// {"episode", "map", "delay"} answers {"room", "token", "url", "delay"}; the
// server then sends binary chunks to url (wss://<site>/feed/<room>?up=<token>):
// a kind byte, then packets. Kind 3: u32 sender id (LE), u16 length (LE), the
// message from cogMsgId on; kinds 1 and 2: a keyframe (u16 length, message),
// started by a JKF1 head and ended by JKF1 {"v":1,"end":true}. {"end": true}
// (with "off": true when watching was turned off) ends it.

#include <stdint.h>
#include <stddef.h>

// The id no player has that a keyframe's messages are sent to
// (sithMulti_FeedKeyframe): DirectPlay_Send hands them to the feed. The same
// as tristamus' WSRELAY_FEED_KEY_ID; relay ids count up from 1.
#define JKFEED_KEY_ID (0x7FFF4B46)

#if defined(PLATFORM_DPLAY) && defined(PLATFORM_CURL)

// The lobby's site ("https://jediknight.zone") and this server's key. Starts
// the thread the first time. Returns 0 if it couldn't.
int jkfeed_Start(const char* pSite, const char* pKey);
// Stops the thread, ending the feed first if one is on (waits up to ~3 s).
void jkfeed_Stop(void);

// What the game wants: a feed for this level with this delay (bOn), or none
// (bOff: watching was turned off, rather than the server being empty).
void jkfeed_Want(int bOn, const char* pEpisode, const char* pMap, int delaySecs, int bOff);
// Whether messages go anywhere now (a feed's socket is open).
int jkfeed_IsOpen(void);

// One message (from cogMsgId on) sent to everyone, by player id.
void jkfeed_Copy(uint32_t idFrom, const void* pData, size_t len);

// Whether to make a keyframe now: once the socket opens, at a new level
// (bNewLevel), every minute, and when a page watching asks ("key").
int jkfeed_KeyWanted(int bNewLevel);
// A keyframe: its head (the JSON after JKF1), its messages, its end.
void jkfeed_KeyBegin(const char* pHeadJson);
void jkfeed_KeyAdd(const void* pData, size_t len);
void jkfeed_KeyEnd(void);

// One line for the console (status, gameinfo).
void jkfeed_Describe(char* pOut, size_t cap);

#endif

#endif // _JKFEED_H
