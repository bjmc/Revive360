package com.simoneluconi.revive360.location

import android.Manifest
import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.PackageManager
import android.hardware.GeomagneticField
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.location.Location
import android.location.LocationManager
import android.os.Looper
import androidx.core.content.ContextCompat
import androidx.core.location.LocationListenerCompat
import com.simoneluconi.revive360.protocol.GeoLocation
import kotlin.math.atan2

/**
 * The phone's position and the camera's heading, sampled for geotagging a capture. The heading is the
 * azimuth of the phone's rear camera (device -Z, held upright as when aiming it), relative to true north.
 */
class LocationSource(context: Context) {
    private val app = context.applicationContext
    private val locationManager = app.getSystemService(Context.LOCATION_SERVICE) as LocationManager
    private val sensors = app.getSystemService(Context.SENSOR_SERVICE) as SensorManager

    @Volatile
    private var location: Location? = null
    @Volatile
    private var rotation: FloatArray? = null
    @Volatile
    private var declinationDeg: Float? = null
    private var active = false
    private val subscribed = mutableSetOf<String>()

    private val locationListener = object : LocationListenerCompat {
        override fun onLocationChanged(loc: Location) = onLocation(loc)
    }

    private val sensorListener = object : SensorEventListener {
        override fun onSensorChanged(event: SensorEvent) {
            if (event.sensor.type != Sensor.TYPE_ROTATION_VECTOR) return
            rotation = if (event.accuracy == SensorManager.SENSOR_STATUS_UNRELIABLE) null else event.values.copyOf()
        }
        override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {
            if (sensor?.type == Sensor.TYPE_ROTATION_VECTOR && accuracy == SensorManager.SENSOR_STATUS_UNRELIABLE)
                rotation = null
        }
    }

    @SuppressLint("MissingPermission")
    fun start() {
        if (!hasLocationPermission()) return
        if (active) {
            subscribe()                    /* retry providers that were unavailable */
            return
        }
        rotation = null                    /* a heading from a previous session is stale */
        active = true
        subscribe()
        lastKnown()?.let { onLocation(it) }
        sensors.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR)?.let {
            sensors.registerListener(sensorListener, it, SensorManager.SENSOR_DELAY_UI, 0)
        }
    }

    private fun wantedProviders(): List<String> {
        val fine = ContextCompat.checkSelfPermission(app, Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
        return if (fine) listOf(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER)
               else listOf(LocationManager.NETWORK_PROVIDER)
    }

    private fun subscribe() {
        /* Requested even while Location is off: the listener stays registered and updates begin
         * when the user turns it on, without geotagging having to be restarted. */
        for (provider in wantedProviders()) {
            if (provider in subscribed) continue
            if (runCatching {
                    locationManager.requestLocationUpdates(provider, 1000L, 0f, locationListener, Looper.getMainLooper())
                }.isSuccess)
                subscribed += provider
        }
    }

    fun stop() {
        if (!active) return
        active = false
        subscribed.clear()
        runCatching { locationManager.removeUpdates(locationListener) }
        sensors.unregisterListener(sensorListener)
    }

    /** Geotagging needs a fix accurate enough for a photo (≤ 100 m), so approximate-only is not enough. */
    fun hasLocationPermission(): Boolean =
        ContextCompat.checkSelfPermission(app, Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED

    /**
     * The most accurate fresh fix, or null when there is none or even the best is too coarse.
     * A late network fix must not replace an earlier, much more precise GPS one.
     */
    fun current(): GeoLocation? {
        val loc = fresh() ?: return null
        val accuracy = if (loc.hasAccuracy()) loc.accuracy else Float.MAX_VALUE
        if (accuracy > MAX_ACCURACY_M) return null
        return GeoLocation(
            lat = loc.latitude,
            lon = loc.longitude,
            alt = if (loc.hasAltitude()) loc.altitude else null,
            heading = heading(),
            utcMs = loc.time,
            accuracyM = accuracy,
        )
    }

    private fun fresh(loc: Location? = null): Location? {
        val l = loc ?: location ?: return null
        if (System.currentTimeMillis() - l.time > MAX_AGE_MS) return null
        return l
    }

    /** Degrees clockwise from true north of the phone's rear camera, or null without a reliable compass. */
    private fun heading(): Double? {
        val rv = rotation ?: return null
        val decl = declinationDeg ?: return null
        val r = FloatArray(9)
        SensorManager.getRotationMatrixFromVector(r, rv)
        val east = -r[2].toDouble()
        val north = -r[5].toDouble()
        if (east == 0.0 && north == 0.0) return null
        return ((Math.toDegrees(atan2(east, north)) + decl) % 360.0 + 360.0) % 360.0
    }

    private fun onLocation(loc: Location) {
        if (System.currentTimeMillis() - loc.time > MAX_AGE_MS) return
        val best = location
        if (best == null || fresh(best) == null || better(loc, best)) {
            location = loc
            declinationDeg = GeomagneticField(
                loc.latitude.toFloat(), loc.longitude.toFloat(),
                if (loc.hasAltitude()) loc.altitude.toFloat() else 0f, loc.time,
            ).declination
        }
    }

    /**
     * A fix notably more accurate wins, and a newer fix wins a tie. A much newer usable fix also
     * wins, so a 50 s old GPS fix is not kept while the phone has moved on, but only if its
     * accuracy is not far worse: a coarse network fix must not displace a recent GPS one.
     */
    private fun better(candidate: Location, current: Location): Boolean {
        val ca = if (candidate.hasAccuracy()) candidate.accuracy else Float.MAX_VALUE
        val oa = if (current.hasAccuracy()) current.accuracy else Float.MAX_VALUE
        if (candidate.time - current.time > STALE_FIX_MS && ca <= MAX_ACCURACY_M &&
            (oa == Float.MAX_VALUE || ca <= oa * ACCURACY_DEGRADE))
            return true
        return ca < oa - ACCURACY_TIE_M || (kotlin.math.abs(ca - oa) <= ACCURACY_TIE_M && candidate.time > current.time)
    }

    @SuppressLint("MissingPermission")
    private fun lastKnown(): Location? {
        var best: Location? = null
        for (provider in providers()) {
            val l = runCatching { locationManager.getLastKnownLocation(provider) }.getOrNull() ?: continue
            if (System.currentTimeMillis() - l.time > MAX_AGE_MS) continue
            if (best == null || better(l, best)) best = l
        }
        return best
    }

    private fun providers(): List<String> {
        val out = mutableListOf<String>()
        val fine = ContextCompat.checkSelfPermission(app, Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
        if (fine) {
            locationManager.getProviders(true).filterTo(out) {
                it == LocationManager.GPS_PROVIDER || it == LocationManager.NETWORK_PROVIDER
            }
        } else if (locationManager.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
            out += LocationManager.NETWORK_PROVIDER
        }
        return out
    }

    private companion object {
        const val MAX_AGE_MS = 60_000L
        /** A fix this much older than a new one loses to a newer usable one. */
        const val STALE_FIX_MS = 15_000L
        /** How much worse a newer fix may be and still replace an old one. */
        const val ACCURACY_DEGRADE = 3f
        /** Coarser than this (metres, 68% radius) is not a position worth writing into a photo. */
        const val MAX_ACCURACY_M = 100f
        const val ACCURACY_TIE_M = 5f
    }
}
