/* 
 * Copyright 2000-2020 by Eric House (xwords@eehouse.org).  All rights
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
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdarg.h>
#include <sys/time.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>              /* BAD: use glib to support utf8 */
#if defined DEBUG && defined LINUX_BACKTRACE
# include <execinfo.h>          /* for backtrace */
#endif
#ifdef HAVE_BACKTRACE
# include <backtrace.h>
#endif

#include "movestak.h"
#include "linuxutl.h"
#include "main.h"
#include "linuxdict.h"
#include "linuxmain.h"
#include "LocalizedStrIncludes.h"

#ifdef DEBUG

static FILE* s_logfile = NULL;

void
enableFileLogging()
{
    if ( !s_logfile ) {
        gchar path[PATH_MAX];
        const char* tmpdir = get_tmp_dir();
        snprintf( path, sizeof(path), "%s/xwlog_for_%d", tmpdir, getpid() );
        XP_LOGFF( "soon logging to %s", path );
        int fd = open( path, O_WRONLY | O_CREAT | O_APPEND, 0644 );
        FILE* logfile = fdopen( fd, "a" );
        XP_ASSERT( !!logfile );
        s_logfile = logfile;
    }
}

static FILE*
logfile()
{
    return !!s_logfile ? s_logfile : stderr;
}

static void
debugf( const char* format, va_list ap )
{
    struct timespec tp = {};
    int res = clock_gettime( CLOCK_REALTIME, &tp );
    if ( 0 == res ) {
        struct tm* timp = localtime( &tp.tv_sec );

        gchar* prefix = g_strdup_printf("<%d:%lx> %.2d:%.2d:%.2d:%03ld",
                                        getpid(), pthread_self(), timp->tm_hour,
                                        timp->tm_min, timp->tm_sec, tp.tv_nsec / 1000000 );
        gchar* body = g_strdup_vprintf( format, ap );
        FILE* logfil = logfile();
        fprintf( logfil, "%s %s\n", prefix, body );
        fflush( logfil );

        g_free(prefix);
        g_free(body);
    }
}

void 
linux_debugf( const char* format, ... )
{
    va_list ap;
    va_start(ap, format);
    debugf( format, ap );
    va_end( ap );
}

void
linux_gid_debugff( XP_U32 gid, const char* func, const char* file, int line,
                   const char* fmt, ...)
{
    gchar* header = g_strdup_printf( "<%08X> %s:%d:%s(): %s", gid, file, line, func, fmt );

    va_list ap;
    va_start( ap, fmt );
    debugf( header, ap );
    va_end( ap );
    g_free( header );
}

void
linux_debugff( const char* func, const char* file, int line,
               const char* fmt, ...)
{
    gchar* header = g_strdup_printf( "%s:%d:%s(): %s", file, line,
                                     func, fmt );

    va_list ap;
    va_start( ap, fmt );
    debugf( header, ap );
    va_end( ap );
    g_free( header );
}

# ifdef HAVE_BACKTRACE
static struct backtrace_state* sState = NULL;

static void
errorProc( void* XP_UNUSED(data), const char *msg, int errnum )
{
    fprintf(stderr, "libbacktrace error: %s (errno: %d)\n", msg, errnum);
}

void
btr_init( const char* argv0 )
{
    sState = backtrace_create_state( argv0, 1, errorProc, NULL );
}

typedef struct _BTState {
    const char* msg;
    int counter;
} BTState;

static int
onLineProc( void* data, uintptr_t XP_UNUSED(pc),
            const char* filename, int lineno, const char* func )
{
    BTState* bts = (BTState*)data;
    if ( !func ) {
        func = "???";
    }
    XP_LOGF("[%.2d] %s() at %s:%d (%s)", bts->counter, func,
            filename ? filename : "???", lineno, bts->msg );
    ++bts->counter;
    /* 0 means keep going, but anything but 0 or 1 will crash the library */
    return 0 == strcmp("main", func) ? 1 : 0;
}

void
linux_backtrace( const char* fmt, ... )
{
    XP_ASSERT( !!sState );

    va_list ap;
    va_start( ap, fmt );
    char buf[64];
    int len = vsnprintf( buf, sizeof(buf), fmt, ap );
    XP_ASSERT( len < sizeof(buf) );
    va_end( ap );

    BTState bts = { .msg = buf, };
    backtrace_full( sState, 1 /*skip this func*/, onLineProc, errorProc, &bts );
}
# endif
#endif

#ifndef MEM_DEBUG
void
linux_freep( void** ptrp )
{
    if ( !!*ptrp ) {
        free( *ptrp );
        *ptrp = NULL;
    }
}
#endif

typedef struct _LinUtilCtxt {
    XW_UtilCtxt super;
} LinUtilCtxt;

static void
linux_util_destroy( XW_UtilCtxt* uc, XWEnv xwe)
{
#ifdef MEM_DEBUG
    MemPoolCtx* mpool = uc->_mpool;
#endif

    XP_FREE( mpool, uc->vtable );
    util_super_cleanup( uc, xwe );
    XP_FREE( mpool, uc );
    mpool_destroy( mpool );
}

XW_UtilCtxt*
linux_util_make( XW_DUtilCtxt* dutil, const CurGameInfo* gi, GameRef gr )
{
    XP_ASSERT( !!gi );
#ifdef MEM_DEBUG
    XP_UCHAR tag[64];
    sprintf( tag, "%s() for gr %lX", __func__, gr );
    MemPoolCtx* mpool = mpool_make(tag);
#endif
    LinUtilCtxt* lutil = XP_CALLOC( mpool, sizeof(*lutil) );
    XP_LOGFF( "util %p made mpool %p", lutil, mpool );
    XW_UtilCtxt* super = &lutil->super;

    super->vtable = XP_CALLOC( mpool, sizeof(*super->vtable) );
    util_super_init( MPPARM(mpool) super, gi, dutil, gr, linux_util_destroy );

    return super;
}

CommonAppGlobals*
getCag( const XW_UtilCtxt* util )
{
    XW_DUtilCtxt* dutil = util_getDevUtilCtxt( util );
    LaunchParams* params = dutil->closure;
    return params->cag;
}

const XP_UCHAR*
linux_getErrString( UtilErrID id, XP_Bool* silent )
{
    *silent = XP_FALSE;
    const char* message = NULL;

    switch( (int)id ) {
    case ERR_TILES_NOT_IN_LINE:
        message = "All tiles played must be in a line.";
        break;
    case ERR_NO_EMPTIES_IN_TURN:
        message = "Empty squares cannot separate tiles played.";
        break;

    case ERR_TOO_FEW_TILES_LEFT_TO_TRADE:
        message = "Too few tiles left to trade.";
        break;

    case ERR_TWO_TILES_FIRST_MOVE:
        message = "Must play two or more pieces on the first move.";
        break;
    case ERR_TILES_MUST_CONTACT:
        message = "New pieces must contact others already in place (or "
            "the middle square on the first move).";
        break;
    case ERR_NOT_YOUR_TURN:
        message = "You can't do that; it's not your turn!";
        break;
    case ERR_NO_PEEK_ROBOT_TILES:
        message = "No peeking at the robot's tiles!";
        break;

    case ERR_NO_PEEK_REMOTE_TILES:
        message = "No peeking at remote players' tiles!";
        break;
    case ERR_REG_UNEXPECTED_USER:
        message = "Refused attempt to register unexpected user[s].";
        break;
    case ERR_SERVER_DICT_WINS:
        message = "Conflict between Host and Guest dictionaries; Host wins.";
        XP_WARNF( "GTK may have problems here." );
        break;
    case ERR_REG_SERVER_SANS_REMOTE:
        message = "At least one player must be marked remote for a game "
            "started as Host.";
        break;

    case ERR_NO_EMPTY_TRADE:
        message = "No tiles selected; trade cancelled.";
        break;

    case ERR_TOO_MANY_TRADE:
        message = "More tiles selected than remain in pool.";
        break;

    case ERR_NO_HINT_FOUND:
        message = "Unable to suggest any moves.";
        break;

    case ERR_CANT_UNDO_TILEASSIGN:
        message = "Tile assignment can't be undone.";
        break;

    case ERR_CANT_HINT_WHILE_DISABLED:
        message = "The hint feature is disabled for this game.  Enable "
            "it for a new game using the Preferences dialog.";
        break;

/*     case INFO_REMOTE_CONNECTED: */
/*         message = "Another device has joined the game"; */
/*         break; */
#ifdef XWFEATURE_RELAY
    case ERR_RELAY_BASE + XWRELAY_ERROR_LOST_OTHER:
        *silent = XP_TRUE;
        message = "XWRELAY_ERROR_LOST_OTHER";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_TIMEOUT:
        message = "The relay timed you out; other players "
            "have left or never showed up.";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_HEART_YOU:
        message = "You were disconnected from relay because it didn't "
            "hear from you in too long.";
        break;
    case ERR_RELAY_BASE + XWRELAY_ERROR_HEART_OTHER:
/*         *silent = XP_TRUE; */
        message = "The relay has lost contact with a device in this game.";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_OLDFLAGS:
        message = "You need to upgrade your copy of Crosswords.";
        break;
        
    case ERR_RELAY_BASE + XWRELAY_ERROR_SHUTDOWN:
        message = "Relay disconnected you to shut down (and probably reboot).";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_BADPROTO:
        message = "XWRELAY_ERROR_BADPROTO";
        break;
    case ERR_RELAY_BASE + XWRELAY_ERROR_RELAYBUSY:
        message = "XWRELAY_ERROR_RELAYBUSY";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_OTHER_DISCON:
        *silent = XP_TRUE;      /* happens all the time, and shouldn't matter */
        message = "XWRELAY_ERROR_OTHER_DISCON";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_NO_ROOM:
        message = "No such room.  Has the host connected yet to reserve it?";
        break;
    case ERR_RELAY_BASE + XWRELAY_ERROR_DUP_ROOM:
        message = "That room is reserved by another host.  Rename your room, "
            "become a guest, or try again in a few minutes.";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_TOO_MANY:
        message = "You tried to supply more players than the host expected.";
        break;

    case ERR_RELAY_BASE + XWRELAY_ERROR_DELETED:
        message = "Game deleted .";
        break;
    case ERR_RELAY_BASE + XWRELAY_ERROR_NORECONN:
        message = "Cannot reconnect.";
        break;
    case ERR_RELAY_BASE + XWRELAY_ERROR_DEADGAME:
        message = "Game is listed as dead on relay.";
        break;
#endif
    default:
        XP_LOGF( "no code for error: %d", id );
        message = "<unrecognized error code reported>";
    }

    return (XP_UCHAR*)message;
} /* linux_getErrString */

void
formatLMI( const LastMoveInfo* lmi, XP_UCHAR* buf, XP_U16 len )
{
    const XP_Bool inDuplicateMode = lmi->inDuplicateMode;
    const XP_UCHAR* name = inDuplicateMode ? "all" : lmi->names[0];
    switch( lmi->moveType ) {
    case ASSIGN_TYPE:
        XP_SNPRINTF( buf, len, "Tiles assigned to %s", name );
        break;
    case MOVE_TYPE:
        if ( 0 == lmi->nTiles ) {
            XP_SNPRINTF( buf, len, "%s passed", name );
        } else if ( !inDuplicateMode || 1 == lmi->nWinners  ) {
            XP_SNPRINTF( buf, len, "%s played %s for %d points", lmi->names[0],
                         lmi->word, lmi->score );
        } else {
            XP_SNPRINTF( buf, len, "%d players tied for %d points. %s was played",
                         lmi->nWinners, lmi->score, lmi->word );
        }
        break;
    case TRADE_TYPE:
        if ( inDuplicateMode ) {
            XP_SNPRINTF( buf, len, "%d tiles were exchanged", lmi->nTiles );
        } else {
            XP_SNPRINTF( buf, len, "%s traded %d tiles", name, lmi->nTiles );
        }
        break;
    case PHONY_TYPE:
        XP_ASSERT( !inDuplicateMode );
        XP_SNPRINTF( buf, len, "%s lost a turn", name );
        break;
    default:
        XP_ASSERT(0);
        break;
    }
}

void
formatConfirmTrade( CommonGlobals* cGlobals, const XP_UCHAR** tiles,
                    XP_U16 nTiles )
{
    int offset = 0;
    char tileBuf[128];
    int ii;

    XP_ASSERT( nTiles > 0 );
    for ( ii = 0; ii < nTiles; ++ii ) {
        offset += snprintf( &tileBuf[offset], sizeof(tileBuf) - offset, 
                            "%s, ", tiles[ii] );
        XP_ASSERT( offset < sizeof(tileBuf) );
    }
    tileBuf[offset-2] = '\0';

    snprintf( cGlobals->question, VSIZE(cGlobals->question),
              "Are you sure you want to trade the selected tiles (%s)?",
              tileBuf );
}

#if 0
typedef struct _MsgRec {
    XP_U8* msg;
    XP_U16 msglen;
} MsgRec;

void
initNoConnStorage( CommonGlobals* cGlobals )
{
    XP_ASSERT( NULL == cGlobals->noConnMsgs );
    cGlobals->noConnMsgs = g_hash_table_new( g_str_hash, g_str_equal );
}

XP_Bool
storeNoConnMsg( CommonGlobals* cGlobals, const XP_U8* msg, XP_U16 msglen, 
                const XP_UCHAR* relayID )
{
    XP_ASSERT( 0 < msglen );
    XP_Bool inUse = NULL != cGlobals->noConnMsgs;
    if ( inUse ) {
        GSList* list = g_hash_table_lookup( cGlobals->noConnMsgs, relayID );
        gboolean missing = NULL == list;

        MsgRec* msgrec = g_malloc( sizeof(*msgrec) );
        msgrec->msg = g_malloc( msglen );
        XP_MEMCPY( msgrec->msg, msg, msglen );
        msgrec->msglen = msglen;
        list = g_slist_append( list, msgrec );
        if ( missing ) {
            gchar* key = g_strdup( relayID ); /* will leak */
            g_hash_table_insert( cGlobals->noConnMsgs, key, list );
        }
    }
    return inUse;
}

void
writeNoConnMsgs( CommonGlobals* cGlobals, int fd )
{
    GHashTable* hash = cGlobals->noConnMsgs;
    GList* keys = g_hash_table_get_keys( hash );
    GList* iter;
    for ( iter = keys; !!iter; iter = iter->next ) {
        XP_UCHAR* relayID = (XP_UCHAR*)iter->data;
        GSList* list = (GSList*)g_hash_table_lookup( hash, relayID );
        guint nMsgs = g_slist_length( list );
        XP_ASSERT( 0 < nMsgs );

        XWStreamCtxt* stream = mem_strm_make_raw( MPPARM(cGlobals->util->mpool)
                                                  cGlobals->params->vtMgr );
        strm_putU16( stream, 1 ); /* number of relayIDs */
        strm_catString( stream, relayID );
        strm_putU8( stream, '\n' );
        strm_putU16( stream, nMsgs );

        int ii;
        for ( ii = 0; ii < nMsgs; ++ii ) {
            MsgRec* rec = g_slist_nth_data( list, ii );
            strm_putU16( stream, rec->msglen );
            strm_putBytes( stream, rec->msg, rec->msglen );

            g_free( rec->msg );
            g_free( rec );
        }
        g_slist_free( list );

        XP_U16 siz = strm_getSize( stream );
        /* XP_U8 buf[siz]; */
        /* strm_getBytes( stream, buf, siz ); */
        XP_U16 tmp = XP_HTONS( siz );
#ifdef DEBUG
        ssize_t nwritten = 
#endif
            write( fd, &tmp, sizeof(tmp) );
        XP_ASSERT( nwritten == sizeof(tmp) );
#ifdef DEBUG
        nwritten = 
#endif
            write( fd, strm_getPtr( stream ), siz );
        XP_ASSERT( nwritten == siz );
        strm_destroy( stream );
    }
    g_list_free( keys );
    g_hash_table_unref( hash );
    cGlobals->noConnMsgs = NULL;
} /* writeNoConnMsgs */
#endif

void
formatTimerText( gchar* buf, int bufLen, int secondsLeft )
{
    if ( secondsLeft < 0 ) {
        *buf++ = '-';
        --bufLen;
        secondsLeft *= -1;
    }

    int minutes = secondsLeft / 60;
    int seconds = secondsLeft % 60;
    XP_SNPRINTF( buf, bufLen, "% 1d:%02d", minutes, seconds );
}

void
formatSeconds( int unixSeconds, gchar* buf, int bufLen )
{
    GDateTime* timeval = g_date_time_new_from_unix_local( unixSeconds );
    gchar* str = g_date_time_format( timeval, "%c" );
    int len = strlen( str );
    if ( len < bufLen ) {
        XP_MEMCPY( buf, str, len + 1 );
    }
    g_date_time_unref( timeval );
    g_free( str );
}

gchar*
nameForSO( SORT_ORDER so )
{
    gchar* result = NULL;
    switch ( so ) {
    case SO_TURNLOCAL: result = "TURNLOCAL"; break;
    case SO_CREATED: result = "CREATED"; break;
    case SO_LASTMOVE: result = "LAST MOVE"; break;
    case SO_LASTMOVE_TS: result = "LAST MOVE TS"; break;
    case SO_OTHERS_NAMES: result = "OTHER NAMES"; break;
    case SO_GAMENAME: result = "NAME"; break;
    case SO_CREATED_TS: result = "CREATED TS"; break;
    case SO_GAMESTATE: result = "GAME STATE"; break;
    case SO_HASCHAT: result = "HAS CHAT"; break;
    case SO_LANGUAGE: result = "LANGUAGE"; break;
#ifdef DEBUG
    case SO_GID: result = "GAMEID"; break;
#endif
    default:
        XP_ASSERT(0);
    }
    return result;
}

const char*
get_tmp_dir()
{
    // 1. Check TMPDIR (The POSIX standard)
    const char* out = getenv("TMPDIR");

    // 2. Check P_tmpdir (Defined in stdio.h)
    // On many systems this is "/tmp", but it can vary by platform.
#ifdef P_tmpdir
    if ( !out) {
        out = P_tmpdir;
    }
#endif

    // 3. Final Hardcoded Fallback
    if ( !out ) {
        out ="/tmp";
    }
    return out;
}

GSocketService*
addService( const char* path, bool abstract,
            void (*proc)(void), void* closure )
{
    LOG_FUNC();
    XP_ASSERT( !!proc );
    GSocketService* service = NULL;
    if ( !!path ) {
        service = g_socket_service_new();

        struct sockaddr_un addr = {};
        addr.sun_family = AF_UNIX;
        strncpy( addr.sun_path, path, sizeof(addr.sun_path) - 1);
        GSocketAddress* gsaddr = abstract
            ? g_unix_socket_address_new_with_type
            (path, -1, G_UNIX_SOCKET_ADDRESS_ABSTRACT )
            : g_socket_address_new_from_native (&addr, sizeof(addr) );

        GError* error = NULL;
        if ( g_socket_listener_add_address( (GSocketListener*)service, gsaddr,
                                            G_SOCKET_TYPE_STREAM,
                                            G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
                                            &error ) ) {
            g_signal_connect( service, "incoming", G_CALLBACK(proc), closure );

        } else if ( g_error_matches( error, G_IO_ERROR, G_IO_ERROR_ADDRESS_IN_USE) ) {
            XP_LOGFF( "path %s already in use!!!", path );
            g_object_unref( service );
            service = NULL;
        } else {
            XP_LOGFF( "g_socket_listener_add_address() failed: code: %d; message: %s",
                      error->code, error->message );
            XP_ASSERT(0);
        }
        g_error_free( error );
        g_object_unref( gsaddr );
    } else {
        XP_LOGFF( "path not set" );
    }
    LOG_RETURNF( "%p", service );
    return service;
}

#ifdef TEXT_MODEL
/* This is broken for UTF-8, even Spanish */
void
linux_lowerstr( XP_UCHAR* str )
{
    while ( *str ) {
        *str = tolower( *str );
        ++str;
    }
}
#endif
