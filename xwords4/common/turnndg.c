/*
 * Copyright 2026 by Eric House (xwords@eehouse.org).  All rights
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


/*
  Need to track, for each game, what level of nudging has been done: 0 means
  none, 1 means 1-day, 2: 2-day, and 3: 3-day. When a turn's made, it's reset
  to 0.

  * When it becomes my turn -- isLocal becomes true -- then I should clear any
  * existing entry and then make an entry for my game, with nn set to
  * NONE. Then look at the existing nudge alarm fire time; if my game would make
  * it sooner -- should pretty much never happen unless there is no timer set
  * -- then set an alarm.
  *
  * When alarm fires, go through all the existing nudge records, and post the
  * appropriate notification for any whose expire time is in the past.
  *
  * About storage: consider whether per-game storage makes more sense. And
  * whether there's any point in storing (to disk) when it's not a game's
  * turn. And whether
 */

#include "turnndg.h"
#include "dbgutil.h"
#include "devicep.h"
#include "gamemgr.h"
#include "timers.h"

#define SUFFIX_NUDGESTATE "nudge_key_dev1"
#define NUDGESTATE_KEY FULL_KEY(SUFFIX_NUDGESTATE)
#define SUFFIX_NUDGES "nudgerecs_key_dev1"
#define NUDGES_KEY FULL_KEY(SUFFIX_NUDGES)

#if 0
#define INTERVAL_SECS 60        /* 1 minute, for testing */
#else
#define INTERVAL_SECS (60 * 60 * 24) /* 24 hours */
#endif

#define NUDGE_ALARM_NAME "nextNudge"

// #define DROP_STATE 1

#define FIRED_COUNT_MAX 3

typedef struct _NudgeRec {
    GameRef gr;
    XP_U32 lastMoveTime;        /* in seconds; 0 if not my turn */
    XP_U16 firedCount;
} NudgeRec;

/* Return 0 if I shouldn't have a nudge timer going. Otherwise return
   INTERVAL*the number of times I've fired already. */
static XP_U32 nextFireTime( const NudgeRec* nr );
static void onNudgeTimerFired( XWEnv xwe, const XP_UCHAR* name,
                               const XP_UCHAR* payload, void* closure );
static void scheduleSave( XW_DUtilCtxt* duc, XWEnv xwe );

struct TurnNudgeState {
    XWArray* nudges;              /* array of NudgeRec elems */
    XP_U32 nextAlarmTime;
    XP_Bool savePending;
};

static int
compByGR( const void* dl1, const void* dl2, XWEnv XP_UNUSED(xwe),
          void* XP_UNUSED(closure) )
{
    int result;
    const NudgeRec* nr1 = (NudgeRec*)dl1;
    const NudgeRec* nr2 = (NudgeRec*)dl2;
    if ( nr1->gr < nr2->gr ) {
        result = -1;
    } else if ( nr1->gr > nr2->gr ) {
        result = 1;
    } else {
        result = 0;
    }
    return result;
}

static XP_U32
nextFireTime( const NudgeRec* nr )
{
    XP_U32 result = 0;
    if ( 0 != nr->lastMoveTime && nr->firedCount < FIRED_COUNT_MAX ) {
        result = nr->lastMoveTime + (INTERVAL_SECS * (nr->firedCount + 1));
        XP_LOGFF( GR_FMT "firedCount=%d, lastMoveTime=%d", nr->gr, nr->firedCount, nr->lastMoveTime );
    }
    // XP_LOGFF( "nudge: nextFireTime() => %d", result );
    return result;
}

#ifndef DROP_STATE
static void
loadState( XW_DUtilCtxt* duc, XWEnv xwe, TurnNudgeState* tnState )
{
    XWStreamCtxt* stream = dvc_makeStream( duc );
    dutil_loadStream( duc, xwe, NUDGESTATE_KEY, stream );
    if ( strm_gotU32( stream, &tnState->nextAlarmTime ) ) {
    }
    strm_destroy( stream );
}
#endif

static void
storeState( XW_DUtilCtxt* duc, XWEnv xwe, TurnNudgeState* tnState )
{
    XWStreamCtxt* stream = dvc_makeStream( duc );
    strm_putU32( stream, tnState->nextAlarmTime );
    dutil_storeStream( duc, xwe, NUDGES_KEY, stream );
    strm_destroy( stream );
}

void
tng_init( XW_DUtilCtxt* duc )
{
    TurnNudgeState* tnState = XP_CALLOC( duc->mpool, sizeof(*tnState) );
    duc->tnState = tnState;
    dvc_setTimerHandler( duc, NUDGE_ALARM_NAME, onNudgeTimerFired, duc );
    // Anything that uses duc, e.g. to load from storage, has to happen
    // later. Hence loadOnce()...
}

static void
elemToStream( XWStreamCtxt* stream, const NudgeRec* nr )
{
    strm_putBytes( stream, &nr->gr, sizeof(nr->gr) );
    strm_putU8( stream, nr->firedCount );
    strm_putU32VL( stream, nr->lastMoveTime );
    /* XP_LOGFF( "wrote gr " GR_FMT, nr->gr ); */
}

#ifndef DROP_STATE
static XP_Bool
elemFromStream( XWStreamCtxt* stream, NudgeRec* nr )
{
    XP_Bool success = 
        strm_gotBytes( stream, &nr->gr, sizeof(nr->gr) );
    if ( success ) {
        XP_U8 tmp;
        success = strm_gotU8( stream, &tmp );
        if ( success ) {
            nr->firedCount = tmp;
            success = strm_gotU32VL( stream, &nr->lastMoveTime );
        }
    }
    /* if ( success ) { */
    /*     XP_LOGFF( "read gr " GR_FMT "; firedCount=%d", */
    /*               nr->gr, nr->firedCount ); */
    /* } */
    return success;
}
#endif

static ForEachAct
saveElemProc( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    XWStreamCtxt* stream = (XWStreamCtxt*)closure;
    elemToStream( stream, (NudgeRec*)elem );
    return FEA_OK;
}

static TurnNudgeState*
loadOnce( XW_DUtilCtxt* duc, XWEnv xwe )
{
    TurnNudgeState* tnState = duc->tnState;
    if ( !tnState->nudges ) {
#ifdef DROP_STATE
        tnState->nudges = arr_make( duc->mpool, compByGR, tnState );
        XP_USE(xwe);
#else
        loadState( duc, xwe, tnState );
        tnState->nudges = arr_make( duc->mpool, compByGR, tnState );
        XWStreamCtxt* stream = dvc_makeStream( duc );
        dutil_loadStream( duc, xwe, NUDGES_KEY, stream );
        for ( ; ; ) {
            NudgeRec tmp = {};
            if ( !elemFromStream( stream, &tmp ) ) {
                break;
            }
            NudgeRec* nr = XP_CALLOC( duc->mpool, sizeof(*nr) ); /* leaked */
            *nr = tmp;
            arr_insert( tnState->nudges, xwe, nr );
        }
        strm_destroy( stream );
#endif
    }
    return tnState;
}

static void
nrDisposeProc( void* elem, void* closure )
{
    XW_DUtilCtxt* duc = (XW_DUtilCtxt*)closure;
    XP_FREE( duc->mpool, elem );
}

void
tng_cleanup( XW_DUtilCtxt* duc, XWEnv XP_UNUSED(xwe) )
{
    TurnNudgeState* tnState = duc->tnState;
    if ( !!tnState ) {
        if ( !!tnState->nudges ) {
            arr_removeAll( tnState->nudges, nrDisposeProc, duc );
            arr_destroy( tnState->nudges );
        }
        XP_FREE( duc->mpool, tnState );
        duc->tnState = NULL;
    }
}

static XP_Bool
setNudgeAlarm( XW_DUtilCtxt* duc, XWEnv xwe, NudgeRec* nr, XP_U32 postTime )
{
    XP_U32 now = dutil_getCurSeconds( duc, xwe );
    XP_Bool fired = now < postTime;
    if ( fired ) {
        XP_U32 fromNow = postTime - now;
        dutil_setAlarm( duc, xwe, fromNow, NUDGE_ALARM_NAME, NULL );
        XP_ASSERT( nr->firedCount < FIRED_COUNT_MAX );
    } else {
        XP_LOGFF( "fire time in the past by %ds", now - postTime );
        XP_ASSERT(0);
    }
    LOG_RETURNF( "%s", boolToStr(fired) );
    return fired;
}

static void
clearNagAlarm( XW_DUtilCtxt* duc, XWEnv xwe )
{
    dutil_clearAlarm( duc, xwe, NUDGE_ALARM_NAME );
}

typedef struct _MinTimeState {
    XP_U32 now;
    XP_U32 nft;
    NudgeRec* nr;
} MinTimeState;

static ForEachAct
findMinTimeProc( void* elem, void* closure, XWEnv XP_UNUSED(xwe) )
{
    NudgeRec* nr = (NudgeRec*)elem;
    MinTimeState* mts = (MinTimeState*)closure;
    XP_U32 nft = nextFireTime( nr );
    if ( 0 != nft && mts->now < nft ) {
        if ( !mts->nr || nft < mts->nr->lastMoveTime ) {
            mts->nr = nr;
            mts->nft = nft;
        }
    }
    return FEA_OK;
}

/* Walk the list, find the soonest non-0 post time, and post an alarm for
   it. */

void
tng_reschedule( XW_DUtilCtxt* duc, XWEnv xwe )
{
    LOG_FUNC();
    TurnNudgeState* tnState = loadOnce( duc, xwe );
    XP_ASSERT( !!tnState->nudges );
    MinTimeState mts = { .now = dutil_getCurSeconds( duc, xwe ), };
    arr_map( tnState->nudges, xwe, findMinTimeProc, &mts );

    if ( 0 != mts.nr ) {
        if ( setNudgeAlarm( duc, xwe, mts.nr, mts.nft ) ) {
            XP_LOGFF( "now: %d; posting %ds in the future", mts.now,
                      mts.nft - mts.now );
        }
        tnState->nextAlarmTime = mts.nft;
        scheduleSave( duc, xwe );
    } else if ( tnState->nextAlarmTime ) {
        XP_LOGFF( "no post time found" );
        clearNagAlarm( duc, xwe );
        tnState->nextAlarmTime = 0;
        scheduleSave( duc, xwe );
    }
}

static NudgeRec*
findFor( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr )
{
    NudgeRec* result;
    TurnNudgeState* tnState = loadOnce( duc, xwe );
    NudgeRec target = { .gr = gr, };
    XP_U32 loc;
    if ( arr_find( tnState->nudges, xwe, &target, &loc ) ) {
        result = arr_getNth( tnState->nudges, loc );
    } else {
        result = NULL;
    }
    return result;
}

void
tng_update( XW_DUtilCtxt* duc, XWEnv xwe, GameRef gr,
            const GameSummary* sum )
{
    XP_Bool changed = XP_FALSE;
    TurnNudgeState* tnState = loadOnce( duc, xwe );
    XP_U32 now = dutil_getCurSeconds( duc, xwe );
    XP_LOGFF( GR_FMT ", local: %s; age: %ds", gr,
              boolToStr(sum->turnIsLocal),
              now - sum->lastMoveTime );

    NudgeRec* nr = findFor( duc, xwe, gr );
    if ( !!nr ) {
        XP_ASSERT( gr == nr->gr );
    } else {
        nr = XP_CALLOC( duc->mpool, sizeof(*nr) );
        nr->gr = gr;
        arr_insert( tnState->nudges, xwe, nr );
        changed = XP_TRUE;
    }

    if ( sum->turnIsLocal ) {
        if ( nr->lastMoveTime != sum->lastMoveTime ) {
            XP_LOGFF( "updating lastMoveTime for " GR_FMT "; %d -> %d",
                      nr->gr, nr->lastMoveTime, sum->lastMoveTime );
            nr->lastMoveTime = sum->lastMoveTime;
            nr->firedCount = 0;
            changed = XP_TRUE;
        }
    } else if ( 0 != nr->lastMoveTime ) {
        changed = XP_TRUE;
        nr->lastMoveTime = 0;
    }

    if ( changed ) {
        tng_reschedule( duc, xwe );
        scheduleSave( duc, xwe );
    }
}

static ForEachAct
fireOneIf( void* elem, void* closure, XWEnv xwe )
{
    ForEachAct result = FEA_OK;
    XW_DUtilCtxt* duc = (XW_DUtilCtxt*)closure;
    NudgeRec* nr = (NudgeRec*)elem;
    GameRef gr = nr->gr;
    if ( !gmgr_gameExists( duc, xwe, gr ) ) {
        XP_FREE( duc->mpool, nr );
        result = FEA_REMOVE;
    } else if ( nr->lastMoveTime ) {
        XP_U32 now = dutil_getCurSeconds( duc, xwe );
        XP_U32 nft = nextFireTime( nr );
        if ( nft < now ) {
            XP_S16 curTurn = gr_getCurrentTurn( duc, gr, xwe, NULL );
            if ( 0 <= curTurn ) {
                const CurGameInfo* gi = gr_getGI( duc, gr, xwe );
                int prevTurn = (curTurn + gi->nPlayers - 1) % gi->nPlayers;
                const XP_UCHAR* prevPlayer = gi->players[prevTurn].name;
                XP_Bool isLast = FIRED_COUNT_MAX == ++nr->firedCount;
                XP_LOGFF( "firedCount: %d; isLast: %s (prevPlayer=%s)",
                          nr->firedCount, boolToStr(isLast), prevPlayer );
                dutil_notifyUserNudge( duc, xwe, gr, prevPlayer,
                                       now - nr->lastMoveTime, isLast );
            }
        }
    }
    return result;
}

static void
fireElapsedIdle( XW_DUtilCtxt* duc, XWEnv xwe, void* XP_UNUSED(closure),
                 TimerKey XP_UNUSED(key), XP_Bool fired )
{
    if ( fired ) {
        TurnNudgeState* tnState = loadOnce( duc, xwe );
        arr_map( tnState->nudges, xwe, fireOneIf, duc );
        tng_reschedule( duc, xwe );
        scheduleSave( duc, xwe );
    }
}

/* Called by dvc_onAlarmFired when one of ours fires. */
static void
onNudgeTimerFired( XWEnv xwe, const XP_UCHAR* name,
                   const XP_UCHAR* XP_UNUSED(payload),
                   void* closure )
{
    /* I don't need the payload here because all I'm doing is firing any
       "timer" that's elapsed. */
    XP_ASSERT( 0 == XP_STRCMP(name, NUDGE_ALARM_NAME) );
    XW_DUtilCtxt* duc = (XW_DUtilCtxt*)closure;
    tmr_setIdle( duc, xwe, fireElapsedIdle, NULL );
}

static void
saveProc( XW_DUtilCtxt* duc, XWEnv xwe, void* XP_UNUSED(closure),
          TimerKey XP_UNUSED(key), XP_Bool fired )
{
    if ( fired ) {
        TurnNudgeState* tnState = loadOnce( duc, xwe );
        if ( tnState->savePending ) {
            tnState->savePending = XP_FALSE;
            storeState( duc, xwe, tnState );

            XWStreamCtxt* stream = dvc_makeStream( duc );
            arr_map( tnState->nudges, xwe, saveElemProc, stream );
            dutil_storeStream( duc, xwe, NUDGES_KEY, stream );
            strm_destroy( stream );
        }
    }
}

static void
scheduleSave( XW_DUtilCtxt* duc, XWEnv xwe )
{
    TurnNudgeState* tnState = loadOnce( duc, xwe );
    if ( !tnState->savePending ) {
        tnState->savePending = XP_TRUE;
        tmr_setIdle( duc, xwe, saveProc, NULL );
    }
}
