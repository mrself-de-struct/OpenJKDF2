#ifndef _JKPLAYLIST_H
#define _JKPLAYLIST_H

#include "types.h"

// Added (from tristamus/OpenJKDF2 9938168d, joiner's half): a host's level
// playlist in web lobby games (the browser build's, netcode 2). When a level
// ends, the host's end-of-level message names the next level, episode and all
// (jkDSS_ProcessEndLevel), and every game goes on to that one instead of working
// the next level out from its own copy of the episode (jkMain_FollowPlaylist).
// The desktop doesn't host playlists; its own end-of-level message names none,
// which the browser build reads as before playlists.

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

#define JKPLAYLIST_GOB_LEN (32)
#define JKPLAYLIST_JKL_LEN (64)
#define JKPLAYLIST_TITLE_LEN (48)

// The next level, as the host named it when this level ended.
typedef struct jkPlaylistNext
{
    int bNamed;     // named at this level's end, and not yet gone on to
    int bEnd;       // the playlist is over: the game ends after the score screen
    int idx;        // its place in the playlist, from 0
    int count;
    int bLoop;
    char gob[JKPLAYLIST_GOB_LEN];
    char jkl[JKPLAYLIST_JKL_LEN];
    char16_t title[JKPLAYLIST_TITLE_LEN];
} jkPlaylistNext;

extern jkPlaylistNext jkPlaylist_next;

// A joiner: the host named the next level (jkDSS_ProcessEndLevel).
void jkPlaylist_Named(const jkPlaylistNext* pNext);
// A new game: nothing named by an earlier game's host.
void jkPlaylist_GameStarted(void);
// Going on to the named level: it's no longer pending.
void jkPlaylist_LevelStarted(void);
// Every game, as a level of a playlist's ranked Jedi game (MotS) loads, with
// its episode's type: saber only (MULTIMODEFLAG_2000) on for a saber-only
// level, off for the others.
void jkPlaylist_LevelRules(int type);

#endif

#endif // _JKPLAYLIST_H
