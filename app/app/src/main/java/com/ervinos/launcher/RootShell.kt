package com.ervinos.launcher

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.BufferedReader
import java.io.InputStreamReader

data class GuestProfile(
    val id: String,
    val title: String,
    val subtitle: String,
    val installed: Boolean,
    val badge: String,
)

data class ErvinStatus(
    val hasRoot: Boolean = false,
    val runtimeInstalled: Boolean = false,
    val isWarmStandby: Boolean = false,
    val activeGuest: String = "aosp16-bp2a",
    val guestRamMb: Long = 0L,
    val hasCameraBridge: Boolean = false,
    val hasNetAgent: Boolean = false,
    val hasAudioSink: Boolean = false,
    val profiles: List<GuestProfile> = emptyList(),
    val lastStage: String = "",
)

object RootShell {
    private const val BASE = "/data/adb/oneos-mi"

    suspend fun execSu(script: String): Pair<Int, String> = withContext(Dispatchers.IO) {
        try {
            val pb = ProcessBuilder("su", "-c", script)
            pb.redirectErrorStream(true)
            val proc = pb.start()
            val out = StringBuilder()
            BufferedReader(InputStreamReader(proc.inputStream)).use { br ->
                var line: String?
                while (br.readLine().also { line = it } != null) {
                    out.append(line).append('\n')
                }
            }
            val code = proc.waitFor()
            code to out.toString()
        } catch (t: Throwable) {
            -1 to (t.message ?: "su failed")
        }
    }

    suspend fun probeStatus(): ErvinStatus {
        val probeScript = """
            echo "ROOT_UID=$(id -u)"
            echo "RUNTIME=$([ -x $BASE/bin/guest_start_fullscreen.sh ] && echo 1 || echo 0)"
            echo "CAM=$([ -x $BASE/bin/oneos-camera-bridge ] && echo 1 || echo 0)"
            echo "NET=$([ -f $BASE/bin/oneos-net-agent.dex ] && echo 1 || echo 0)"
            echo "AUD=$([ -x $BASE/bin/oneos-audio-sink ] && echo 1 || echo 0)"
            WARM=0
            ACTIVE_GUEST=""
            if [ -f $BASE/run/guest.pid ] && [ -f $BASE/run/ipc/guest.ready ]; then
                GPID=$(cat $BASE/run/guest.pid 2>/dev/null)
                if [ -n "${'$'}GPID" ] && kill -0 "${'$'}GPID" 2>/dev/null; then
                    WARM=1
                    ACTIVE_GUEST=$(cat $BASE/run/guest.name 2>/dev/null || echo "")
                fi
            fi
            echo "WARM=${'$'}WARM"
            echo "ACTIVE_GUEST=${'$'}ACTIVE_GUEST"
            RAM_BYTES=0
            if [ -r /sys/fs/cgroup/oneos_guest/memory.current ]; then
                RAM_BYTES=$(cat /sys/fs/cgroup/oneos_guest/memory.current 2>/dev/null || echo 0)
            fi
            echo "RAM_BYTES=${'$'}RAM_BYTES"
            INSTALLED=""
            for d in $BASE/guests/*; do
                if [ -f "${'$'}d/system.img" ]; then
                    INSTALLED="${'$'}INSTALLED $(basename "${'$'}d")"
                fi
            done
            echo "INSTALLED=${'$'}INSTALLED"
        """.trimIndent()

        val (rc, output) = execSu(probeScript)
        if (rc != 0) {
            return ErvinStatus(hasRoot = false, profiles = defaultProfiles(emptySet()))
        }
        val kv = mutableMapOf<String, String>()
        output.lines().forEach { line ->
            val idx = line.indexOf('=')
            if (idx > 0) kv[line.substring(0, idx).trim()] = line.substring(idx + 1).trim()
        }
        val installedSet = kv["INSTALLED"]
            ?.split(' ')
            ?.map { it.trim() }
            ?.filter { it.isNotEmpty() }
            ?.toSet()
            ?: emptySet()

        val ramBytes = kv["RAM_BYTES"]?.toLongOrNull() ?: 0L
        return ErvinStatus(
            hasRoot = kv["ROOT_UID"] == "0",
            runtimeInstalled = kv["RUNTIME"] == "1",
            isWarmStandby = kv["WARM"] == "1",
            activeGuest = kv["ACTIVE_GUEST"].orEmpty().ifEmpty { "aosp16-bp2a" },
            guestRamMb = ramBytes / (1024L * 1024L),
            hasCameraBridge = kv["CAM"] == "1",
            hasNetAgent = kv["NET"] == "1",
            hasAudioSink = kv["AUD"] == "1",
            profiles = defaultProfiles(installedSet),
        )
    }

    private fun defaultProfiles(installed: Set<String>): List<GuestProfile> {
        fun item(id: String, title: String, subtitle: String, tag: String) = GuestProfile(
            id = id,
            title = title,
            subtitle = subtitle,
            installed = installed.contains(id),
            badge = if (installed.contains(id)) "Kurulu" else tag,
        )
        val known = listOf(
            item("aosp16-bp2a", "AOSP 16 (BP2A)", "Saf Android 16 • 120 Hz EGL + Camera2 + Wi-Fi", "SDK 36"),
            item("oxygenos16", "OxygenOS 16", "OnePlus CPH2745 • Android 16 (295 servis doğrulandı)", "SDK 36 • 6.2 GB"),
            item("pixelos17", "PixelOS 17", "POCO F7 • Android 17 (SDK 37 motoru doğrulandı)", "SDK 37 • 2.6 GB"),
            item("coloros17", "ColorOS 17", "OPPO Find X9 Ultra • Yakında kurulacak", "SDK 37 • 7.1 GB"),
            item("oneui95", "One UI 9.5 Beta 2", "Samsung Galaxy S26 Ultra • Yakında kurulacak", "SDK 37 • 7.9 GB"),
            item("lineageos24", "LineageOS 24", "OnePlus 15 • En hafif SDK 37 AOSP ROM", "SDK 37 • 1.1 GB"),
            item("evox17", "Evolution X 17", "Redmi Note 13 Pro • GApps + Özelleştirme", "SDK 37 • 3.2 GB"),
            item("infinityx41", "Infinity-X 4.1", "Find X9 Ultra • Custom AOSP + GApps", "SDK 37 • 3.3 GB"),
            item("pixel11pro", "Pixel 11 Pro (kodiak)", "Resmi Google Pixel sistem imajı", "SDK 37 • 3.3 GB"),
            item("pixel9proxl", "Pixel 9 Pro XL (komodo)", "Resmi Google Pixel 9 Pro XL imajı", "SDK 37 • 2.9 GB"),
            item("nothingos5", "Nothing OS 5.0", "Nothing Metroid / A-Series • Safa yakın OEM", "SDK 37 • 3.1 GB"),
            item("originos7", "OriginOS 7", "vivo PD2609MA sistem imajı", "SDK 37 • 8.5 GB"),
            item("hyperos4", "HyperOS 4 Global", "Xiaomi HyperOS 4 Global / 18 Fold", "SDK 37 • 5.6 GB"),
            item("android18", "Android 18 DP21", "Google Android 18 Developer Preview GSI", "DP21 • 2.1 GB"),
        )
        val knownIds = known.map { it.id }.toSet()
        val extras = installed.filterNot { it in knownIds }.map { id ->
            GuestProfile(
                id = id,
                title = id,
                subtitle = "Özel GSI / Guest İmajı",
                installed = true,
                badge = "Kurulu",
            )
        }
        return (known + extras).sortedByDescending { it.installed }
    }

    suspend fun launchFullscreen(
        guest: String,
        refreshHz: Int,
        standby: Boolean,
        timeoutSec: Int,
        autoConfirm: Boolean,
    ): Pair<Int, String> {
        val safeGuest = guest.replace(Regex("[^a-zA-Z0-9_-]"), "")
        val sb = if (standby) 1 else 0
        val confirmCmd = if (autoConfirm) {
            "mkdir -p $BASE/run && touch $BASE/run/watchdog.confirm;"
        } else {
            "rm -f $BASE/run/watchdog.confirm;"
        }
        val cmd = """
            $confirmCmd
            ONEOS_GUEST=$safeGuest ONEOS_REFRESH_HZ=$refreshHz ONEOS_STANDBY=$sb ONEOS_TIMEOUT=$timeoutSec \
                /data/adb/ksu/bin/busybox setsid /system/bin/sh $BASE/bin/guest_start_fullscreen.sh \
                </dev/null >/dev/null 2>&1 &
            echo LAUNCHED=1
        """.trimIndent()
        return execSu(cmd)
    }

    suspend fun readBootStage(guest: String): String {
        val safeGuest = guest.replace(Regex("[^a-zA-Z0-9_-]"), "")
        val (_, out) = execSu("tail -n 45 $BASE/logs/fullscreen-$safeGuest.log 2>/dev/null || true")
        return when {
            out.contains("GUEST_BOOT_FAILED=") || out.contains("ERROR: Guest") -> "Hata: Container açılamadı"
            out.contains("PRESENTER_LIVE=1") || out.contains("ERVINOS_FULLSCREEN_ACTIVE=1") -> "120 Hz Zero-Copy Ekran Aktif"
            out.contains("ERVINOS_INSTANT_RESUME=1") -> "Anında Devam Ediliyor (<1sn)..."
            out.contains("READY after") -> "Tam Ekran Devralınıyor..."
            out.contains("UNLOCKED") || out.contains("Launcher") -> "Ana Ekran Hazırlanıyor..."
            out.contains("system_server") -> "system_server Başlatılıyor..."
            out.contains("SURFACEFLINGER") -> "İzole SurfaceFlinger & Camera2 Açılıyor..."
            out.contains("PIVOTED") -> "İzole Container Mount Edildi..."
            out.contains("Switching warm Standby") -> "Önceki ROM Kapatılıyor..."
            else -> "ErvinOS Container Hazırlanıyor..."
        }
    }

    suspend fun confirmSession(): Pair<Int, String> =
        execSu("mkdir -p $BASE/run && touch $BASE/run/watchdog.confirm && echo OK")

    suspend fun stopGuest(): Pair<Int, String> =
        execSu("rm -f $BASE/run/guest.name; /system/bin/sh $BASE/bin/guest_stop.sh")
}
