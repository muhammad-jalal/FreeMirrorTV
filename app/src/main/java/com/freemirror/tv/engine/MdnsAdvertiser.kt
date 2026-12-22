package com.freemirror.tv.engine

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.util.Log
import java.util.concurrent.ConcurrentHashMap

/**
 * Publishes the AirPlay (_airplay._tcp) and AirTunes (_raop._tcp) services with
 * Android's system mDNS daemon, using the TXT records built by the native engine.
 */
class MdnsAdvertiser(context: Context) {

    private val nsd = context.applicationContext.getSystemService(Context.NSD_SERVICE) as NsdManager
    private val listeners = ConcurrentHashMap<Int, NsdManager.RegistrationListener>()

    fun register(id: Int, name: String, type: String, port: Int, txt: ByteArray): Boolean {
        val info = NsdServiceInfo().apply {
            serviceName = name
            serviceType = type
            this.port = port
        }
        for ((key, value) in parseTxt(txt)) {
            try {
                info.setAttribute(key, value)
            } catch (e: IllegalArgumentException) {
                Log.w(TAG, "TXT attribute rejected: $key", e)
            }
        }
        val listener = object : NsdManager.RegistrationListener {
            override fun onServiceRegistered(si: NsdServiceInfo) {
                Log.i(TAG, "published ${si.serviceName} ($type) on port $port")
            }

            override fun onRegistrationFailed(si: NsdServiceInfo, errorCode: Int) {
                Log.e(TAG, "mDNS registration failed for $name ($type): $errorCode")
                listeners.remove(id)
            }

            override fun onServiceUnregistered(si: NsdServiceInfo) {
                Log.i(TAG, "unpublished ${si.serviceName}")
            }

            override fun onUnregistrationFailed(si: NsdServiceInfo, errorCode: Int) {
                Log.w(TAG, "mDNS unregistration failed: $errorCode")
            }
        }
        return try {
            nsd.registerService(info, NsdManager.PROTOCOL_DNS_SD, listener)
            listeners[id] = listener
            true
        } catch (e: Exception) {
            Log.e(TAG, "registerService threw", e)
            false
        }
    }

    fun unregister(id: Int) {
        val l = listeners.remove(id) ?: return
        try {
            nsd.unregisterService(l)
        } catch (e: Exception) {
            Log.w(TAG, "unregisterService threw", e)
        }
    }

    fun unregisterAll() {
        listeners.keys.toList().forEach { unregister(it) }
    }

    companion object {
        private const val TAG = "FreeMirror.mDNS"

        /** RFC 6763 TXT record: sequence of length-prefixed "key=value" strings. */
        fun parseTxt(txt: ByteArray): List<Pair<String, String>> {
            val out = ArrayList<Pair<String, String>>()
            var p = 0
            while (p < txt.size) {
                val len = txt[p].toInt() and 0xFF
                if (p + 1 + len > txt.size) break
                val item = String(txt, p + 1, len, Charsets.UTF_8)
                val eq = item.indexOf('=')
                if (eq > 0) out += item.substring(0, eq) to item.substring(eq + 1)
                else if (item.isNotEmpty()) out += item to ""
                p += 1 + len
            }
            return out
        }
    }
}
