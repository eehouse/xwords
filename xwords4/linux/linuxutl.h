/* 
 * Copyright 2000 - 2011 by Eric House (xwords@eehouse.org).  All rights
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


#ifndef _LINUXUTL_H_
#define _LINUXUTL_H_

#include "gamemgr.h"

#include "xptypes.h"
#include "dictnry.h"
#include "model.h"
#include "util.h"
#include "main.h"

#ifdef DEBUG
void linux_debugf(const char*, ...)
    __attribute__ ((format (printf, 1, 2)));
#endif


XW_UtilCtxt* linux_util_make( XW_DUtilCtxt* dutil, const CurGameInfo* gi,
                              GameRef gr );
const XP_UCHAR* linux_getErrString( UtilErrID id, XP_Bool* silent );

void formatConfirmTrade( CommonGlobals* cGlobals, const XP_UCHAR** tiles,
                         XP_U16 nTiles );
void enableFileLogging();
void formatLMI( const LastMoveInfo* lmi, XP_UCHAR* buf, XP_U16 len );

void initNoConnStorage( CommonGlobals* cGlobals );
XP_Bool storeNoConnMsg( CommonGlobals* cGlobals, const XP_U8* msg, XP_U16 len,
                        const XP_UCHAR* relayID );
void writeNoConnMsgs( CommonGlobals* cGlobals, int fd );

#ifdef STREAM_VERS_BIGBOARD
void setSquareBonuses( const CommonGlobals* cGlobals );
#else
# define setSquareBonuses( cg )
#endif

XP_U32 linux_getCurSeconds();

void formatTimerText( gchar* buf, int bufLen, int secondsLeft );

void formatSeconds( int unixSeconds, gchar* buf, int bufLen );

const char* get_tmp_dir();

gchar* nameForSO( SORT_ORDER so );

# if defined DEBUG && defined HAVE_BACKTRACE
void btr_init( const char* argv0 );
# else
#  define btr_init(...)
# endif

GSocketService* addService( const char* path, bool abstract,
                            void (*proc)(void), void* closure );

#endif
