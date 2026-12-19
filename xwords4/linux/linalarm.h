/* 
 * Copyright 2026 by Eric House (xwords@eehouse.org).  All rights reserved.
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

#ifndef _LINALARM_H_
#define _LINALARM_H_

#include <gio/gio.h>

#include "main.h" 

/* Check if we're a special-case launch that should exit immediately */
bool larm_relaunched( int argc, char** argv );

/* return null if app should exit immediately */
GSocketService* alrm_setListener( LaunchParams* params );

void larm_post( LaunchParams* params, XP_U32 inSecs,
                const XP_UCHAR* name, const char* payload );
void larm_clear( LaunchParams* params, const XP_UCHAR* name );

#endif
