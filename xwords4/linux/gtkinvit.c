/* 
 * Copyright 2001-2014 by Eric House (xwords@eehouse.org).  All rights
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
#ifdef PLATFORM_GTK

#include "knownplyr.h"
#include "gtkinvit.h"
#include "gtkask.h"
#include "gtkutils.h"
#include "linuxbt.h"
#include "comtypes.h"
#include "mqttcon.h"
#include "strutils.h"
#include "linuxmain.h"
#include "gtkqrwrp.h"

typedef struct _PageData {
    CommsConnType pageType;
    gboolean doUse;
    const char* labelText;
    GtkWidget* label;
    GtkWidget* addRemoveButton;
    char nickname[16];
} PageData;

#ifdef XWFEATURE_RELAY
static XP_UCHAR s_devIDBuf[32] = {};
#endif

typedef struct _GtkInviteState {
    GtkGameGlobals* globals;
    XW_DUtilCtxt* dutil;        /* hang onto as optimization */
    GameRef gr;
    QRThingState* qrThing;
    CommsAddrRec* addr;
    gint* nPlayersP;
    gint maxPlayers;
#ifdef XWFEATURE_BLUETOOTH
    BTHostPair hp;
#endif
    GtkWidget* dialog;
    GtkWidget* nPlayersCombo;
#ifdef XWFEATURE_RELAY
    GtkWidget* devID;
#endif
    /* BT */
    GtkWidget* bthost;
    /* SMS */
    GtkWidget* smsphone;
    GtkWidget* smsport;

    GtkWidget* mqttDevID;

    GtkWidget* knownsCombo;

    GtkWidget* bgScanButton;
    GtkWidget* okButton;

    GtkWidget* notebook;
    guint curPage;

    XP_U16 nTypes;
    PageData pageData[COMMS_CONN_NTYPES];
    
    gboolean cancelled;
} GtkInviteState;

/* Make it static so we remember user's late entry */

static gint
conTypeToPageNum( const GtkInviteState* state, CommsConnType conType )
{
    gint pageNum = 0;           /* default */
    int ii;
    for ( ii = 0; ; ++ii ) {
        const PageData* pageData = &state->pageData[ii];
        CommsConnType thisType = pageData->pageType;
        if ( thisType == conType ) {
            pageNum = ii;
            break;
        }
        XP_ASSERT( ii < VSIZE(state->pageData) );
    }
    return pageNum;
}

#ifdef XWFEATURE_BLUETOOTH
static void
checkAddr( GtkInviteState* state )
{
    if ( addr_hasType( state->addr, COMMS_CONN_BT )
         && isLocalAddr( state->globals->cGlobals.params,
                         &state->addr->u.bt.btAddr ) ) {
        XP_LOGFF( "removing bt address to avoid send-to-self" );
        addr_rmType( state->addr, COMMS_CONN_BT );
    }
}
#else
# define checkAddr(S)
#endif

static void
updateAddRemove( GtkInviteState* state )
{
    PageData* pageData = &state->pageData[state->curPage];
    CommsConnType conType = pageData->pageType;
    GtkWidget* button = pageData->addRemoveButton;
    if ( !!button ) {
        CommsAddrRec* addr = state->addr;
        if ( addr_hasType( addr, conType ) ) {
            gtk_button_set_label( GTK_BUTTON(button), "Remove" );
            switch ( conType ) {
            case COMMS_CONN_MQTT: {
                XP_UCHAR buf[32];
                XP_UCHAR* out = formatMQTTDevID( &addr->u.mqtt.devID, buf, VSIZE(buf) );
                if ( !!out ) {
                    gtk_entry_set_text( GTK_ENTRY(state->mqttDevID), out );
                }
            }
                break;
            case COMMS_CONN_SMS: {
                gtk_entry_set_text( GTK_ENTRY(state->smsphone), addr->u.sms.phone );
                XP_UCHAR portBuf[16];
                snprintf( portBuf, sizeof(portBuf), "%d", addr->u.sms.port );
                gtk_entry_set_text( GTK_ENTRY(state->smsport), portBuf );
            }
                break;
            default:
                XP_ASSERT(0);
            }
        } else {
            gtk_button_set_label( GTK_BUTTON(button), "Add" );
        }
    }
}

static void
updateOKButton( GtkInviteState* state )
{
    PageData* pageData = &state->pageData[state->curPage];
    if ( COMMS_CONN_NONE == pageData->pageType ) {
        gchar* name =
            gtk_combo_box_text_get_active_text( GTK_COMBO_BOX_TEXT(state->knownsCombo) );
        gchar* label = g_strdup_printf( "Invite %s", name );
        gtk_button_set_label( GTK_BUTTON(state->okButton), label );
        g_free( label );
    } else {
        CommsConnType typ;
        const gchar* strs[5];
        gint ii = 0;
        for ( XP_U32 istate = 0; addr_iter( state->addr, &typ, &istate ); ) {
            gint indx = conTypeToPageNum( state, typ );
            PageData* pageData = &state->pageData[indx];
            XP_ASSERT( pageData->pageType == typ );
            strs[ii++] = pageData->nickname;
        }
        strs[ii] = NULL;
        gchar* joined = g_strjoinv(", ", (char**)strs);
        gchar* label = g_strdup_printf( "Invite via [%s]", joined );
        gtk_button_set_label( GTK_BUTTON(state->okButton), label );
        g_free( label );
        g_free( joined );
    }
}

static void
handle_addRemove( GtkWidget* widget, gpointer closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    PageData* pageData = &state->pageData[state->curPage];
    XP_ASSERT( widget == pageData->addRemoveButton );
    CommsConnType conType = pageData->pageType;
    XP_Bool haveTyp = addr_hasType( state->addr, conType );
    bool ok = false;
    if ( haveTyp) {
        addr_rmType( state->addr, conType );
        ok = true;
    } else {
        switch ( conType ) {
        case COMMS_CONN_MQTT: {
            const gchar* txt = gtk_entry_get_text( GTK_ENTRY(state->mqttDevID) );
            ok = strToMQTTCDevID( txt, &state->addr->u.mqtt.devID );
        }
            break;
        case COMMS_CONN_SMS: {
            const gchar* txt = gtk_entry_get_text( GTK_ENTRY(state->smsport) );
            state->addr->u.sms.port = atoi( txt );
            txt = gtk_entry_get_text( GTK_ENTRY(state->smsphone) );
            ok = !!txt && !!txt[0];
            XP_STRNCPY( state->addr->u.sms.phone, txt,
                        sizeof(state->addr->u.sms.phone) );
        }
            break;
        default:
            XP_ASSERT(0);
        }
        if ( ok ) {
            addr_addType( state->addr, conType );
        }
    }

    if ( ok ) {
        updateAddRemove( state );
        updateOKButton( state );
    }
}

static void
addShowRemoveButton( GtkInviteState* state, GtkWidget* vbox,
                     PageData* data )
{
    GtkWidget* addRemoveButton = makeButton( "<set me>", (GCallback)handle_addRemove,
                                             state );

    gtk_widget_set_halign(addRemoveButton, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(vbox), addRemoveButton, FALSE, FALSE, 0);
    /* gtk_box_pack_start( GTK_BOX(vbox), data->addRemoveButton, FALSE, TRUE, 0 ); */
    data->addRemoveButton = addRemoveButton;
}

static void
handle_ok( GtkWidget* XP_UNUSED(widget), gpointer closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    PageData* pageData = &state->pageData[state->curPage];
    XP_Bool canExit = XP_FALSE;
    if ( COMMS_CONN_NONE == pageData->pageType ) {
        gchar* name =
            gtk_combo_box_text_get_active_text( GTK_COMBO_BOX_TEXT(state->knownsCombo) );
        kplr_getAddr( state->dutil, NULL_XWE, name, state->addr, NULL );
        checkAddr( state );
        canExit = !addr_isEmpty( state->addr );
    } else {
        checkAddr( state );
        canExit = !addr_isEmpty( state->addr );
    }

    if ( canExit ) {
        /* get the number to invite */
        gchar* num = gtk_combo_box_text_get_active_text
            ( GTK_COMBO_BOX_TEXT(state->nPlayersCombo) );
        if ( !!num ) {
            *(state->nPlayersP) = atoi( num );
            g_free( num );
        } else {
            XP_ASSERT( 0 );
        }

        state->cancelled = XP_FALSE;
        gtk_main_quit();
    }
} /* handle_ok */

#ifdef XWFEATURE_BLUETOOTH
static void
handle_scan( GtkWidget* XP_UNUSED(widget), gpointer closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    XP_USE(state);
    LOG_FUNC();

    LaunchParams* params = state->globals->cGlobals.params;
    GSList* devNames = lbt_scan(params);
    int count = g_slist_length(devNames);
    if ( 0 < count ) {
        AskPair pairs[count+1];
        int ii = 0;
        for ( GSList* iter = devNames; !!iter; iter = iter->next ) {
            BTHostPair* hp = iter->data;
            pairs[ii].txt = hp->hostName;
            pairs[ii].result = ii;
            // XP_LOGF( "%s: got %s", __func__, name );
            ++ii;
        }
        pairs[ii].txt = NULL;
        bool success = gtkask_radios( state->dialog, "message",
                                      pairs, &count );
        if ( success ) {
            state->hp = *(BTHostPair*)g_slist_nth_data( devNames, count );
            gtk_entry_set_text( GTK_ENTRY(state->bthost),
                                state->hp.hostName );
        }
    }
    lbt_freeScan( params, devNames );
}

static void
handle_setSelf( GtkWidget* XP_UNUSED(widget), gpointer closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    lbt_setToSelf( state->globals->cGlobals.params, &state->hp );
    gtk_entry_set_text( GTK_ENTRY(state->bthost), state->hp.hostName );
}
#endif

static void
handle_self( GtkWidget* XP_UNUSED(widget), void* closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    *(state->nPlayersP) = 1;
    makeSelfAddress( state->addr, state->globals->cGlobals.params );
    gtk_main_quit();
}

static void
handle_cancel( GtkWidget* XP_UNUSED(widget), void* closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    state->cancelled = XP_TRUE;
    gtk_main_quit();
}

/*
 * Invite: _____
 * Relay:  _____
 * Port:   _____
 * Cancel OK
 */

#ifdef XWFEATURE_RELAY
static GtkWidget*
makeRelayPage( GtkInviteState* state, PageData* data )
{
    sprintf( data->nickname, "Relay" );

    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );
    GtkWidget* hbox;

    hbox = makeLabeledField( "Invitee DeviceID", &state->devID, NULL );
    gtk_entry_set_text( GTK_ENTRY(state->devID), s_devIDBuf );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    gtk_widget_show( vbox );
    
    return vbox;
} /* makeRelayPage */
#endif

#ifdef XWFEATURE_BLUETOOTH
static GtkWidget*
makeBTPage( GtkInviteState* state, PageData* data )
{
    sprintf( data->nickname, "Bluetooth" );

    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );

    GtkWidget* hbox = makeLabeledField( "Invitee device", &state->bthost, NULL );
    if ( addr_hasType( state->addr, data->pageType ) ) {
        gtk_entry_set_text( GTK_ENTRY(state->bthost), state->addr->u.bt.hostName );
    }
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );


#ifdef XWFEATURE_BLUETOOTH
    hbox = gtk_box_new( GTK_ORIENTATION_HORIZONTAL, 0 );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );
    state->bgScanButton = makeButton( "Scan", (GCallback)handle_scan,
                                      state );
    gtk_box_pack_start( GTK_BOX(hbox), state->bgScanButton, FALSE, TRUE, 0 );
    GtkWidget* button = makeButton( "Set self", (GCallback)handle_setSelf, state );
    gtk_box_pack_start( GTK_BOX(hbox), button, FALSE, TRUE, 0 );
#endif

    gtk_widget_show( vbox );

    return vbox;
} /* makeBTPage */
#endif

/* #ifdef XWFEATURE_DIRECTIP */
/* static GtkWidget* */
/* makeIPDirPage( GtkInviteState* state, PageData* data ) */
/* { */
/*     GtkWidget* vbox = boxWithUseCheck( state, data ); */

/*     /\* XP_UCHAR hostName_ip[MAX_HOSTNAME_LEN + 1]; *\/ */
/*     /\* XP_U16 port_ip; *\/ */

/*     XP_Bool hasIP = addr_hasType( state->addr, data->pageType ); */
/*     const gchar* name = hasIP ? */
/*         state->addr->u.ip.hostName_ip : state->globals->cGlobals.params->connInfo.ip.hostName; */
/*     GtkWidget* hbox = makeLabeledField( "Hostname", &state->iphost, name ); */
/*     gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 ); */
    
/*     hbox = makeLabeledField( "Relay port", &state->ipport, NULL ); */
/*     if ( hasIP ) { */
/*         char buf[16]; */
/*         snprintf( buf, sizeof(buf), "%d", state->addr->u.ip.port_ip ); */
/*         gtk_entry_set_text( GTK_ENTRY(state->ipport), buf ); */
/*     } */
/*     gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 ); */

/*     return vbox; */
/* } */
/* #endif */

#ifdef XWFEATURE_SMS
static GtkWidget*
makeSMSPage( GtkInviteState* state, PageData* data )
{
    sprintf( data->nickname, "SMS" );

    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );
    XP_Bool hasSMS = addr_hasType( state->addr, data->pageType );
    const gchar* phone = hasSMS ?
        state->addr->u.sms.phone : state->globals->cGlobals.params->connInfo.sms.myPhone;
    GtkWidget* hbox = makeLabeledField( "Invitee phone", &state->smsphone, phone );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    int portVal = hasSMS ? state->addr->u.sms.port
        : state->globals->cGlobals.params->connInfo.sms.port;
    gchar port[32];
    snprintf( port, sizeof(port), "%d", portVal );
    hbox = makeLabeledField( "Invitee port", &state->smsport, port );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    addShowRemoveButton( state, vbox, data );

    gtk_widget_show( vbox );

    return vbox;
} /* makeSMSPage */
#endif

static void
onPageChanged( GtkInviteState* state, guint index )
{
    state->curPage = index;
    updateAddRemove( state );
    updateOKButton( state );
}

static void
on_kpcombo_changed( GtkComboBoxText *combo, gpointer data )
{
    char* name = gtk_combo_box_text_get_active_text( combo );
    if ( !!name ) {
        GtkInviteState* state = (GtkInviteState*)data;
        // PageData* data = &state->pageData[0];
        // sprintf( data->okButtonTxt, "Invite %s", name );
        // g_free( name );
        onPageChanged( state, state->curPage );
    }
}

static void
handle_copyKP( GtkWidget* XP_UNUSED(widget), gpointer closure )
{
    GtkInviteState* state = (GtkInviteState*)closure;
    gchar* name =
        gtk_combo_box_text_get_active_text( GTK_COMBO_BOX_TEXT(state->knownsCombo) );
    if ( !!name && !!name[0] ) {
        kplr_getAddr( state->dutil, NULL_XWE, name, state->addr, NULL );
        logAddr( state->dutil, state->addr, __func__ );
    }
}

static GtkWidget*
makeKnownsPage( GtkInviteState* state )
{
    GtkWidget* hbox = gtk_box_new( GTK_ORIENTATION_HORIZONTAL, 0 );
    GtkWidget* label = gtk_label_new( "Invite which player:" );
    gtk_box_pack_start( GTK_BOX(hbox), label, FALSE, TRUE, 0 );

    XP_U16 nFound = 0;
    kplr_getNames( state->dutil, NULL_XWE, XP_FALSE, NULL, &nFound );
    XP_ASSERT( nFound > 0 );
    const XP_UCHAR* names[nFound];
    kplr_getNames( state->dutil, NULL_XWE, XP_FALSE, names, &nFound );

    GtkWidget* combo = state->knownsCombo = gtk_combo_box_text_new();
    g_signal_connect( combo, "changed", G_CALLBACK(on_kpcombo_changed), state);
    for ( int ii = 0; ii < nFound; ++ii ) {
        gtk_combo_box_text_append_text( GTK_COMBO_BOX_TEXT(combo), names[ii] );
    }
    gtk_combo_box_set_active( GTK_COMBO_BOX(combo), 0 );
    gtk_box_pack_start( GTK_BOX(hbox), combo, FALSE, TRUE, 0 );
    state->knownsCombo = combo;

    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    GtkWidget* button = makeButton( "Copy addresses",
                                    (GCallback)handle_copyKP, state );
    gtk_widget_set_halign(button, GTK_ALIGN_START);
    gtk_box_pack_start( GTK_BOX(vbox), button, FALSE, TRUE, 0 );
    gtk_widget_show( vbox );

    return vbox;
}

static GtkWidget*
makeMQTTPage( GtkInviteState* state, PageData* data )
{
    sprintf( data->nickname, "MQTT" );

    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );
    GtkWidget* hbox;

    hbox = makeLabeledField( "Invitee MQTT DevID", &state->mqttDevID, NULL );
    // gtk_entry_set_text( GTK_ENTRY(state->mqttDevID), s_mqttIDBuf );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    gtk_widget_show( vbox );

    addShowRemoveButton( state, vbox, data );

    return vbox;
}

static PageData*
getNextData( GtkInviteState* state, CommsConnType typ, gchar* label )
{
    PageData* result = &state->pageData[state->nTypes++];
    result->pageType = typ;
    result->label = gtk_label_new( label );
    result->labelText = label;
    return result;
}

static void
page_change_proc( GtkNotebook* XP_UNUSED(nb), gpointer XP_UNUSED(arg1),
                  guint arg2, gpointer data )
{
    onPageChanged( (GtkInviteState*)data, arg2 );
}

XP_Bool
gtkInviteDlg( GtkGameGlobals* globals, CommsAddrRec* addr, gint* nPlayersP )
{
    CommonGlobals* cGlobals = &globals->cGlobals;
    GtkInviteState state = {
        .globals = globals,
        .addr = addr,
        .nPlayersP = nPlayersP,
        .maxPlayers = *nPlayersP,
        .dutil = cGlobals->params->dutil,
        .gr = cGlobals->gr,
    };
    XP_ASSERT( 1 <= state.maxPlayers );

    GtkWidget* hbox;
    GtkWidget* vbox = gtk_box_new( GTK_ORIENTATION_VERTICAL, 0 );

    XWStreamCtxt* invite = gr_inviteUrl( state.dutil, state.gr, NULL_XWE,
                                         NULL, NULL );
    if ( !!invite ) {
        GtkWidget* qrWidget;
        const XP_UCHAR* str = (XP_UCHAR*)strm_getPtr(invite);
        XP_U16 len = strm_getSize( invite );
        state.qrThing = mkQRThing( &qrWidget, str, len );
        gtk_box_pack_start( GTK_BOX(vbox), qrWidget, FALSE, TRUE, 0 );
        strm_destroy( invite );
    }

    hbox = gtk_box_new( GTK_ORIENTATION_HORIZONTAL, 0 );
    GtkWidget* label = gtk_label_new( "Invite how many:" );
    gtk_box_pack_start( GTK_BOX(hbox), label, FALSE, TRUE, 0 );

    state.nPlayersCombo = gtk_combo_box_text_new();
    for ( int ii = 1; ii <= state.maxPlayers; ++ii ) {
        gchar buf[16];
        sprintf( buf, "%d", ii );
        gtk_combo_box_text_append_text( GTK_COMBO_BOX_TEXT(state.nPlayersCombo), buf );
    }
    gtk_combo_box_set_active( GTK_COMBO_BOX(state.nPlayersCombo), 0 );
    gtk_box_pack_start( GTK_BOX(hbox), state.nPlayersCombo, FALSE, TRUE, 0 );
    gtk_widget_show( state.nPlayersCombo );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    state.notebook = gtk_notebook_new();
    g_signal_connect( state.notebook, "switch-page",
                      G_CALLBACK(page_change_proc), &state );

    PageData* data;
    if ( kplr_havePlayers( state.dutil, NULL_XWE ) ) {
        data = getNextData( &state, COMMS_CONN_NONE, "Knowns" );
        (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook),
                                        makeKnownsPage( &state ),
                                        data->label );
    }
    data = getNextData( &state, COMMS_CONN_MQTT, "MQTT" );
    (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook),
                                    makeMQTTPage( &state, data ),
                                    data->label );
#ifdef XWFEATURE_RELAY
    data = getNextData( &state, COMMS_CONN_RELAY, "Relay" );
    (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook), 
                                    makeRelayPage( &state, data ),
                                    data->label );
#endif
#ifdef XWFEATURE_BLUETOOTH
    data = getNextData( &state, COMMS_CONN_BT, "Bluetooth" );
    (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook),
                                    makeBTPage( &state, data ),
                                    data->label );
#endif
/* #ifdef XWFEATURE_DIRECTIP */
/*     data = getNextData( &state, COMMS_CONN_IP_DIRECT, "Direct" ); */
/*     (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook), */
/*                                     makeIPDirPage(&state, data), */
/*                                     data->label ); */
/* #endif */
#ifdef XWFEATURE_SMS
    data = getNextData( &state, COMMS_CONN_SMS, "SMS" );
    (void)gtk_notebook_append_page( GTK_NOTEBOOK(state.notebook),
                                    makeSMSPage( &state, data ),
                                    data->label );
#endif

    gtk_box_pack_start( GTK_BOX(vbox), state.notebook, FALSE, TRUE, 0 );

    /* Set page to the first we actually have */
    XP_U32 st = 0;
    CommsConnType firstType;
    if ( addr_iter( addr, &firstType, &st ) ) {
        gint pageNo = conTypeToPageNum( &state, firstType );
        gtk_notebook_set_current_page( GTK_NOTEBOOK(state.notebook), pageNo );
    }
    gtk_widget_show( state.notebook );

    /* buttons at the bottom */
    hbox = gtk_box_new( GTK_ORIENTATION_HORIZONTAL, 0 );
    state.okButton = makeButton( "", (GCallback)handle_ok, &state );
    gtk_box_pack_start( GTK_BOX(hbox), state.okButton, FALSE, TRUE, 0 );
    gtk_box_pack_start( GTK_BOX(hbox),
                        makeButton( "Invite self", (GCallback)handle_self,
                                    &state ),
                        FALSE, TRUE, 0 );
    gtk_box_pack_start( GTK_BOX(hbox),
                        makeButton( "Cancel", (GCallback)handle_cancel,
                                    &state ),
                        FALSE, TRUE, 0 );
    gtk_box_pack_start( GTK_BOX(vbox), hbox, FALSE, TRUE, 0 );

    gtk_widget_show( vbox );

    state.dialog = gtk_dialog_new();
    gtk_window_set_modal( GTK_WINDOW( state.dialog ), TRUE );
    gtk_window_set_transient_for( GTK_WINDOW(state.dialog),
                                  GTK_WINDOW(globals->window) );
    gtk_dialog_add_action_widget( GTK_DIALOG(state.dialog), vbox, 0 );

    gtk_widget_show_all( state.dialog );
    updateOKButton( &state );

    gtk_main();
    gtk_widget_destroy( state.dialog );
    freeQRThing(&state.qrThing);
    return !state.cancelled;
} /* gtkInviteDlg */
#endif
