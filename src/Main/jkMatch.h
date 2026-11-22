#ifndef _JKMATCH_H
#define _JKMATCH_H

#include "types.h"

// Added (from tristamus/OpenJKDF2 3b5177d5, 3b9ecf96, the match record): in web
// lobby games, this game tells a lobby that keeps a record of its rooms'
// matches (jediknight.zone) what it sees of its match, as the browser build's
// packaging/wasm/ladder.js does: the kills it counts, and from the host its
// scoreboard, rules and game clock. The lobby puts the games' reports together
// into a match with a page of its own (/match/<id>). The report format and
// what the lobby does with it: src/ladder.js in tristamus/jkdf2mp-bb-server.
//
// Every game keeps score by itself: when a player dies, their own game tells
// the others who did it, and each game counts it. So each game reports the
// kills it counts (with what killed its own player, which only it knows), and
// the lobby takes a kill two games reported as one that happened. The host's
// scoreboard is the one the others take over, so only the host sends it.
//
// Reports go as "match <base64 of the JSON>" on the lobby connection, only to a
// lobby that said it keeps a record ("lobby ... match"): when the level starts,
// within 2 s of a kill, every 30 s otherwise, and when the level ends or the
// player leaves. Each carries the player key the lobby knows this player by
// (registry matchPlayerKey, from POST /ladder/key), or anon with global cvar
// net_matchName 0 ("put my name on match pages" off).
//
// Not ported: a level's last report kept for a lobby that's out of reach for a
// moment (our client doesn't take its seat back after a dropped connection, so
// the game is over then anyway); playlist positions (the desktop doesn't host
// playlists); screenshots of the final scoreboard on match pages.

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

// What a level's script set of a player's score by itself (jkMatch_Scripted).
#define JKMATCH_SCRIPTED_SCORE    (1)
#define JKMATCH_SCRIPTED_KILLS    (2)
#define JKMATCH_SCRIPTED_DEATHS   (4)
#define JKMATCH_SCRIPTED_SUICIDES (8)

// net_matchName (sithCvar_Startup, through stdComm_DPlay_StartupCvars).
void jkMatch_StartupCvars(void);
// A multiplayer level is loaded and this game is in it.
void jkMatch_Start(void);
// This game's player is about to die of pSource (sithActor_Hit).
void jkMatch_Dying(SithThing* pVictim, SithThing* pSource, int damageType);
// A kill as this game counts it (sithMulti_ProcessKilledPlayer).
void jkMatch_Kill(SithPlayer* pVictim, SithThing* pVictimThing, SithThing* pKiller);
// The host's scoreboard may have changed (sithMulti's score sync).
void jkMatch_Scores(void);
// The host: the level's script set a player's score, kills, deaths or suicides
// to something else than the game counted (JKMATCH_SCRIPTED_*).
void jkMatch_Scripted(int what);
// Each frame in a level: sends what's due.
void jkMatch_Tick(void);
// The level is over for this game; bLeft: its player leaves the game.
void jkMatch_End(int bLeft);

#endif

#endif // _JKMATCH_H
