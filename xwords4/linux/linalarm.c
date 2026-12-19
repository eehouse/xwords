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

#include "device.h"
#include "linalarm.h"
#include "dbgutil.h"
#include "linuxutl.h"

#define SESSION_LAUNCH "SESSION_LAUNCH"

static gboolean
on_alarm_signal( GSocketService* XP_UNUSED(service),
                 GSocketConnection* connection,
                 GObject* XP_UNUSED(source_object),
                 gpointer user_data )
{
    LaunchParams* params = (LaunchParams*)user_data;
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    GByteArray* bytes = g_byte_array_new();

    for (;;) {
        GError* err = NULL;
        guint8 buf[1024];
        gssize n = g_input_stream_read( in, buf, sizeof(buf), NULL, &err );
        if (0 < n) {
            g_byte_array_append(bytes, buf, (guint)n);
        } else if (n == 0) {
            /* Clean EOF from writer */
            break;
        } else {
            g_warning( "Error reading handoff payload: %s", err->message );
            g_clear_error( &err );
            g_byte_array_free( bytes, TRUE );
            bytes = NULL;
            // g_io_stream_close( G_IO_STREAM(connection), NULL, NULL );
            break;
        }
    }

    if ( !!bytes ) {
        /* NUL-terminate for string handling */
        guint8 nul = 0;
        g_byte_array_append( bytes, &nul, 1 );

        XP_LOGFF( "got from launched app: %s", bytes->data );
#ifdef DUTIL_CHANGES_IN
        cJSON* json = cJSON_Parse( (char*)bytes->data );
        cJSON* name = cJSON_GetObjectItem( json, "name" );
        cJSON* payload = cJSON_GetObjectItem( json, "payload" );
        XP_ASSERT( !!name );
        /* Add me soon :-) */
        dvc_onAlarmFired( params->dutil, NULL_XWE, name->valuestring,
                          payload ? payload->valuestring : NULL );
        cJSON_Delete( json );
#else
        XP_USE(params);
#endif

        g_byte_array_free( bytes, TRUE );
    }
    g_io_stream_close( G_IO_STREAM(connection), NULL, NULL );
    
    return FALSE;
}

static void
loadAppPath( char appPath[], size_t pathlen )
{
    ssize_t len = readlink("/proc/self/exe", appPath, pathlen - 1);
    if ( len > 0 ) {
        appPath[len] = '\0';
        XP_LOGFF( "got path: %s", appPath );
    } else {
        XP_ASSERT(0);
    }
}

static void
callWithArgs( char* argv[] )
{
    gint exit_status = 0;
    GError* err = NULL;
    gchar *stdoutBuf = NULL;
    gchar *stderrBuf = NULL;
    gboolean ok = g_spawn_sync( NULL,
                                (char **)argv,
                                NULL,
                                G_SPAWN_SEARCH_PATH,
                                NULL,
                                NULL,
                                &stdoutBuf,
                                &stderrBuf,
                                &exit_status,
                                &err );
    XP_ASSERT( ok && !err );
    if ( !g_spawn_check_wait_status( exit_status, &err ) ) {
        XP_LOGFF( "g_spawn_check_wait_status() => error message: %s; stderr: %s",
                  err->message, !!stderrBuf ? stderrBuf : "(null)" );
        g_clear_error( &err );
        XP_ASSERT(0);
    }
    XP_ASSERT( !err );
}

/* Gemini gets some credit for this scheme, or rather for helping me
 * understand why it was necessary when what it did suggest didn't work. If
 * you launch an app from a service, which is what systemd-run does when you
 * use --on-active, that service is there until it exits. It cannot clear its
 * own owner service to enable setting another. But if you use --scope to
 * launch another copy of yourself, that one can do the work while the first
 * exits and its service can go away (to be replaced.)
*/
bool
larm_relaunched( int argcIn, char** argvIn )
{
    bool launched = 2 <= argcIn && 0 == strcmp(argvIn[1], SESSION_LAUNCH);

    if ( launched ) {
        char* argv[32];
        int nArgs = 0;
        argv[nArgs++] = "systemd-run";
        argv[nArgs++] = "--user";
        argv[nArgs++] = "--collect";
        argv[nArgs++] = "--scope";
        argv[nArgs++] = "--";

        char appPath[PATH_MAX];
        loadAppPath( appPath, sizeof(appPath) );
        argv[nArgs++] = appPath;
        argv[nArgs++] = "--log-to-file";
        
        for (int ii = 2; ii < argcIn; ++ii ) {
            argv[nArgs++] = argvIn[ii];
        }
        argv[nArgs++] = NULL;
        XP_ASSERT( nArgs < VSIZE(argv) );

        callWithArgs( argv );
    }
    
    return launched;
}

/* "Alarms" launch us with the special param "launch." If we're launched that
   way and are already running -- lock/socket in use -- then we just hand our
   payload off to the running instance. Either way we need to create the
   socket. Then IFF params->isLaunch we send-and-close or handle-and-run.
*/
GSocketService* 
alrm_setListener( LaunchParams* params )
{
    /* Create the special socket, using db name so that multiple instances
       representing "devices" can run at the same time and alarms can find the
       right "device." */
    char sock_name[100];
    snprintf( sock_name, sizeof(sock_name), "alrm-%s-%u",
              params->dbName, (unsigned)getuid() );
    GSocketService* service = addService( sock_name, true,
                                          G_CALLBACK(on_alarm_signal), params );

    if ( !service ) {
        /* Somebody's already running as us. If we're a "launch", call the
           existing socket with our message */
        if ( !!params->alarmName ) {
            GSocketAddress *addr = g_unix_socket_address_new_with_type
                (sock_name, -1, G_UNIX_SOCKET_ADDRESS_ABSTRACT);
            GSocketClient* client = g_socket_client_new();
            GSocketConnection* conn = g_socket_client_connect(client,
                                                              G_SOCKET_CONNECTABLE(addr),
                                                              NULL,
                                                              NULL);
            g_object_unref(addr);
            if (conn == NULL) {
                XP_LOGFF( "null conn!!" );
                g_object_unref(client);
            } else {
                cJSON* obj = cJSON_CreateObject();
                cJSON_AddStringToObject( obj, "name", params->alarmName );
                if ( params->alarmPayload ) {
                    cJSON_AddStringToObject( obj, "payload", params->alarmPayload );
                }
                char* pstr = cJSON_PrintUnformatted( obj );

                GOutputStream* out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
                gsize written = 0;
                gboolean ok = g_output_stream_write_all( out, pstr, strlen(pstr),
                                                         &written, NULL,NULL );
                XP_ASSERT( ok );
                XP_LOGFF( "wrote %ld bytes", written );
                g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
                g_object_unref(conn);
                g_object_unref(client);
                cJSON_free( pstr );
                cJSON_Delete( obj );
            }
        } else {
            XP_LOGFF( "no alarm name" );
        }
    } else if ( !!params->alarmName ) {
        XP_LOGFF( "calling dvc_onAlarmFired()" );
#ifdef DUTIL_CHANGES_IN
        dvc_onAlarmFired( params->dutil, NULL_XWE, params->alarmName,
                          params->alarmPayload );
#endif
    }

    LOG_RETURNF( "%p", service );
    return service;
}

static bool
mkUnitName( const LaunchParams* params, const char* name,
            char unit[], size_t siz )
{
    bool useMe = !!name;
    if ( useMe ) {
        char tmp[PATH_MAX];
        snprintf( tmp, sizeof(tmp), "%s_%s", params->dbName, name );
        guint hash = g_str_hash( tmp );
        snprintf( unit, siz, "hash_%X", hash );
        unit[siz-1] = '\0';     /* be safe */
    }
    return useMe;
}

void
larm_post( LaunchParams* params, XP_U32 secs,
           const XP_UCHAR* name, const char* payload )
{
    XP_LOGFF( "(secs=%d, name=%s)", secs, name );
    XP_ASSERT( 0 < secs );
    larm_clear( params, name ); /* clear first, in case */

    int maxArgs = 32;
    char* argv[maxArgs];
    int nArgs = 0;
    argv[nArgs++] = "systemd-run";
    argv[nArgs++] = "--user";
    argv[nArgs++] = "--collect";

    char unit[PATH_MAX];
    char unitName[128];
    if ( mkUnitName( params, name, unitName, sizeof(unitName) ) ) {
        snprintf( unit, sizeof(unit), "--unit=%s", unitName );
        argv[nArgs++] = unit;
    }

    char on_active[32];
    sprintf( on_active, "--on-active=%ds", secs );
    XP_LOGFF( "on_active: %s", on_active );
    argv[nArgs++] = on_active;

    char wdPath[PATH_MAX];
    if (!getcwd( wdPath, sizeof(wdPath) ) ) {
        XP_ASSERT(0);
    }
    char work_dir_arg[PATH_MAX+64];
    snprintf( work_dir_arg, sizeof(work_dir_arg), "--working-directory=%s", wdPath );
    argv[nArgs++] = work_dir_arg;
    XP_LOGFF( "added: %s", work_dir_arg );

    argv[nArgs++] = "--";

    char appPath[PATH_MAX];
    loadAppPath( appPath, sizeof(appPath) );
    argv[nArgs++] = appPath;

    argv[nArgs++] = SESSION_LAUNCH; /* Must be in pos 2!! (after --) */

    /* We always want apps launched by systemd-run to log to file */
    argv[nArgs++] = "--log-to-file";

    argv[nArgs++] = "--alarmName";
    argv[nArgs++] = (char*)name;
    if ( !!payload ) {
        argv[nArgs++] = "--alarmPayload";
        argv[nArgs++] = (char*)payload;
    }
    argv[nArgs++] = "--db";

    argv[nArgs++] = params->dbName;
    // XP_LOGFF( "set dbPath: %s", params->dbName );
    if ( params->useCurses ) {
        argv[nArgs++] = "--curses";
    };

    argv[nArgs++] = NULL;
    XP_ASSERT( nArgs < maxArgs );

    callWithArgs( argv );
}

static void
clearStep( gchar* verb, char* timerUnit, char* serviceUnit )
{
    gchar* argv[] = {
        "systemctl",
        "--user",
        verb,
        serviceUnit,
        timerUnit,
        NULL,
    };

    GError* err = NULL;
    gboolean ok = g_spawn_sync
        ( NULL,                    /* working_directory: inherit */
          argv,
          NULL,                    /* envp: inherit current process env */
          G_SPAWN_SEARCH_PATH,     /* find systemctl in PATH */
          NULL,                    /* child_setup */
          NULL,                    /* user_data */
          NULL,                    /* standard_output */
          NULL,                    /* standard_error */
          NULL,                    /* wait status */
          &err
          );
    if ( !ok || !!err ) {
        XP_LOGFF( "fail from %s: error: %s", argv[0], err->message );
        g_object_unref(err);
        XP_ASSERT(0);
    }
}

void
larm_clear( LaunchParams* params, const XP_UCHAR* name )
{
    XP_LOGFF( "(name: %s)", name );
    char unitName[128];
    if ( mkUnitName( params, name, unitName, sizeof(unitName) ) ) {
        char timerUnit[PATH_MAX];
        int n1 = snprintf(timerUnit, sizeof(timerUnit), "%s.timer", unitName);
        char serviceUnit[PATH_MAX];
        int n2 = snprintf(serviceUnit, sizeof(serviceUnit), "%s.service", unitName);
        XP_ASSERT( 0 < n1 && n1 < sizeof(timerUnit)
                   && 0 < n2 && n2 < sizeof(serviceUnit) );

        /* Not sure if this is necessary after the SESSION_LAUNCH hack above,
           but it works so I'm leaving it. */
        clearStep( "stop", timerUnit, serviceUnit );
        clearStep( "reset_failed", timerUnit, serviceUnit );
    }
}
