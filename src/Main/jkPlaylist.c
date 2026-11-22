#include "jkPlaylist.h"

// Added (from tristamus/OpenJKDF2 9938168d, joiner's half): see jkPlaylist.h.

#if defined(QOL_IMPROVEMENTS) && defined(PLATFORM_DPLAY)

#include "Dss/sithMulti.h"
#include "Main/Main.h"
#include "stdPlatform.h"

#include <string.h>

jkPlaylistNext jkPlaylist_next;

void jkPlaylist_Named(const jkPlaylistNext* pNext)
{
    if ( sithNet_isServer )
        return;
    jkPlaylist_next = *pNext;
    jkPlaylist_next.bNamed = 1;
    jkPlaylist_next.gob[JKPLAYLIST_GOB_LEN - 1] = 0;
    jkPlaylist_next.jkl[JKPLAYLIST_JKL_LEN - 1] = 0;
    jkPlaylist_next.title[JKPLAYLIST_TITLE_LEN - 1] = 0;
    if ( jkPlaylist_next.bEnd )
    {
        stdPlatform_Printf("OpenJKDF2: the host's playlist is over\n");
        return;
    }
    stdPlatform_Printf("OpenJKDF2: the host goes on to %s:%s (%d of %d)\n", jkPlaylist_next.gob, jkPlaylist_next.jkl,
                       jkPlaylist_next.idx + 1, jkPlaylist_next.count);
}

void jkPlaylist_GameStarted(void)
{
    memset(&jkPlaylist_next, 0, sizeof(jkPlaylist_next));
}

void jkPlaylist_LevelStarted(void)
{
    jkPlaylist_next.bNamed = 0;
}

void jkPlaylist_LevelRules(int type)
{
    // Only a ranked Jedi game: a personalities game has no saber-only levels.
    if ( !Main_bMotsCompat || !(sithMulti_multiModeFlags & MULTIMODEFLAG_1000) )
        return;
    if ( type & JKM_EPISODE_SABER )
    {
        sithMulti_multiModeFlags |= MULTIMODEFLAG_2000;
        sithNet_MultiModeFlags |= MULTIMODEFLAG_2000;
    }
    else
    {
        sithMulti_multiModeFlags &= ~MULTIMODEFLAG_2000;
        sithNet_MultiModeFlags &= ~MULTIMODEFLAG_2000;
    }
}

#endif
