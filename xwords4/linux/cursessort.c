/* -*-mode: C; fill-column: 78; c-basic-offset: 4; -*- */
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

#ifdef PLATFORM_NCURSES

#include <stdbool.h>
#include <ncurses.h>

#include "dutil.h"
#include "gamemgr.h"
#include "linuxutl.h"
#include "cursesdlgutil.h"
#include "curwinstk.h"

#define SORTCOLS 60

typedef struct _CurEditSortState {
    WINDOW* win;
    SortOrderElem* sos;
    int sel;
    int selSOIndex;
    int nTotal;
    int nSels;
    bool cancelled;
    bool confirmed;
} CurEditSortState;

enum {
    CES_INVERT,
    CES_RAISE,
    CES_LOWER,
    CES_CANCEL,
    CES_OK,
    CES_NSELS,
};

static void
drawWin( CurEditSortState* cess )
{
    WINDOW* win = cess->win;
    for ( int ii = 0; ii < cess->nTotal; ++ii ) {
        SortOrderElem* soe = &cess->sos[ii];
        gchar* name = nameForSO( soe->so );
        bool selected = cess->selSOIndex == ii;
        gchar* prefix = selected ? ">>>" : "   ";
        gchar* suffix = selected ? "<<<" : "   ";
        gchar* inv = soe->inverted ? "INV" : "   ";
        if ( ii == cess->sel ) {
            wstandout( win );
        }
        /* End with a bunch of spaces to erase <<< from before */
        mvwprintw( win, ii+1, 1, "%s %s [%s] %s            ", prefix, name, inv, suffix );
        if ( ii == cess->sel ) {
            wstandend( win );
        }
    }
    
    const char* buttons[] = { "Invert", "Raise", "Lower", "Cancel", "OK" };
    int sel = cess->sel - cess->nTotal;
    drawButtons( win, cess->nTotal + 2, 10, VSIZE(buttons), sel, buttons );
}

static void
selectSO( CurEditSortState* cess, int sel )
{
    cess->selSOIndex = sel;
}

static void
moveSel( CurEditSortState* cess, int button )
{
    if ( button == CES_RAISE ) {
        if ( 0 < cess->selSOIndex ) {
            SortOrderElem tmp = cess->sos[cess->selSOIndex-1];
            cess->sos[cess->selSOIndex-1] = cess->sos[cess->selSOIndex];
            cess->sos[cess->selSOIndex] = tmp;
            --cess->selSOIndex;
        }
    } else if ( button == CES_LOWER ) {
        if ( cess->selSOIndex < cess->nTotal - 1 ) {
            SortOrderElem tmp = cess->sos[cess->selSOIndex+1];
            cess->sos[cess->selSOIndex+1] = cess->sos[cess->selSOIndex];
            cess->sos[cess->selSOIndex] = tmp;
            ++cess->selSOIndex;
        }
    } else {
        XP_ASSERT(0);
    }
}

static bool
sortKeyProc( int key, void* closure )
{
    CurEditSortState* cess = (CurEditSortState*)closure;
    int sel = cess->sel;
    switch ( key ) {
    case '\r':
    case '\n':
        if ( sel < cess->nTotal ) { /* We're on a SORT_ORDER */
            selectSO( cess, sel );
        } else {
            sel -= cess->nTotal;
            switch ( sel ) {
            case CES_INVERT:
                cess->sos[cess->selSOIndex].inverted = !cess->sos[cess->selSOIndex].inverted;
                break;
            case CES_RAISE:
            case CES_LOWER:
                moveSel( cess, sel );
                break;
            case CES_CANCEL: cess->cancelled = true; break;
            case CES_OK: cess->confirmed = true; break;
            }
            break;
        }
        break;
    case 0x161:                 /* shift-tab */
        cess->sel = (cess->sel + cess->nSels - 1) % cess->nSels;
        break;
    case '\t': cess->sel = (cess->sel + 1) % cess->nSels;
        break;
    }
    
    drawWin( cess );
    return cess->cancelled || cess->confirmed;
}

bool
cs_showSort( LaunchParams* params, SortOrderElem sos[],
             XP_U16 nTotal, XP_U16* nActive )
{
    CursesAppGlobals* aGlobals = (CursesAppGlobals*)params->cag;
    XP_USE( nActive );
    for ( int ii = 0; ii < nTotal; ++ii ) {
        SORT_ORDER so = sos[ii].so;
        gchar* name = nameForSO( so );
        XP_LOGFF( "got name for %d: %s", so, name );
    }

    int nLines = nTotal + 4;
    CurEditSortState cess = {
        .win = makeCenteredBox( aGlobals, SORTCOLS, nLines ),
        .nTotal = nTotal,
        .nSels = nTotal + CES_NSELS,
        .sos = sos,
    };
    drawWin( &cess );
    startModalAlert( aGlobals, cess.win, XP_TRUE, sortKeyProc, &cess );

    cws_delwin( aGlobals, &cess.win );
    
    return cess.confirmed;
}

#endif
