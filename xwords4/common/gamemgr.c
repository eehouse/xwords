/* 
 * Copyright 2024-2026 by Eric House (xwords@eehouse.org).  All rights
 * reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 */

#include "gamemgrp.h"
#include "xwarray.h"
#include "dictmgrp.h"
#include "stats.h"
#include "devicep.h"
#include "nli.h"
#include "dbgutil.h"
#include "timers.h"
#include "strutils.h"

#include "LocalizedStrIncludes.h"

#define KEY_GAMEMGR "gmgr"
#define KEY_STATE "state"
#define KEY_GAMES "games"
#define KEY_DATA "data"
#define KEY_CONVERT "conv"
#define KEY_LOADING "pending"
#define KEY_GRP "grp"
#define KEY_HOST "host"
#define KEY_GROUPS "groups"
#define KEY_IDS "ids"
#define KEY_SUM "sum"
#define KEY_REFS "refs"
#define KEY_GI "gi"
#define KEY_COMMS "comms"
#define MAX_KEYS 4
#define FLAG_HASCOMMS 0x01
#define MAX_GROUP_NAME 32

/* Highest possible bit that doesn't get messed with by signed/unsigned
   translations: hi java */
#define GROUP_BIT 0x4000000000000000

typedef struct _GameEntry {
    GameRef gr;
    GameData* gd;
    XP_U16 index;
} GameEntry;

typedef struct _GroupState {
    XW_DUtilCtxt* duc;          /* so GroupState can be useful as closure */
    union {
        XWArray* games;         /* used if collapsed is NOT set */
        XP_U16 nGames;          /* used if collapsed is set */
    } u;
    GroupRef grp;
    XP_UCHAR name[MAX_GROUP_NAME+1];
    SortOrderElem soes[SO_NSOS];
    XP_U16 nSOs;
    XP_Bool collapsed;
    XP_U16 index;
} GroupState;

typedef struct _DeleteData {
    XW_DUtilCtxt* duc;
    XWEnv xwe;
    GameRef target;            /* might be null */
    GameEntry* ge;
} DeleteData;

static void insertGr( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GameData* gd );
static void gmgr_addGR( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr );
static void loadGamesOnce( XW_DUtilCtxt* duc, XWEnv xwe );
static XP_U32 gameIDFromGR( GameRef gr );
static GroupState* addGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                             const XP_UCHAR* name );
typedef void (*OnGameProc)( GameRef game, XWEnv xwe, void* closure );

typedef struct _KeyStore {
    const XP_UCHAR* keys[MAX_KEYS+1];
    XP_UCHAR storage[128];
} KeyStore;
static void mkKeys( GameRef gr, KeyStore* ksp, const XP_UCHAR* second );
static GameRef grFromKey( const XP_UCHAR* key );
static void storeGroups( XW_DUtilCtxt* duc, XWEnv xwe, XP_Bool deleteAfter );
static GroupState* findGroupByRef( XW_DUtilCtxt* duc, XWEnv xwe,
                                   GroupRef grp, XP_U32* indx );
static void dispGroupStateProc( void* elem, void* dd );
static void postOnGroupChanged( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                                GroupChangeEvent grce );
static void scheduleSaveState( XW_DUtilCtxt* duc, XWEnv xwe );
static void checkDefault( XW_DUtilCtxt* duc, GroupRef* grpp );
static void checkMakeArchive( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef* grpp );
static void storeGroupRef( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GroupRef grp );
static void storeGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps );
static XP_U32 numGames(const GroupState* grps);
static XP_U32 countGroupGames( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps );
static XWArray* makeGroupGamesArray( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps );
static void onCollapsedChange( XW_DUtilCtxt* duc, XWEnv xwe,
                               GroupState* grps, XP_Bool newVal );

static XP_Bool indexAll( XW_DUtilCtxt* duc, XWEnv xwe, XWArray* positions );
static GameEntry* findFor( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr,
                           XP_Bool tryDeleted, XP_Bool* deletedP );
static void addToGroup( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr,
                        GroupRef grp );
static void getDefaultSOES( XP_U16* nSOES, SortOrderElem soes[] );

struct GameMgrState {
    XWArray* list;
    XWArray* deletedList;
    XWArray* pendingGroupEvents;
    XP_U16 nextSaveToken;
    XP_U16 nextGroupID;

    XP_U32 lastMoveTime; /* most recent of any game we have */

    XWArray* groups;
    XP_U8 defaultGrp;    /* the GroupRef of the current default */
    XP_U8 archiveGrp;    /* the GroupRef of the current archive group (may be 0) */

    XP_Bool loaded;
    XP_Bool saveStatePending;
};

static int
sortByGR(const void* dl1, const void* dl2,
         XWEnv XP_UNUSED(xwe), void* XP_UNUSED(closure))
{
    GameEntry* ge1 = (GameEntry*)dl1;
    GameEntry* ge2 = (GameEntry*)dl2;
    // GameRef is 64-bit, not an int!! So simple subtraction won't work.
    int result = 0;
    if ( ge1->gr > ge2->gr ) {
        result = 1;
    } else if ( ge1->gr < ge2->gr ) {
        result = -1;
    }
    return result;
}

static void
loadOnceProc( XW_DUtilCtxt* duc, XWEnv xwe, void* XP_UNUSED(closure),
              TimerKey XP_UNUSED(key), XP_Bool fired )
{
    if ( fired ) {
        loadGamesOnce( duc, xwe );
    }
}

void
gmgr_init( XW_DUtilCtxt* duc, XWEnv xwe )
{
    XP_ASSERT( !duc->gameMgrState );
    GameMgrState* gs = XP_CALLOC( duc->mpool, sizeof(*gs) );
    duc->gameMgrState = gs;
    XWArray* list = arr_make( duc->mpool, sortByGR, NULL );
    gs->list = list;
    gs->deletedList = arr_make( duc->mpool, sortByGR, NULL );
    gs->pendingGroupEvents = arr_make( duc->mpool, NULL, NULL );
    tmr_setIdle( duc, xwe, loadOnceProc, NULL);
}

XP_Bool
gmgr_isGame(GLItemRef ir)
{
    return !(GROUP_BIT & ir);
}

GameRef
gmgr_toGame(GLItemRef ir)
{
    XP_ASSERT( gmgr_isGame(ir) );
    return (GameRef)ir;
}

GroupRef
gmgr_toGroup(GLItemRef ir)
{
    XP_ASSERT( !gmgr_isGame(ir) );
    return (ir & 0xFFFF);
}

GroupRef
gmgr_addGroup( XW_DUtilCtxt* duc, XWEnv xwe, const XP_UCHAR* name )
{
    GroupRef grp;
    /* reusing group IDs is a problem with recycler views, which expect them
       to be refer always to the same object. Right now if I delete a game
       named "Fred" and then create a new one, if the id's the same the View
       won't be updated and "Fred" stays. */
    GameMgrState* gs = duc->gameMgrState;
    for ( ; ; ) {
        grp = ++gs->nextGroupID;
        if ( !findGroupByRef( duc, xwe, grp, NULL ) ) {
            GroupState* grps = addGroup( duc, xwe, grp, name );
            onCollapsedChange( duc, xwe, grps, XP_FALSE );
            break;
        }
    }
    scheduleSaveState( duc, xwe );
    postOnGroupChanged( duc, xwe, grp, GRCE_ADDED );
    return grp;
}

#ifdef XWFEATURE_GAMEREF_CONVERT
typedef struct _FindGrpByNameState {
    const XP_UCHAR* name;
    GroupRef result;
} FindGrpByNameState;

static ForEachAct
findByName( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    ForEachAct result = FEA_OK;
    FindGrpByNameState* fgs = (FindGrpByNameState*)closure;
    GroupState* gs = (GroupState*)elem;
    if ( 0 == XP_STRCMP( fgs->name, gs->name ) ) {
        fgs->result = gs->grp;
        result |= FEA_EXIT;
    }
    return result;
}

GroupRef
gmgr_getGroup( XW_DUtilCtxt* duc, XWEnv xwe, const XP_UCHAR* name )
{
    GameMgrState* gs = duc->gameMgrState;
    FindGrpByNameState fgs = { .name = name, };
    arr_map( gs->groups, xwe, findByName, &fgs );
    return fgs.result;
}

GameRef
gmgr_convertGame( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                  const XP_UCHAR* name, XWStreamCtxt* stream )
{
    GameRef gr = gr_convertGame( duc, xwe, &grp, name, stream );
    if ( !!gr ) {
        postOnGroupChanged( duc, xwe, grp, GRCE_GAME_ADDED );
    }
    return gr;
}

XP_Bool
gmgr_gameExists( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    GameEntry* ge = findFor( duc, xwe, gr, XP_TRUE, NULL );
    return !!ge;
}

GameRef
gmgr_figureGR( XWStreamCtxt* stream )
{
    XP_U8 strVersion = strm_getU8( stream );
    strm_setVersion( stream, strVersion );
    CurGameInfo gi = gi_readFromStream2( stream );
    GameRef gr = formatGR( gi.gameID, gi.deviceRole );
    return gr;
}
#endif

static void
addToGroup( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GroupRef grp )
{
    XP_LOGFF( "(" GR_FMT ", %d)", gr, grp );
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    gr_setGroup( duc, xwe, gr, grp ); /* should this call storeGroupRef */
    if ( !grps->collapsed ) {
        XP_ASSERT( !arr_find(grps->u.games, xwe, (void*)gr, NULL) );
        arr_insert( grps->u.games, xwe, (void*)gr );
    } else {
        ++grps->u.nGames;
    }
    postOnGroupChanged( duc, xwe, grp, GRCE_GAME_ADDED );
    storeGroupRef( duc, xwe, gr, grp );
}

static ForEachAct
removeGR( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    ForEachAct result = FEA_OK;
    GameRef gr1 = (GameRef)elem;
    GameRef gr2 = (GameRef)closure;
    if ( gr1 == gr2 ) {
        result |= FEA_EXIT | FEA_REMOVE;
    }
    return result;
}

void
gmgr_rmFromGroup( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GroupRef grp )
{
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    if ( !!grps ) {
        if ( !grps->collapsed ) {
            arr_map( grps->u.games, xwe, removeGR, (void*)gr );
        } else {
            --grps->u.nGames;
        }
        postOnGroupChanged( duc, xwe, grp, GRCE_GAME_REMOVED );
        storeGroup( duc, xwe, grps );
    } else {
        XP_LOGFF( "group %d not found", grp );
    }
}

void
gmgr_addToGroup( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GroupRef grp )
{
    checkDefault( duc, &grp );
    checkMakeArchive( duc, xwe, &grp );
    addToGroup( duc, xwe, gr, grp );
}

void
gmgr_deleteGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    GameMgrState* gs = duc->gameMgrState;
    if ( gs->defaultGrp != grp ) {
        GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );

        /* Uncollapse so we have the list to iterate over */
        onCollapsedChange( duc, xwe, grps, XP_FALSE );

        XP_U32 len = arr_length( grps->u.games );
        for ( int ii = 0; ii < len; ++ii ) {
            GameRef gr = (GameRef)arr_getNth( grps->u.games, 0 );
            gmgr_deleteGame( duc, xwe, gr );
        }

        arr_remove( gs->groups, xwe, grps );

        if ( grp == gs->archiveGrp ) {
            gs->archiveGrp = 0;
        }

        DeleteData dd = { .duc = duc, .xwe = xwe, };
        dispGroupStateProc( grps, &dd );
        scheduleSaveState( duc, xwe );
        postOnGroupChanged( duc, xwe, grp, GRCE_DELETED );
    }
}

static void
moveGroupBy( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp, int by )
{
    GameMgrState* gs = duc->gameMgrState;
    XP_U32 indx;
    GroupState* grps = findGroupByRef( duc, xwe, grp, &indx );
    XP_U32 newLoc = indx + by;
    if ( 0 <= newLoc && newLoc < arr_length(gs->groups) ) {
        arr_removeAt( gs->groups, xwe, indx );
        arr_insertAt( gs->groups, grps, newLoc );
        scheduleSaveState( duc, xwe );
        postOnGroupChanged( duc, xwe, grp, GRCE_MOVED );
    }
}

void
gmgr_raiseGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    moveGroupBy( duc, xwe, grp, -1 );
}

void
gmgr_lowerGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    moveGroupBy( duc, xwe, grp, 1 );
}

void
gmgr_getGroupName( XW_DUtilCtxt* duc, XWEnv xwe,
                   GroupRef grp, XP_UCHAR buf[], XP_U16 bufLen )
{
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    const XP_UCHAR* name = !!grps ? grps->name : "";
    XP_SNPRINTF( buf, bufLen, "%s", name );
}

void
gmgr_setGroupName( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                   const XP_UCHAR* name )
{
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    XP_SNPRINTF( grps->name, VSIZE(grps->name), "%s", name );
    grps->name[VSIZE(grps->name)-1] = '\0';
    postOnGroupChanged( duc, xwe, grp, GRCE_RENAMED );
}

static void
onCollapsedChange( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps, XP_Bool newVal )
{
    if ( newVal != grps->collapsed ) {
        grps->collapsed = newVal;
        if ( newVal ) {
            arr_destroyp( &grps->u.games );
            grps->u.nGames = countGroupGames( duc, xwe, grps );
        } else {
            grps->u.games = makeGroupGamesArray( duc, xwe, grps );
        }
        GroupChangeEvent grce = newVal ? GRCE_COLLAPSED : GRCE_EXPANDED;
        postOnGroupChanged( duc, xwe, grps->grp, grce );
    }
}

void
gmgr_setGroupCollapsed( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                        XP_Bool collapsed )
{
    checkDefault( duc, &grp );
    checkMakeArchive( duc, xwe, &grp );
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    if ( grps->collapsed != collapsed ) {
        onCollapsedChange( duc, xwe, grps, collapsed );
        scheduleSaveState( duc, xwe );
    }
}

void
gmgr_makeGroupDefault( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    GameMgrState* gs = duc->gameMgrState;
    if ( gs->defaultGrp != grp ) {
        gs->defaultGrp = grp;
        scheduleSaveState( duc, xwe );
    }
    XP_ASSERT( !!findGroupByRef( duc, xwe, grp, NULL ) );
}

GroupRef
gmgr_getDefaultGroup( XW_DUtilCtxt* duc )
{
    return duc->gameMgrState->defaultGrp;
}

GroupRef
gmgr_getArchiveGroup( XW_DUtilCtxt* duc )
{
    GameMgrState* gs = duc->gameMgrState;
    return gs->archiveGrp;
}

void
gmgr_updateLastMoveTime( XW_DUtilCtxt* duc, XWEnv xwe, XP_U32 lastMoveTime )
{
    GameMgrState* gs = duc->gameMgrState;
    if ( gs->lastMoveTime < lastMoveTime ) {
        gs->lastMoveTime = lastMoveTime;
        scheduleSaveState( duc, xwe );
        /* XP_U32 now = dutil_getCurSeconds( duc, xwe ); */
        /* XP_LOGFF( "updated lastMoveTime to %d (%ds ago)", lastMoveTime, */
        /*           now - lastMoveTime ); */
    }
}

void
gmgr_moveGames( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                GameRef games[], XP_U16 nGames )
{
    checkMakeArchive( duc, xwe, &grp );
    XP_LOGFF( "(grp: %d, nGames: %d)", grp, nGames );

    for ( int ii = 0; ii < nGames; ++ii ) {
        GameRef gr = games[ii];
        GroupRef curGroup = gr_getGroup( duc, gr, xwe );
        if ( grp == curGroup ) {
            XP_LOGFF( "game " GR_FMT " already in grp %d", gr, grp );
        } else {
            XP_LOGFF( "moving " GR_FMT " from group %d to %d", gr,
                      curGroup, grp );
            gmgr_rmFromGroup( duc, xwe, gr, curGroup );
            addToGroup( duc, xwe, gr, grp );
        }
    }
    scheduleSaveState( duc, xwe );
}

XP_Bool
gmgr_getGroupCollapsed( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    /* If it's been deleted, don't draw its children? */
    return !!grps? grps->collapsed : XP_TRUE;
}

XP_U32
gmgr_getGroupGamesCount( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    XP_U32 result = !!grps ? numGames(grps) : 0;
    return result;
}

typedef struct _FindGrpState {
    GroupRef grp;
    GroupState* result;
    XP_U16 indx;
} FindGrpState;

static ForEachAct
findByGRP( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    ForEachAct result = FEA_OK;
    GroupState* gs = (GroupState*)elem;
    FindGrpState* fgs = (FindGrpState*)closure;
    if ( gs->grp == fgs->grp ) {
        fgs->result = gs;
        result |= FEA_EXIT;
    } else {
        ++fgs->indx;
    }
    return result;
}

static GroupState*
findGroupByRef( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp, XP_U32* indxp )
{
    GroupState* result = NULL;
    if ( 0 < grp ) {
        GameMgrState* gs = duc->gameMgrState;
        FindGrpState fgs = { .grp = grp, };
        arr_map( gs->groups, xwe, findByGRP, &fgs );
        if ( !!indxp ) {
            *indxp = fgs.indx;
        }
        if ( !fgs.result ) {
            XP_LOGFF( "nothing for group %d", grp );
        }
        // XP_ASSERT( !!fgs.result );
        result = fgs.result;
    }
    return result;
}

/* static GroupState* */
/* findGroupByName( XW_DUtilCtxt* duc, const XP_UCHAR* name ) */
/* { */
/*     XP_USE(duc); */
/*     XP_USE(name); */
/*     return NULL; */
/* } */

static ForEachAct
saveGameProc( void* elem, void* closure, XWEnv xwe )
{
    GameEntry* ge = (GameEntry*)elem;
    DeleteData* dd = (DeleteData*)closure;
    gmgr_saveGame( dd->duc, xwe, ge->gr );
    return FEA_OK;
}

static void
dispGameEntryProc( void* elem, void* closure )
{
    DeleteData* dd = (DeleteData*)closure;
    GameEntry* ge = (GameEntry*)elem;
    gr_freeData( dd->duc, ge->gr, dd->xwe, ge->gd );
    XP_FREE( dd->duc->mpool, ge );
}

static void
dispGroupStateProc( void* elem, void* closure )
{
    GroupState* grps = (GroupState*)elem;
#ifdef MEM_DEBUG
    DeleteData* dd = (DeleteData*)closure;
    MemPoolCtx* mpool = dd->duc->mpool;
#else
    XP_USE(closure);
#endif
    if ( !grps->collapsed ) {
        arr_destroy( grps->u.games );
        grps->u.games = NULL;
    }
    XP_FREE( mpool, elem );
}

static void
freeEntryProc( void* elem, void* XP_UNUSED_DBG(closure) )
{
    XP_FREE( ((XW_DUtilCtxt*)closure)->mpool, elem );
}

void
gmgr_cleanup( XW_DUtilCtxt* duc, XWEnv xwe )
{
    GameMgrState* gs = duc->gameMgrState;
    DeleteData dd = { .duc = duc, .xwe = xwe, };
    arr_map( gs->list, xwe, saveGameProc, &dd );

    storeGroups( duc, xwe, XP_TRUE );

    XWArray* lists[] = { gs->list, gs->deletedList };
    for ( int ii = 0; ii < VSIZE(lists); ++ii ) {
        arr_removeAll( lists[ii], dispGameEntryProc, &dd );
        arr_destroy( lists[ii] );
    }
    arr_removeAll( gs->pendingGroupEvents, freeEntryProc, duc );
    arr_destroy( gs->pendingGroupEvents );

    arr_removeAll( gs->groups, dispGroupStateProc, &dd );
    arr_destroy( gs->groups );

    XP_FREEP( duc->mpool, &gs );
}

static GameEntry*
findFor( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, XP_Bool tryDeleted,
         XP_Bool* deletedP )
{
    GameEntry* result = NULL;
    GameMgrState* gs = duc->gameMgrState;
    XP_U32 indx;
    XP_Bool deleted = XP_FALSE;
    GameEntry dummy = { .gr = gr, };
    if ( arr_find( gs->list, xwe, &dummy, &indx ) ) {
        result = arr_getNth( gs->list, indx );
    } else if ( tryDeleted ) {
        if ( arr_find( gs->deletedList, xwe, &dummy, &indx ) ) {
            deleted = XP_TRUE;
            result = arr_getNth( gs->deletedList, indx );
        }
    }

    if ( result && deletedP ) {
        *deletedP = deleted;
    }

    return result;
}

GameRef
gmgr_getGame( XW_DUtilCtxt* duc, XWEnv xwe, XP_U32 gameID, DeviceRole role )
{
    loadGamesOnce( duc, xwe );

    GameRef gr = formatGR( gameID, role );
    GameEntry* ge = findFor( duc, xwe, gr, XP_FALSE, NULL );
    if ( !ge ) {
        gr = GR_NONE;
    }

    XP_LOGFF( "(gid: %X, role: %d) => " GR_FMT, gameID, role, gr );
    return gr;
}

typedef struct _DictAddState {
    XW_DUtilCtxt* duc;
    const XP_UCHAR* dictName;
    const XP_UCHAR* isoCode;
    const DictionaryCtxt* dict;
} DictAddState;

static ForEachAct
checkNewDict( void* elem, void* closure, XWEnv xwe )
{
    DictAddState* das = (DictAddState*)closure;
    GameEntry* ge = (GameEntry*)elem;
    if ( !!ge->gd ) {
        gr_checkNewDict( das->duc, xwe, ge->gd, das->dict );
    }
    return FEA_OK;
}

/* Any game that's loaded and thinks it's missing this wordlist should be
   notified. */
void
gmgr_onDictAdded( XW_DUtilCtxt* duc, XWEnv xwe, const XP_UCHAR* dictName )
{
    const DictionaryCtxt* dict = dmgr_get( duc, xwe, dictName );
    XP_UCHAR* isoCode = dict->isoCode;
    GameMgrState* gs = duc->gameMgrState;
    DictAddState das = { .duc = duc, .dictName = dictName,
                         .isoCode = isoCode, .dict = dict,
    };
    arr_map( gs->list, xwe, checkNewDict, &das );
    dict_unref( dict, xwe );
}

typedef struct _DictGoneState {
    XW_DUtilCtxt* duc;
    const XP_UCHAR* dictName;
} DictGoneState;

static ForEachAct
checkGoneDict( void* elem, void* closure, XWEnv xwe )
{
    DictGoneState* dgs = (DictGoneState*)closure;
    GameEntry* ge = (GameEntry*)elem;
    if ( !!ge->gd ) {
        gr_checkGoneDict( dgs->duc, xwe, ge->gd, dgs->dictName );
    }
    return FEA_OK;
}

void
gmgr_onDictRemoved( XW_DUtilCtxt* duc, XWEnv xwe, const XP_UCHAR* dictName )
{
    GameMgrState* gs = duc->gameMgrState;
    DictGoneState dgs = { .duc = duc, .dictName = dictName, };
    arr_map( gs->list, xwe, checkGoneDict, &dgs );
}

static void
storeGroupRef( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GroupRef grp )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_GRP );
    XWStreamCtxt* stream = dvc_makeStream( duc );
    strm_putU16( stream, grp );
    dvc_storeStreamP( duc, xwe, ks.keys, &stream );
    XP_LOGFF( "stored group %d for game " GR_FMT, grp, gr );
}

void
storeHostAddr( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, const CommsAddrRec* addr )
{
    LOG_FUNC();

    KeyStore ks;
    mkKeys( gr, &ks, KEY_HOST );

    XWStreamCtxt* stream = dvc_makeStream( duc );
    strm_putU32VL( stream, CUR_STREAM_VERS );
    strm_setVersion( stream, CUR_STREAM_VERS );
    addrToStream( stream, addr );
    dvc_storeStreamP( duc, xwe, ks.keys, &stream );
}

XP_Bool
loadHostAddr( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, CommsAddrRec* addr )
{
    XP_Bool found = XP_FALSE;
    KeyStore ks;
    mkKeys( gr, &ks, KEY_HOST );

    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    if ( !!stream ) {
        XP_U32 version;
        if ( strm_gotU32VL( stream, &version ) ) {
            strm_setVersion( stream, version );
            found = addrFromStream( addr, stream );
        }
    }
    strm_destroyp( &stream );
    return found;
}

XP_U16
gmgr_countGroups(XW_DUtilCtxt* duc, XWEnv XP_UNUSED(xwe))
{
    GameMgrState* gs = duc->gameMgrState;
    return arr_length(gs->groups);
}

GroupRef
gmgr_getNthGroup(XW_DUtilCtxt* duc, XWEnv XP_UNUSED(xwe), XP_U16 indx)
{
    GameMgrState* gs = duc->gameMgrState;
    GroupState* grps = (GroupState*)arr_getNth( gs->groups, indx );
    return grps->grp;
}

XWArray*
gmgr_getPositions( XW_DUtilCtxt* duc, XWEnv xwe )
{
    loadGamesOnce( duc, xwe );

    XWArray* positions = arr_make( duc->mpool, NULL, NULL );
    indexAll( duc, xwe, positions );
    return positions;
}

#ifdef DEBUG
static void
assertNoDupes( SortOrderElem soes[], int nElems )
{
    XP_U32 seen = 0;
    for ( int ii = 0; ii < nElems; ++ii ) {
        int mask = (1 << soes[ii].so);
        XP_ASSERT( 0 == (seen & mask) );
        seen |= mask;
    }
}
#else
# define assertNoDupes(aa, bb)
#endif

void
gmgr_getSortOrder( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                   XP_Bool getDefaults, XP_U16* nActiveP, XP_U16* nTotalP,
                   SortOrderElem soes[] )
{
    /* First write the elems in active use (or the defaults) */
    if ( getDefaults ) {
        getDefaultSOES( nActiveP, soes );
    } else {
        GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );

        for ( int ii = 0; ii < grps->nSOs; ++ii ) {
            soes[ii] = grps->soes[ii];
        }
        *nActiveP = grps->nSOs;
    }

    XP_U32 seen = 0;
    for ( int ii = 0; ii < *nActiveP; ++ii ) {
        seen |= 1 << soes[ii].so;
    }

    /* Now write the elems *not* in active use, i.e. not already written */
    const XP_U16 nTotal = *nTotalP;
    *nTotalP = *nActiveP;
    for ( int ii = 0; ii < SO_NSOS && *nTotalP < nTotal; ++ii ) {
        if ( 0 == (seen & 1<<ii) ) {
            SortOrderElem soe = { .so = (SORT_ORDER)ii, };
            soes[(*nTotalP)++] = soe;
        }
    }
    assertNoDupes( soes, *nTotalP );
}

void
gmgr_setSortOrder( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                   XP_U16 nElems, SortOrderElem soes[] )
{
    XP_LOGFF( "(nElems=%d)", nElems );
    assertNoDupes( soes, nElems );
    GroupState* grps = findGroupByRef( duc, xwe, grp, NULL );
    XP_ASSERT( nElems <= VSIZE(grps->soes) );
    XP_MEMMOVE( grps->soes, soes, nElems * sizeof(soes[0]) );
    grps->nSOs = nElems;

    /* Force a re-sort if the thing is open */
    if ( !grps->collapsed ) {
        gmgr_setGroupCollapsed( duc, xwe, grp, XP_TRUE );
        gmgr_setGroupCollapsed( duc, xwe, grp, XP_FALSE );
    }
    scheduleSaveState( duc, xwe );
}

/* Don't actually delete the game: it's not easy to guarantee no code still
   has a GameRef it might want to use. So "mark" as deleted, allowing gr_
   calls to safely fail.
*/
void
gmgr_deleteGame( XW_DUtilCtxt* duc, XWEnv xwe, const GameRef gr )
{
    XP_LOGFF( "(" GR_FMT ")", gr );
    GameEntry* ge = findFor( duc, xwe, gr, XP_FALSE, NULL );
    if ( !!ge ) {
        // First, create the keys since that requires live gr
        const char* midKeys[] = { KEY_COMMS, KEY_DATA, KEY_GI, KEY_GRP,
                                  KEY_SUM, KEY_LOADING, KEY_CONVERT, KEY_HOST,
        };
        KeyStore ks[VSIZE(midKeys)];
        for ( int ii = 0; ii < VSIZE(midKeys); ++ii ) {
            mkKeys( gr, &ks[ii], midKeys[ii] );
        }

        GameRef grp = gr_getGroup( duc, gr, xwe );
        gmgr_rmFromGroup( duc, xwe, gr, grp );

        GameEntry* ge = findFor( duc, xwe, gr, XP_FALSE, NULL );

        XP_ASSERT( !!ge );          /* here */

        GameMgrState* gs = duc->gameMgrState;
        arr_remove( gs->list, xwe, ge );
        arr_insert( gs->deletedList, xwe, ge );

        // Finally clear the data
        for ( int ii = 0; ii < VSIZE(midKeys); ++ii ) {
            dvc_removeStored( duc, xwe, ks[ii].keys );
        }
        postOnGroupChanged( duc, xwe, grp, GRCE_GAME_REMOVED );
    }
    XP_LOGFF( "(" GR_FMT ") DONE", gr );
}

static void
mkKeys( GameRef gr, KeyStore* ksp, const XP_UCHAR* third )
{
    XP_MEMSET( ksp, 0, sizeof(*ksp) );
    int keyIndx = 0;
    int storeIndx = 0;
    ksp->keys[keyIndx++] = KEY_GAMES;

    ksp->keys[keyIndx++] = &ksp->storage[storeIndx];
    storeIndx += XP_SNPRINTF( &ksp->storage[storeIndx],
                              VSIZE(ksp->storage)-storeIndx,
                              GR_FMT, gr );

    ksp->keys[keyIndx++] = third;

    ++storeIndx;                /* skip null */

    ksp->keys[keyIndx++] = NULL;
}

static GameRef
grFromKey( const XP_UCHAR* key )
{
    XP_LOGFF( "(%s)", key );
    XP_UCHAR buf[256];
    XP_SNPRINTF( buf, VSIZE(buf), "%s", key );
    XP_UCHAR* parts[8] = {0};
    XP_U16 count = VSIZE(parts);
    dvc_parseKey( buf, parts, &count );
    XP_ASSERT( count == 3 );

    GameRef gr;
    sscanf( parts[1], GR_FMT, &gr );
    // XP_LOGFF( "scanned gameRef " GR_FMT " from str %s", gr, parts[1] );
    return gr;
}

XWStreamCtxt*
gmgr_loadGI( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_GI );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    return stream;
}

XWStreamCtxt*
gmgr_loadSum( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_SUM );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    return stream;
}

void
gmgr_storeSum( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, XWStreamCtxt* stream )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_SUM );
    dvc_storeStreamP( duc, xwe, ks.keys, &stream );
}

XWStreamCtxt*
gmgr_loadComms( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_COMMS );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    return stream;
}

XWStreamCtxt*
gmgr_loadConvert( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_CONVERT );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    XP_U8 version;
    if ( !!stream && strm_gotU8( stream, &version ) ) {
        strm_setVersion( stream, version );
    } else {
        strm_destroyp( &stream );
    }
    return stream;
}

void
gmgr_rmConvert( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_CONVERT );
    dvc_removeStored( duc, xwe, ks.keys );
}

XWStreamCtxt*
gmgr_loadData( XW_DUtilCtxt* duc, XWEnv xwe, const GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_DATA );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    return stream;
}

static XP_Bool
isPending( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_LOADING );

    XP_U32 len = 0;
    dvc_loadPtr( duc, xwe, ks.keys, NULL, &len );
    XP_ASSERT( len == 0 || len == 1 );
    XP_Bool result = len == 1;
    return result;
}

XP_Bool
gmgr_loadAborted( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    return isPending( duc, xwe, gr );
}

XP_Bool
gmgr_markLoading( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    XP_Bool success = !isPending( duc, xwe, gr );
    if ( success ) {
        KeyStore ks;
        mkKeys( gr, &ks, KEY_LOADING );
        XP_U8 tmp = 1;
        dvc_storePtr( duc, xwe, ks.keys, &tmp, sizeof(tmp) );
        XP_ASSERT( isPending( duc, xwe, gr ) );
    }
    return success;
}

void
gmgr_markLoaded( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    XP_ASSERT( isPending( duc, xwe, gr ) );

    KeyStore ks;
    mkKeys( gr, &ks, KEY_LOADING );
    dvc_removeStored( duc, xwe, ks.keys );
}

GroupRef
gmgr_loadGroupRef( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    KeyStore ks;
    mkKeys( gr, &ks, KEY_GRP );
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, ks.keys );
    GroupRef grp = 0;
    if ( !!stream ) {
        grp = strm_getU16( stream );
        strm_destroy( stream );
    } else {
        XP_LOGFF( "nothing found for gr " GR_FMT, gr );
    }
    return grp;
}

void
gmgr_saveGI( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    XWStreamCtxt* stream = dvc_makeStream( duc );
    gr_giToStream( duc, gr, xwe, stream );
    KeyStore ks;
    mkKeys( gr, &ks, KEY_GI );
    dvc_storeStreamP( duc, xwe, ks.keys, &stream );
}

void
gmgr_saveStreams( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr,
                  XWStreamCtxt** commsStream, XWStreamCtxt** dataStream,
                  XP_U16 saveToken )
{
    KeyStore ks;
    if ( !!*commsStream ) {
        mkKeys( gr, &ks, KEY_COMMS );
        dvc_storeStreamP( duc, xwe, ks.keys, commsStream );
    }

    mkKeys( gr, &ks, KEY_DATA );
    dvc_storeStreamP( duc, xwe, ks.keys, dataStream );

    gr_saveSucceeded( duc, gr, xwe, saveToken );
}

void
gmgr_saveConvert( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr,
                  XWStreamCtxt* stream )
{
    XWStreamCtxt* toSave = dvc_makeStream( duc );
    strm_putU8( toSave, strm_getVersion(stream) );
    strm_getFromStream( toSave, stream, strm_getSize(stream) );

    KeyStore ks;
    mkKeys( gr, &ks, KEY_CONVERT );
    dvc_storeStreamP( duc, xwe, ks.keys, &toSave );
}

void
gmgr_saveGame( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    XP_Bool deleted;
    GameData* gd = gmgr_getForRef( duc, xwe, gr, &deleted );
    if ( !deleted && !!gd ) {

        gmgr_saveGI(duc, xwe, gr );

        /* This is firing. Why? */
        // XP_ASSERT(gr_getGroup(duc, gr, xwe) == gmgr_loadGroupRef( duc, xwe, gr ));

        if ( gr_haveData( duc, gr, xwe ) ) {
            GameMgrState* gs = duc->gameMgrState;
            XP_U16 saveToken = ++gs->nextSaveToken;
            const CurGameInfo* gi = gr_getGI( duc, gr, xwe );
            XP_Bool haveComms = gi->deviceRole != ROLE_STANDALONE;
            XWStreamCtxt* commsStream = haveComms ? dvc_makeStream( duc ): NULL;
            XWStreamCtxt* stream = dvc_makeStream( duc );
            gr_dataToStream( duc, gr, xwe, commsStream, stream, saveToken );

            gmgr_saveStreams(duc, xwe, gr, &commsStream, &stream, saveToken );
        }
    }
}

static void
insertGr( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GameData* gd )
{
    XP_ASSERT( gr );
#ifdef DEBUG
    XP_U32 gameID = gameIDFromGR( gr );
    XP_LOGFF( "gr: " GR_FMT "; gid: %X", gr, gameID );
#endif
    GameMgrState* gs = duc->gameMgrState;
    /* below leaking when game deleted */
    GameEntry* ge = XP_CALLOC( duc->mpool, sizeof(*ge) );
    XP_LOGFF( "gr: " GR_FMT "; gd: %p", gr, gd );
    ge->gr = gr;
    ge->gd = gd;
    ge->index = -1;
    arr_insert( gs->list, xwe, ge );
}

typedef struct _LoadGamesState {
    XW_DUtilCtxt* duc;
    XWEnv xwe;
} LoadGamesState;

static void
onGotGIKey( const XP_UCHAR* key, void* closure, XWEnv xwe )
{
    XP_LOGFF( "key: %s", key );
    LoadGamesState* lgs = (LoadGamesState*)closure;

    /* Let's just create an emtpy record. Later we'll load what we need */
    GameRef gr = grFromKey( key );
    if ( !findFor( lgs->duc, xwe, gr, XP_TRUE, NULL ) ) {
        gmgr_addGR( lgs->duc, xwe, gr );
    }

    /* XWStreamCtxt* stream = dvc_makeStream( lgs->dutil ); */
    /* dutil_loadStream( lgs->dutil, lgs->xwe, key, stream ); */
    /* // GameRef gr = */
    /* makeFromGIStream( lgs->dutil, lgs->xwe, stream ); */
    /* strm_destroy( stream ); */
    // insertGr( lgs->dutil, gr, NULL );
}

/* A game is awaiting  */
static int
stateCodeFor( const GameSummary* gs )
{
    int result;
    if ( 0 <= gs->turn ) {      /* game's in play */
        result = 1;
    } else if ( gs->gameOver ) {
        result = 2;
    } else {
        result = 0;
    }
    return result;
}

static int
cmpU32( XP_U32 first, XP_U32 second )
{
    int result = 0;
    if ( first < second ) {
        result = -1;
    } else if ( first > second ) {
        result = 1;
    }
    return result;
}

static int
sortOrderSort( const void* dl1, const void* dl2, XWEnv xwe, void* closure )
{
    GroupState* grps = (GroupState*)closure;
    XW_DUtilCtxt* duc = grps->duc;
    SortOrderElem* soes = grps->soes;
    int result = 0;
    if ( dl1 != dl2 ) {         /* identity? short-circuit */
        const CurGameInfo* gi1 = gr_getGI( duc, (GameRef)dl1, xwe );
        const CurGameInfo* gi2 = gr_getGI( duc, (GameRef)dl2, xwe );
        const GameSummary* gs1 = gr_getSummary( duc, (GameRef)dl1, xwe );
        const GameSummary* gs2 = gr_getSummary( duc, (GameRef)dl2, xwe );
        for ( int ii = 0; result == 0 && ii < grps->nSOs; ++ii ) {
            const SortOrderElem* soe = &soes[ii];
            switch ( soe->so ) {
            case SO_HASCHAT:
                result = ((int)gs2->hasChat) - ((int)gs1->hasChat);
                break;
            case SO_GAMENAME:
                if ( !!gi1 && !!gi2 ) {
                    result = dvc_strcmp( duc, xwe, gi1->gameName, gi2->gameName );
                }
                break;
            case SO_CREATED:
                if ( !!gi1 && !!gi2 ) {
                    if ( gi1->created < gi2->created ) {
                        result = -1;
                    } else if ( gi1->created > gi2->created ) {
                        result = 1;
                    }
                }
                break;
            case SO_GAMESTATE: {
                int sc1 = stateCodeFor( gs1 );
                int sc2 = stateCodeFor( gs2 );
                result = sc1 - sc2;
            }
                break;
            case SO_OTHERS_NAMES:
                result = dvc_strcmp( duc, xwe, gs1->opponents, gs2->opponents );
                break;
            case SO_TURNLOCAL:
                /* reverse so local turns sort first  */
                result = ((int)gs2->turnIsLocal) - ((int)gs1->turnIsLocal);
                break;
            case SO_LASTMOVE_TS:
                result = cmpU32( gs1->lastMoveTime, gs2->lastMoveTime );
                break;

            case SO_LANGUAGE:
                if ( !!gi1 && !!gi2 ) {
                    result = dvc_strcmp( duc, xwe, gi1->isoCodeStr, gi2->isoCodeStr );
                }
                break;
#ifdef DEBUG
            case SO_GID:
                if ( !!gi1 && !!gi2 ) {
                    result = cmpU32( gi1->gameID, gi2->gameID );
                }
                break;
#endif

            default:
                XP_LOGFF( "******** so %d not handled ********", soes[ii].so );
                // XP_ASSERT(0);
            }
            if ( soe->inverted ) {
                result *= -1;
            }
        }

        if ( !result ) {
            result = PtrCmpProc( dl1, dl2, xwe, NULL );
        }
    }
    return result;
}

static void
getDefaultSOES( XP_U16* nSOES, SortOrderElem soes[] )
{
    SortOrderElem dflts[] = {
        { SO_LANGUAGE, XP_FALSE },
        { SO_HASCHAT, XP_FALSE },
        { SO_GAMESTATE, XP_FALSE },
        { SO_TURNLOCAL, XP_FALSE },
        { SO_LASTMOVE_TS, XP_FALSE },
    };
    *nSOES = VSIZE(dflts);
    for ( int ii = 0; ii < VSIZE(dflts); ++ii ) {
        soes[ii] = dflts[ii];
    }
}

static GroupState*
addGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp, const XP_UCHAR* name )
{
    GroupState* grps;
    GameMgrState* gs = duc->gameMgrState;
    grps = XP_CALLOC( duc->mpool, sizeof(*grps) );
    grps->grp = grp;
    grps->duc = duc;
    grps->index = -1;
    grps->collapsed = XP_TRUE;
    getDefaultSOES( &grps->nSOs, grps->soes );
    if ( !!name ) {
        XP_SNPRINTF( grps->name, VSIZE(grps->name), "%s", name );
    }

    arr_insert( gs->groups, xwe, grps );
    postOnGroupChanged( duc, xwe, grp, GRCE_ADDED );
    return grps;
}

typedef struct _GetGroupData {
    XW_DUtilCtxt* duc;
    GroupState* grps;
    union {
        XWArray* refs;
        int count;
    } u;
    XP_Bool collapsed;
} GetGroupData;

static void
onGotGroupKey( const XP_UCHAR* key, void* closure, XWEnv xwe )
{
    XP_LOGFF( "(key: %s)", key );
    GetGroupData* ggd = (GetGroupData*)closure;

    GameRef gr = grFromKey( key );
    GroupRef grp = gmgr_loadGroupRef( ggd->duc, xwe, gr );
    XP_LOGFF( "loaded grp %d from key %s (gr: " GR_FMT ")", grp, key, gr );

    XP_LOGFF( "comparing grp %d with %d", grp, ggd->grps->grp );
    if ( grp == ggd->grps->grp ) {
        GameRef gr = grFromKey( key );
        XP_LOGFF( "got a match for group %d: " GR_FMT, grp, gr );

        if ( ggd->collapsed ) {
            ++ggd->u.count;
        } else {
            arr_insert( ggd->u.refs, xwe, (void*)gr );
            XP_LOGFF( "added " GR_FMT " to games array for group %d", gr, grp );
        }
    }
    LOG_RETURN_VOID();
}

static XP_U32
countGroupGames( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps )
{
    LOG_FUNC();
    const XP_UCHAR* keys[] = { KEY_GAMES, "%", KEY_GRP, NULL };
    GetGroupData ggd = { .duc = duc,
                         .collapsed = XP_TRUE,
                         .grps = grps,
    };
    dvc_getKeysLike( duc, xwe, keys, onGotGroupKey, &ggd );
    LOG_RETURNF( "%d", ggd.u.count );
    return ggd.u.count;
}

/* Called whenever the collapsed flag is toggled off. Each game has stored its
   group as a field. We need to check them all and store a gameref for those
   whose group matches this one. */
static XWArray*
makeGroupGamesArray( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps )
{
    LOG_FUNC();
    const XP_UCHAR* keys[] = { KEY_GAMES, "%", KEY_GRP, NULL };
    GetGroupData ggd = {
        .duc = duc,
        .grps = grps,
        .u.refs = arr_make( duc->mpool, sortOrderSort, grps ),
    };
    dvc_getKeysLike( duc, xwe, keys, onGotGroupKey, &ggd );
    XP_LOGFF( "got %d refs", arr_length(ggd.u.refs) );
    return ggd.u.refs;
}

static void
loadGroupData( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp )
{
    XP_LOGFF( "(grp: %d)", grp );
    XP_Bool collapsed;
    GroupState* grps;
    {
        XP_UCHAR buf[8];
        XP_SNPRINTF( buf, VSIZE(buf), "%d", grp );
        const XP_UCHAR* keys[] = { KEY_GROUPS, buf, KEY_SUM, NULL };
        XWStreamCtxt* stream = dvc_loadStream( duc, xwe, keys );
        XP_ASSERT( !!stream );          /* firing on opening Frank's DB */
        if ( !!stream ) {
            XP_UCHAR name[MAX_GROUP_NAME+1];
            stringFromStreamHere( stream, name, VSIZE(name) );
            grps = addGroup( duc, xwe, grp, name );

            collapsed = strm_getU8( stream );
            XP_U32 numGames;
            if ( strm_gotU32VL( stream, &numGames ) ) {
                XP_LOGFF( "dropping numGames: %d", numGames );

                XP_U8 nSOs;
                if ( strm_gotU8( stream, &nSOs ) ) {
                    grps->nSOs = 0;
                    for ( int ii = 0; ii < nSOs; ++ii ) {
                        XP_U8 val;
                        if ( strm_gotU8( stream, &val ) ) {
                            SortOrderElem* soe = &grps->soes[(int)grps->nSOs++];
                            soe->so = val & 0x7F;
                            soe->inverted = 0 != (val & 0x80);
                        } else {
                            XP_LOGFF( "missing data at %d (of %d)", ii, nSOs );
                            XP_ASSERT(0);
                            break;
                        }
                    }
                }
            }

            strm_destroy( stream );

            grps->collapsed = !collapsed; /* so will trigger load of nGames */

            onCollapsedChange( duc, xwe, grps, collapsed );
        }
    }
    LOG_RETURN_VOID();
} /* loadGroupData */

static ForEachAct
enableSortProc( void* elem, void* XP_UNUSED(closure), XWEnv xwe )
{
    GroupState* grps = (GroupState*)elem;
    XP_ASSERT( !grps->collapsed );
    arr_setSort( grps->u.games, xwe, sortOrderSort, grps );
    return FEA_OK;
}

static void
loadGroups( XW_DUtilCtxt* duc, XWEnv xwe, GameMgrState* gs )
{
    LOG_FUNC();
    XP_ASSERT( !gs->groups );
    gs->groups = arr_make(duc->mpool, NULL, NULL );

    const XP_UCHAR* keys[] = { KEY_GROUPS, KEY_IDS, NULL };
    XWStreamCtxt* stream = dvc_loadStream( duc, xwe, keys );
    if ( !!stream ) {
        XP_U32 count = strm_getU32VL( stream );
        XP_LOGFF( "loading %d groups", count );
        for ( int ii = 0; ii < count; ++ii ) {
            XP_U8 gid = strm_getU8( stream );
            XP_ASSERT( 0 < gid );
            loadGroupData( duc, xwe, gid );
        }
        strm_destroy( stream );
    } else {
        GroupRef grp = 1;
        const XP_UCHAR* groupName =
            dutil_getUserString( duc, xwe, STRS_GROUPS_DEFAULT );
        GroupState* grps = addGroup( duc, xwe, grp, groupName );
        onCollapsedChange( duc, xwe, grps, XP_FALSE );

        gmgr_makeGroupDefault( duc, xwe, grp );
    }
}

static void
storeGroup( XW_DUtilCtxt* duc, XWEnv xwe, GroupState* grps )
{
    {
        XWStreamCtxt* stream = dvc_makeStream( duc );
        stringToStream( stream, grps->name );
        strm_putU8( stream, grps->collapsed );
        XP_U32 nGames = numGames( grps );
        strm_putU32VL( stream, nGames ); /* unused; remove?? */

        strm_putU8( stream, grps->nSOs );
        for ( int ii = 0; ii < grps->nSOs; ++ii ) {
            SortOrderElem soe = grps->soes[ii];
            XP_U8 val = soe.so;
            if ( soe.inverted ) {
                val |= 0x80;
            }
            strm_putU8( stream, val );
        }

        XP_UCHAR buf[8];
        XP_SNPRINTF( buf, VSIZE(buf), "%d", grps->grp );
        const XP_UCHAR* keys[] = { KEY_GROUPS, buf, KEY_SUM, NULL };
        dvc_storeStreamP( duc, xwe, keys, &stream );
    }
    XP_LOGFF( "stored group with id %d", grps->grp );
}

typedef struct  _SumStoreState {
    XW_DUtilCtxt* duc;
    XP_Bool deleteAfter;
} SumStoreState;

static ForEachAct
storeGroupProc( void* elem, void* closure, XWEnv xwe )
{
    SumStoreState* sss = (SumStoreState*)closure;
    GroupState* grps = (GroupState*)elem;

    storeGroup( sss->duc, xwe, grps );

    return FEA_OK;
}

static ForEachAct
storeGroupID( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    XWStreamCtxt* stream = (XWStreamCtxt*)closure;
    GroupState* grps = (GroupState*)elem;
    XP_ASSERT( (0xFF & grps->grp) == grps->grp );
    XP_ASSERT( 0 < grps->grp );
    strm_putU8( stream, grps->grp );
    XP_LOGFF( "stored group with id %d", grps->grp );
    return FEA_OK;
}

static void
storeGroups( XW_DUtilCtxt* duc, XWEnv xwe, XP_Bool deleteAfter )
{
    GameMgrState* gs = duc->gameMgrState;

    /* First, let each write its summary data */
    SumStoreState sss = { .duc = duc, .deleteAfter = deleteAfter };
    arr_map( gs->groups, xwe, storeGroupProc, &sss );

    /* Then the array of group IDs */
    XWStreamCtxt* stream = dvc_makeStream( duc );
    strm_putU32VL( stream, arr_length(gs->groups) );
    XP_LOGFF( "storing %d groups", arr_length(gs->groups) );
    arr_map( gs->groups, xwe, storeGroupID, stream );
    const XP_UCHAR* keys[] = { KEY_GROUPS, KEY_IDS, NULL };
    dvc_storeStreamP( duc, xwe, keys, &stream );
}

static void
loadGamesOnce( XW_DUtilCtxt* duc, XWEnv xwe )
{
    GameMgrState* gs = duc->gameMgrState;
    if ( !gs->loaded ) {
        gs->loaded = XP_TRUE;
        {
            const XP_UCHAR* keys[] = { KEY_GAMEMGR, KEY_STATE, NULL };
            XWStreamCtxt* stream = dvc_loadStream( duc, xwe, keys );
            if ( !!stream ) {
                if ( strm_gotU8( stream, &gs->defaultGrp )
                     && strm_gotU8( stream, &gs->archiveGrp )
                     && strm_gotU32( stream, &gs->lastMoveTime ) ) {
                    /* do nothing */
                } else {
                    XP_LOGFF( "not all there" );
                }
            }
            strm_destroyp( &stream );
        }
        
        loadGroups( duc, xwe, gs );
        LoadGamesState lgs = { .duc = duc, .xwe = xwe, };
        const XP_UCHAR* keys[] = { KEY_GAMES, "%", KEY_GI, NULL };
        dvc_getKeysLike( duc, xwe, keys, onGotGIKey, &lgs );

        if ( 0 ) {
            /* enable this after populating the thing */
            arr_map( gs->groups, xwe, enableSortProc, NULL );
        }
    }
}

GameRef
gmgr_newFor( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp, const CurGameInfo* gip,
             const CommsAddrRec* invitee )
{
    XP_ASSERT( !gip->gameID );
    checkDefault( duc, &grp );
    GameRef gr = gr_makeForGI( duc, xwe, &grp, gip, NULL );
    if ( !!gr ) {
        if ( !!invitee ) {
            const CurGameInfo* gi = gr_getGI(duc, gr, xwe);
            CommsAddrRec selfAddr;
            dutil_getSelfAddr( duc, xwe, &selfAddr );
            NetLaunchInfo nli = {};
            nli_init( &nli, gi, &selfAddr, 1, 0 );

            gr_invite( duc, gr, xwe, &nli, invitee, XP_TRUE );
        }
        postOnGroupChanged( duc, xwe, grp, GRCE_GAME_ADDED );
    }
    return gr;
}

void
gmgr_resendAll( XW_DUtilCtxt* duc, XWEnv xwe, CommsConnType filter )
{
    XP_USE( duc );
    XP_USE( xwe );
    XP_USE( filter );
    XP_LOGFF( "(filter=%s) doing nothing", ConnType2Str(filter) );
}

XP_U32
gmgr_getLastNetMoveTime( XW_DUtilCtxt* duc, XWEnv XP_UNUSED(xwe) )
{
    const GameMgrState* gs = duc->gameMgrState;
    XP_U32 result = gs->lastMoveTime;
    /* XP_U32 now = dutil_getCurSeconds( duc, xwe ); */
    /* XP_LOGFF( "result is %d seconds ago", now - result ); */
    return result;
}

void
gmgr_addForInvite( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                   const NetLaunchInfo* nli )
{
    XP_LOGFF( "gid from nli: %X", nli->gameID );
    GameRef gr = gmgr_getGame( duc, xwe, nli->gameID, ROLE_ISGUEST );
    if ( GR_NONE == gr ) {
        XP_LOGFF( "gid from nli: %X; making new game", nli->gameID );
        CurGameInfo gi = nli_makeGI( duc, xwe, nli );
        if ( !gi.created ) {
            gi.created = dutil_getCurSeconds( duc, xwe );
        }

        CommsAddrRec hostAddr = nli_makeAddrRec( nli );

        checkDefault( duc, &grp );
        gr = gr_makeForGI( duc, xwe, &grp, &gi, &hostAddr );
    } else {
        XP_LOGFF( "gid from nli: %X; NOT checking address, so dropping", nli->gameID );
        // gr_checkAddr( duc, xwe, gr, nli );
    }
}

typedef struct _GetGameState {
    XW_DUtilCtxt* duc;
    XWEnv xwe;
    XP_U32 gameID;
    GameRef found;
} GetGameState;

static void
getForGIKey( const XP_UCHAR* key, void* closure, XWEnv XP_UNUSED(xwe) )
{
    GetGameState* ggs = (GetGameState*)closure;
    if ( !ggs->found ) {
        GameRef gr = grFromKey( key );
        XP_U32 gameID = gameIDFromGR( gr );
        if ( gameID == ggs->gameID ) {
            ggs->found = gr;
        }
    }
}

typedef struct _FindGIDState {
    XP_U32 gameID;
    XW_DUtilCtxt* duc;
    GameRef* refs;
    XP_U16 maxRefs;
    XP_U16 nFound;
} FindGIDState;

static ForEachAct
findWithGID( void* elem, void* closure, XWEnv xwe )
{
    ForEachAct result = FEA_OK;
    GameEntry* ge = (GameEntry*)elem;
    FindGIDState* fgrs = (FindGIDState*)closure;
    XP_USE(fgrs);
    GameRef gr = ge->gr;
    if ( gr ) {
        const CurGameInfo* gi = gr_getGI( fgrs->duc, gr, xwe );
        if ( gi->gameID == fgrs->gameID ) {
            XP_ASSERT( fgrs->nFound < fgrs->maxRefs );
            fgrs->refs[fgrs->nFound++] = gr;
        }
    }
    return result;
}

void
gmgr_getForGID( XW_DUtilCtxt* duc, XWEnv xwe, XP_U32 gameID,
                GameRef refs[], XP_U16* nRefs )
{
    loadGamesOnce( duc, xwe );
    /* first check the in-memory array. Everything should be there now. */
    FindGIDState fgs = { .gameID = gameID, .duc = duc,
                         .refs = refs, .maxRefs = *nRefs };
    GameMgrState* gs = duc->gameMgrState;
    arr_map( gs->list, xwe, findWithGID, &fgs );

    if ( 0 == fgs.nFound ) {
        XP_LOGFF( "not found in memory; going after key" );
        GetGameState ggs = { .duc = duc, .xwe = xwe, .gameID = gameID, };
        const XP_UCHAR* keys[] = { KEY_GAMES, KEY_GI, NULL };
        dvc_getKeysLike( duc, xwe, keys, getForGIKey, &ggs );
        if ( ggs.found ) {
            fgs.refs[fgs.nFound++] = ggs.found;
        }
    }
    *nRefs = fgs.nFound;
    XP_LOGFF( "(%X) => " GR_FMT ", count=%d", gameID,
              fgs.nFound? refs[0] : 0, fgs.nFound );
}

GameData*
gmgr_getForRef( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, XP_Bool* deletedP )
{
    loadGamesOnce( duc, xwe );
    XP_Bool deleted = XP_FALSE;
    GameEntry* ge = findFor( duc, xwe, gr, XP_TRUE, &deleted );

    GameData* result = NULL;
    if ( !!ge ) {
        result = ge->gd;
        if ( deletedP ) {
            *deletedP = deleted;
        }
    }
    // XP_LOGFF( "(" GR_FMT ") => %p", gr, result );
    return result;
}

typedef struct _IndexState {
    XW_DUtilCtxt* duc;
    XWArray* positions;
    XP_U16 nextIndex;
    XP_Bool changed;
} IndexState;

static void
upOneIndex( IndexState* is, XWEnv xwe, XP_U16* index, GLItemRef item )
{
    is->changed = is->changed || *index != is->nextIndex;
    *index = is->nextIndex++;
    arr_insert( is->positions, xwe, (void*)item );
}

static ForEachAct
indexGamesProc( void* elem, void* closure, XWEnv xwe )
{
    IndexState* is = (IndexState*)closure;
    GameRef gr = (GameRef)elem;
    GameEntry* ge = findFor( is->duc, xwe, gr, XP_FALSE, NULL );
    XP_ASSERT( !!ge );
    upOneIndex( is, xwe, &ge->index, gr );
    return FEA_OK;
}


static ForEachAct
indexGroupsProc( void* elem, void* closure, XWEnv xwe )
{
    IndexState* is = (IndexState*)closure;
    GroupState* grps = (GroupState*)elem;
    GLItemRef item = grps->grp | GROUP_BIT;
    upOneIndex( is, xwe, &grps->index, item );
    if ( !grps->collapsed ) {
        arr_map( grps->u.games, xwe, indexGamesProc, is );
    }
    return FEA_OK;
}

static XP_Bool
indexAll( XW_DUtilCtxt* duc, XWEnv xwe, XWArray* positions )
{
    LOG_FUNC();
    GameMgrState* gs = duc->gameMgrState;
    IndexState is = {.duc = duc, .positions = positions,};
    XP_LOGFF( "groups: %p", gs->groups );
    arr_map( gs->groups, xwe, indexGroupsProc, &is );
    XP_LOGFF( "done with %d items (changed: %s)", is.nextIndex,
              boolToStr(is.changed) );
    // gs->indexValid = XP_TRUE;
    return is.changed;
}

void
gmgr_setGD( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr, GameData* gd )
{
    XP_ASSERT( gd );

    GameEntry* ge = findFor( duc, xwe, gr, XP_FALSE, NULL );
    if ( !!ge ) {
        XP_ASSERT( !ge->gd );
        ge->gd = gd;
    } else {
        insertGr( duc, xwe, gr, gd );
    }
}

static void
gmgr_addGR( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    insertGr( duc, xwe, gr, NULL );
}

void
gmgr_addGame( XW_DUtilCtxt* duc, XWEnv xwe, GameData* gd, GameRef gr )
{
    XP_LOGFF( "(gr: " GR_FMT ")", gr);

    XP_ASSERT( !gmgr_getForRef( duc, xwe, gr, NULL ) );

    insertGr( duc, xwe, gr, gd );
    gmgr_saveGame( duc, xwe, gr );
}

typedef struct _PostNoSuchGameData {
    XP_U32 gameID;
    CommsAddrRec from;
} PostNoSuchGameData;

static void
postNoSuchGameProc( XW_DUtilCtxt* duc, XWEnv xwe, void* closure,
                    TimerKey XP_UNUSED(key), XP_Bool fired )
{
    if ( fired ) {
        PostNoSuchGameData* pnsgd = (PostNoSuchGameData*)closure;
        dvc_postNoSuchGame( duc, xwe, pnsgd->gameID, &pnsgd->from );
    }
    XP_FREEP( duc->mpool, &closure );
}

static void
postNoSuchGame( XW_DUtilCtxt* duc, XWEnv xwe, XP_U32 gameID, const CommsAddrRec* from )
{
    PostNoSuchGameData* pnsgd = XP_CALLOC(duc->mpool, sizeof(*pnsgd) );
    pnsgd->from = *from;
    pnsgd->gameID = gameID;
    tmr_setIdle( duc, xwe, postNoSuchGameProc, pnsgd );
}

void
gmgr_onMessageReceived( XW_DUtilCtxt* duc, XWEnv xwe, XP_U32 gameID,
                        const CommsAddrRec* from, const XP_U8* msgBuf,
                        XP_U16 msgLen, const MsgCountState* mcs )
{
    GameRef grs[3];
    XP_U16 nRefs = VSIZE(grs);
    gmgr_getForGID( duc, xwe, gameID, grs, &nRefs );
    if ( 0 == nRefs ) {
        postNoSuchGame( duc, xwe, gameID, from );
    } else {
        for ( int ii = 0; ii < nRefs; ++ii ) {
            gr_onMessageReceived( duc, grs[ii], xwe, from, msgBuf, msgLen, mcs );
        }
    }
}

static ForEachAct
clearThumbProc( void* elem, void* XP_UNUSED(closure), XWEnv XP_UNUSED(xwe))
{
    ForEachAct result = FEA_OK;
    GameEntry* ge = (GameEntry*)elem;
    if ( !!ge->gd ) {
        XP_ASSERT( ge->gr );
        gr_clearThumb( ge->gd );
    }
    return result;
}

void
gmgr_clearThumbnails( XW_DUtilCtxt* duc, XWEnv xwe )
{
    GameMgrState* gs = duc->gameMgrState;
    arr_map( gs->list, xwe, clearThumbProc, NULL );
}

static XP_U32
gameIDFromGR( GameRef gr )
{
    XP_ASSERT( gr == (gr & 0x00000003FFFFFFFF));
    return gr & 0x00000000FFFFFFFF;
}

static void
checkMakeArchive( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef* grpp )
{
    if ( GROUP_ARCHIVE == *grpp ) {
        GameMgrState* gs = duc->gameMgrState;
        if ( !gs->archiveGrp ) {
            const XP_UCHAR* groupName =
                dutil_getUserString( duc, xwe, STRS_GROUPS_ARCHIVE );
            GroupRef agroup = gmgr_addGroup( duc, xwe, groupName );
            gs->archiveGrp = agroup;
            scheduleSaveState( duc, xwe );
        }
        *grpp = gs->archiveGrp;
    }
}

static void
checkDefault( XW_DUtilCtxt* duc, GroupRef* grpp )
{
    if ( GROUP_DEFAULT == *grpp ) {
        GameMgrState* gs = duc->gameMgrState;
        *grpp = gs->defaultGrp;
    }
}

typedef struct _GroupEventState {
    GroupRef grp;
    GroupChangeEvents pendingEvents;
} GroupEventState;

typedef struct _FindPGEState {
    GroupRef sought;
    GroupEventState* ges;
} FindPGEState;

static ForEachAct
findPGEProc( void* elem, void* closure, XWEnv XP_UNUSED(xwe))
{
    ForEachAct result = FEA_OK;
    GroupEventState* ges = (GroupEventState*)elem;
    FindPGEState* fps = (FindPGEState*)closure;
    if ( fps->sought == ges->grp ) {
        fps->ges = ges;
        result |= FEA_EXIT;
    }
    return result;
}

static GroupEventState*
getGES( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp, XP_Bool makeMissing )
{
    GameMgrState* gs = duc->gameMgrState;
    XWArray* pendingGroupEvents = gs->pendingGroupEvents;
    FindPGEState findPGEState = { .sought = grp, };
    arr_map( pendingGroupEvents, xwe, findPGEProc, &findPGEState );
    GroupEventState* ges = findPGEState.ges;
    if ( !ges && makeMissing ) {
        ges = XP_CALLOC( duc->mpool, sizeof(*ges) );
        ges->grp = grp;
        arr_insert( pendingGroupEvents, xwe, ges );
    }
    return ges;
}

static void
removeGES( XW_DUtilCtxt* duc, XWEnv xwe, GroupEventState* ges )
{
    GameMgrState* gs = duc->gameMgrState;
    XWArray* pendingGroupEvents = gs->pendingGroupEvents;
    arr_remove( pendingGroupEvents, xwe, ges );
    XP_FREEP( duc->mpool, &ges );
}

static void
sendGroupEventProc( XW_DUtilCtxt* duc, XWEnv xwe, void* closure,
                    TimerKey XP_UNUSED(key), XP_Bool fired )
{
    GroupRef grp = (GroupRef)(long)closure;
    GroupEventState* ges = getGES( duc, xwe, grp, XP_FALSE );
    XP_ASSERT( !!ges );
    if ( fired ) {
        GroupChangeEvents pendingEvents = ges->pendingEvents;
        if ( pendingEvents ) {
            dutil_onGroupChanged( duc, xwe, ges->grp, pendingEvents );
        }
    }
    removeGES( duc, xwe, ges );
}

static void
postOnGroupChanged( XW_DUtilCtxt* duc, XWEnv xwe, GroupRef grp,
                    GroupChangeEvent grce )
{
    GroupEventState* ges = getGES( duc, xwe, grp, XP_TRUE );
    if ( !ges->pendingEvents ) { /* is it already set? */
        tmr_setIdle( duc, xwe, sendGroupEventProc, (void*)(long)grp );
    }
    ges->pendingEvents |= grce;
}

static void
saveGMStateProc( XW_DUtilCtxt* duc, XWEnv xwe, void* XP_UNUSED(closure),
                 TimerKey XP_UNUSED(key), XP_Bool fired )
{
    if ( fired ) {
        GameMgrState* gs = duc->gameMgrState;
        if ( gs->saveStatePending ) {
            gs->saveStatePending = XP_FALSE;
            XWStreamCtxt* stream = dvc_makeStream( duc );
            strm_putU8( stream, gs->defaultGrp );
            strm_putU8( stream, gs->archiveGrp );
            strm_putU32( stream, gs->lastMoveTime );
            const XP_UCHAR* keys[] = { KEY_GAMEMGR, KEY_STATE, NULL };
            dvc_storeStreamP( duc, xwe, keys, &stream );

            storeGroups( duc, xwe, XP_FALSE );
        }
    }
}

static void
scheduleSaveState( XW_DUtilCtxt* duc, XWEnv xwe )
{
    GameMgrState* gs = duc->gameMgrState;
    if ( !gs->saveStatePending ) {
        gs->saveStatePending = XP_TRUE;
        tmr_setIdle( duc, xwe, saveGMStateProc, NULL );
    }
}

static XP_U32
numGames( const GroupState* grps )
{
    XP_ASSERT( grps );
    XP_U32 result = grps->collapsed ? grps->u.nGames : arr_length(grps->u.games);
    return result;
}
