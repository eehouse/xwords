/*
 * Copyright 2026 by Eric House (xwords@eehouse.org).  All
 * rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 */
package org.eehouse.android.xw4

import android.app.AlarmManager
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent

import java.util.concurrent.TimeUnit

import org.eehouse.android.xw4.jni.Device

private val TAG: String = GRAlarmReceiver::class.java.simpleName

class GRAlarmReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        Log.d(TAG, "onReceive(%s)", intent)
        intent?.getStringExtra(EXTRA_ALARM_NAME)?.let {
            Device.onAlarmFired(it)
        }
    }

    companion object {
        private val EXTRA_ALARM_NAME = "name"

        private fun piForName(context: Context, name: String,
                              flags: Int = 0): PendingIntent? {
            val intent = Intent(context, GRAlarmReceiver::class.java).apply {
                putExtra(EXTRA_ALARM_NAME, name)
            }
            val pi = PendingIntent.getBroadcast(
                context,
                name.hashCode(), // alarm id
                intent,
                flags or PendingIntent.FLAG_IMMUTABLE
            )
            return pi
        }
        
        fun setIt(context: Context, secsFromNow: Int, name: String) {
            clearIt(context, name)
            piForName(context, name, PendingIntent.FLAG_UPDATE_CURRENT)?.let { pi ->
                val fireMillis = System.currentTimeMillis() +
                    TimeUnit.SECONDS.toMillis(secsFromNow.toLong())
                context.getSystemService(AlarmManager::class.java)
                    ?.setAndAllowWhileIdle(AlarmManager.RTC_WAKEUP, fireMillis, pi)
            }
        }

        fun clearIt(context: Context, name: String) {
            piForName(context, name, PendingIntent.FLAG_NO_CREATE
                      or PendingIntent.FLAG_IMMUTABLE)?.let { pi ->
                context.getSystemService(AlarmManager::class.java)
                    ?.cancel(pi)
            }
        }
    }
}
