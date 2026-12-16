package com.ervinos.launcher

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.CameraAlt
import androidx.compose.material.icons.rounded.CheckCircle
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.PowerSettingsNew
import androidx.compose.material.icons.rounded.Refresh
import androidx.compose.material.icons.rounded.Security
import androidx.compose.material.icons.rounded.Speed
import androidx.compose.material.icons.rounded.Storage
import androidx.compose.material.icons.rounded.TouchApp
import androidx.compose.material.icons.rounded.VolumeUp
import androidx.compose.material.icons.rounded.Wifi
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

private val HyperBlue = Color(0xFF2B6CF6)
private val HyperBlueLight = Color(0xFF5A92FF)
private val HyperGreen = Color(0xFF18A96A)
private val HyperAmber = Color(0xFFF59E0B)
private val HyperRed = Color(0xFFEF4444)

class MainActivity : ComponentActivity() {
    private var isResumedState = mutableStateOf(true)

    override fun onResume() {
        super.onResume()
        isResumedState.value = true
    }

    override fun onPause() {
        super.onPause()
        isResumedState.value = false
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Lock exact 120 Hz Display.Mode so HyperOS 3 keeps AMOLED at 120 Hz during transition
        val mode120 = display?.supportedModes?.maxByOrNull { it.refreshRate }
        window.attributes = window.attributes.apply {
            preferredRefreshRate = mode120?.refreshRate ?: 120f
            if (mode120 != null) {
                preferredDisplayModeId = mode120.modeId
            }
        }
        enableEdgeToEdge()
        setContent {
            val dark = isSystemInDarkTheme()
            val scheme = if (dark) {
                darkColorScheme(
                    primary = HyperBlueLight,
                    background = Color(0xFF0A0D12),
                    surface = Color(0xFF151922),
                    surfaceVariant = Color(0xFF1E2431),
                    onBackground = Color(0xFFF3F6FC),
                    onSurface = Color(0xFFF3F6FC),
                )
            } else {
                lightColorScheme(
                    primary = HyperBlue,
                    background = Color(0xFFF4F6FA),
                    surface = Color(0xFFFFFFFF),
                    surfaceVariant = Color(0xFFEBF0F8),
                    onBackground = Color(0xFF111827),
                    onSurface = Color(0xFF111827),
                )
            }
            MaterialTheme(colorScheme = scheme) {
                ErvinOsApp(
                    dark = dark,
                    isAppResumed = isResumedState.value,
                    onEnterFullscreen = { moveTaskToBack(true) },
                )
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ErvinOsApp(
    dark: Boolean,
    isAppResumed: Boolean,
    onEnterFullscreen: () -> Unit,
) {
    val scope = rememberCoroutineScope()
    var status by remember { mutableStateOf(ErvinStatus()) }
    var selectedGuest by remember { mutableStateOf("aosp16-bp2a") }
    var refreshHz by remember { mutableIntStateOf(120) }
    var standbyEnabled by remember { mutableStateOf(true) }
    var autoConfirm by remember { mutableStateOf(false) }
    var timeoutSec by remember { mutableIntStateOf(60) }
    var isLaunching by remember { mutableStateOf(false) }
    var isStopping by remember { mutableStateOf(false) }
    var launchStage by remember { mutableStateOf("ErvinOS Hazırlanıyor...") }
    var feedbackMsg by remember { mutableStateOf<String?>(null) }

    fun refreshStatus() {
        scope.launch {
            status = RootShell.probeStatus()
        }
    }

    LaunchedEffect(isAppResumed) {
        if (!isAppResumed) return@LaunchedEffect
        status = RootShell.probeStatus()
        while (isAppResumed) {
            delay(4000)
            if (!isLaunching && !isStopping && isAppResumed) {
                status = RootShell.probeStatus()
            }
        }
    }

    val cardBg = MaterialTheme.colorScheme.surface
    val subtleBorder = if (dark) Color.White.copy(alpha = 0.07f) else Color.Black.copy(alpha = 0.06f)
    val secondaryText = if (dark) Color(0xFF9CA3AF) else Color(0xFF6B7280)

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(MaterialTheme.colorScheme.background)
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 20.dp, vertical = 16.dp),
            verticalArrangement = Arrangement.spacedBy(16.dp),
        ) {
            // Top HyperOS Header
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            text = "ErvinOS",
                            fontSize = 30.sp,
                            fontWeight = FontWeight.Bold,
                            letterSpacing = (-0.5).sp,
                            color = MaterialTheme.colorScheme.onBackground,
                        )
                        Spacer(Modifier.width(8.dp))
                        Box(
                            modifier = Modifier
                                .clip(RoundedCornerShape(10.dp))
                                .background(HyperBlue.copy(alpha = 0.14f))
                                .padding(horizontal = 8.dp, vertical = 3.dp)
                        ) {
                            Text(
                                text = "v2.2",
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                                color = if (dark) HyperBlueLight else HyperBlue,
                            )
                        }
                    }
                    Text(
                        text = "Containerized Multi-OS • Redmi Note 15 Pro 4G",
                        fontSize = 13.sp,
                        color = secondaryText,
                    )
                }
                IconButton(onClick = { refreshStatus() }) {
                    Icon(
                        imageVector = Icons.Rounded.Refresh,
                        contentDescription = "Yenile",
                        tint = MaterialTheme.colorScheme.onBackground,
                    )
                }
            }

            // Safety & Root Status Strip
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                StatusPill(
                    icon = Icons.Rounded.Security,
                    label = if (status.hasRoot) "Root Hazır • Zero-Brick" else "Root Bekleniyor",
                    color = if (status.hasRoot) HyperGreen else HyperAmber,
                    modifier = Modifier.weight(1f),
                )
                StatusPill(
                    icon = Icons.Rounded.Memory,
                    label = if (status.isWarmStandby) {
                        val ram = if (status.guestRamMb > 0) " • ${status.guestRamMb} MB" else ""
                        "Standby: ${status.activeGuest}$ram"
                    } else {
                        val installedCount = status.profiles.count { it.installed }
                        "$installedCount ROM Kurulu • Kapalı"
                    },
                    color = if (status.isWarmStandby) HyperAmber else secondaryText,
                    modifier = Modifier.weight(1f),
                )
            }

            // Hero Launch Card (HyperOS rounded container)
            Surface(
                shape = RoundedCornerShape(28.dp),
                color = cardBg,
                modifier = Modifier
                    .fillMaxWidth()
                    .border(1.dp, subtleBorder, RoundedCornerShape(28.dp)),
            ) {
                Column(
                    modifier = Modifier.padding(22.dp),
                    verticalArrangement = Arrangement.spacedBy(14.dp),
                ) {
                    val activeProfile = status.profiles.find { it.id == selectedGuest }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = activeProfile?.title ?: selectedGuest,
                                fontSize = 20.sp,
                                fontWeight = FontWeight.Bold,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                text = "${refreshHz} Hz 4-Fence EGL • ${if (standbyEnabled) "Standby (<1sn)" else "Tam Kapatma"}",
                                fontSize = 13.sp,
                                color = secondaryText,
                            )
                        }
                        Box(
                            modifier = Modifier
                                .size(44.dp)
                                .clip(CircleShape)
                                .background(
                                    Brush.linearGradient(listOf(HyperBlue, HyperBlueLight))
                                ),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(
                                imageVector = Icons.Rounded.Speed,
                                contentDescription = null,
                                tint = Color.White,
                                modifier = Modifier.size(22.dp),
                            )
                        }
                    }

                    val canLaunch = status.hasRoot && status.runtimeInstalled &&
                        (activeProfile?.installed == true)
                    val isSameWarmGuest = status.isWarmStandby && status.activeGuest == selectedGuest

                    Button(
                        onClick = {
                            if (!canLaunch) return@Button
                            isLaunching = true
                            feedbackMsg = null
                            launchStage = if (isSameWarmGuest) {
                                "Anında Devam Ediliyor (<1sn)..."
                            } else if (status.isWarmStandby) {
                                "Önceki ROM Kapatılıp ${activeProfile?.title ?: selectedGuest} Açılıyor..."
                            } else {
                                "${activeProfile?.title ?: selectedGuest} Başlatılıyor..."
                            }
                            scope.launch {
                                RootShell.launchFullscreen(
                                    guest = selectedGuest,
                                    refreshHz = refreshHz,
                                    standby = standbyEnabled,
                                    timeoutSec = timeoutSec,
                                    autoConfirm = autoConfirm,
                                )
                                val maxTicks = if (isSameWarmGuest) 6 else 135
                                repeat(maxTicks) {
                                    delay(1500)
                                    launchStage = RootShell.readBootStage(selectedGuest)
                                    if (launchStage.contains("Aktif")) {
                                        isLaunching = false
                                        onEnterFullscreen()
                                        return@launch
                                    }
                                    if (launchStage.startsWith("Hata:")) {
                                        isLaunching = false
                                        feedbackMsg = launchStage
                                        status = RootShell.probeStatus()
                                        return@launch
                                    }
                                }
                                isLaunching = false
                                status = RootShell.probeStatus()
                            }
                        },
                        enabled = canLaunch && !isLaunching && !isStopping,
                        shape = RoundedCornerShape(20.dp),
                        colors = ButtonDefaults.buttonColors(
                            containerColor = HyperBlue,
                            contentColor = Color.White,
                        ),
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(56.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Rounded.PlayArrow,
                            contentDescription = null,
                            modifier = Modifier.size(22.dp),
                        )
                        Spacer(Modifier.width(8.dp))
                        Text(
                            text = if (isSameWarmGuest) {
                                "ErvinOS'a Anında Geç (<1sn)"
                            } else if (status.isWarmStandby) {
                                "${activeProfile?.title ?: selectedGuest} Geçiş Yap"
                            } else {
                                "${activeProfile?.title ?: selectedGuest} Başlat"
                            },
                            fontSize = 16.sp,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }

                    AnimatedVisibility(visible = status.isWarmStandby) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(10.dp),
                        ) {
                            OutlinedButton(
                                onClick = {
                                    scope.launch {
                                        RootShell.confirmSession()
                                        feedbackMsg = "60sn zamanlayıcı devre dışı bırakıldı (Ses+ & Ses- 3sn her zaman aktif)."
                                    }
                                },
                                shape = RoundedCornerShape(16.dp),
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(Icons.Rounded.CheckCircle, null, Modifier.size(16.dp))
                                Spacer(Modifier.width(6.dp))
                                Text("Oturumu Onayla", fontSize = 13.sp)
                            }
                            OutlinedButton(
                                onClick = {
                                    isStopping = true
                                    scope.launch {
                                        RootShell.stopGuest()
                                        delay(800)
                                        status = RootShell.probeStatus()
                                        isStopping = false
                                        feedbackMsg = "ErvinOS tamamen kapatıldı; tüm RAM ve mount'lar serbest."
                                    }
                                },
                                shape = RoundedCornerShape(16.dp),
                                colors = ButtonDefaults.outlinedButtonColors(contentColor = HyperRed),
                                modifier = Modifier.weight(1f),
                            ) {
                                Icon(Icons.Rounded.PowerSettingsNew, null, Modifier.size(16.dp))
                                Spacer(Modifier.width(6.dp))
                                Text("Tam Kapat", fontSize = 13.sp)
                            }
                        }
                    }

                    feedbackMsg?.let { msg ->
                        Text(
                            text = msg,
                            fontSize = 12.sp,
                            color = HyperGreen,
                            fontWeight = FontWeight.Medium,
                        )
                    }
                }
            }

            // Guest OS Profiles Card
            SectionCard(title = "İşletim Sistemi Profilleri", cardBg = cardBg, border = subtleBorder) {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    status.profiles.forEach { profile ->
                        val selected = profile.id == selectedGuest
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(18.dp))
                                .background(
                                    if (selected) HyperBlue.copy(alpha = 0.12f)
                                    else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f)
                                )
                                .border(
                                    width = if (selected) 1.5.dp else 0.dp,
                                    color = if (selected) HyperBlue else Color.Transparent,
                                    shape = RoundedCornerShape(18.dp),
                                )
                                .clickable { selectedGuest = profile.id }
                                .padding(horizontal = 14.dp, vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = profile.title,
                                    fontSize = 15.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = MaterialTheme.colorScheme.onSurface,
                                )
                                Text(
                                    text = profile.subtitle,
                                    fontSize = 12.sp,
                                    color = secondaryText,
                                )
                            }
                            Spacer(Modifier.width(8.dp))
                            Box(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(10.dp))
                                    .background(
                                        if (profile.installed) HyperGreen.copy(alpha = 0.15f)
                                        else secondaryText.copy(alpha = 0.14f)
                                    )
                                    .padding(horizontal = 9.dp, vertical = 4.dp)
                            ) {
                                Text(
                                    text = profile.badge,
                                    fontSize = 11.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = if (profile.installed) HyperGreen else secondaryText,
                                )
                            }
                        }
                    }
                }
            }

            // Display & Safety Settings Card
            SectionCard(title = "Ekran & Güvenlik Ayarları", cardBg = cardBg, border = subtleBorder) {
                Column(verticalArrangement = Arrangement.spacedBy(14.dp)) {
                    Text("Yenileme Hızı", fontSize = 13.sp, color = secondaryText)
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        listOf(60, 90, 120).forEach { hz ->
                            val active = refreshHz == hz
                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .clip(RoundedCornerShape(14.dp))
                                    .background(
                                        if (active) HyperBlue
                                        else MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f)
                                    )
                                    .clickable { refreshHz = hz }
                                    .padding(vertical = 10.dp),
                                contentAlignment = Alignment.Center,
                            ) {
                                Text(
                                    text = "$hz Hz",
                                    fontSize = 14.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = if (active) Color.White else MaterialTheme.colorScheme.onSurface,
                                )
                            }
                        }
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text("Standby (<1sn Anında Dönüş)", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                            Text("HyperOS 3'e dönerken container'ı RAM'de sıcak tutar", fontSize = 12.sp, color = secondaryText)
                        }
                        Switch(
                            checked = standbyEnabled,
                            onCheckedChange = { standbyEnabled = it },
                            colors = SwitchDefaults.colors(checkedTrackColor = HyperBlue),
                        )
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text("Otomatik Zamanlayıcıyı Kapat", fontSize = 14.sp, fontWeight = FontWeight.Medium)
                            Text("60sn geri dönüşü kapatır (Ses+ & Ses- 3sn her zaman aktif!)", fontSize = 12.sp, color = secondaryText)
                        }
                        Switch(
                            checked = autoConfirm,
                            onCheckedChange = { autoConfirm = it },
                            colors = SwitchDefaults.colors(checkedTrackColor = HyperBlue),
                        )
                    }
                }
            }

            // Hardware Bridges Matrix
            SectionCard(title = "Donanım Köprüleri", cardBg = cardBg, border = subtleBorder) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    BridgeChip(Icons.Rounded.Speed, "120Hz 4-Fence EGL", status.runtimeInstalled)
                    BridgeChip(Icons.Rounded.TouchApp, "10-Parmak Dokunmatik", status.runtimeInstalled)
                    BridgeChip(Icons.Rounded.CameraAlt, "Camera2 (Arka+Ön)", status.hasCameraBridge)
                    BridgeChip(Icons.Rounded.Storage, "İzole Depolama", status.runtimeInstalled)
                    BridgeChip(Icons.Rounded.Wifi, "Wi-Fi + DNS", status.hasNetAgent)
                    BridgeChip(Icons.Rounded.VolumeUp, "AAudio Ses", status.hasAudioSink)
                }
            }

            // Zero-Brick Safety Footer
            Text(
                text = "Acil Çıkış: Ses Açma + Ses Kısma tuşlarına 3 sn basılı tutarak <16 ms içinde HyperOS 3'e dönebilirsiniz. Tüm dosyalar yalnızca /data/adb/oneos-mi/ altında yaşar.",
                fontSize = 11.5.sp,
                lineHeight = 16.sp,
                color = secondaryText,
                modifier = Modifier.padding(horizontal = 4.dp, vertical = 4.dp),
            )
            Spacer(Modifier.height(12.dp))
        }

        // HyperOS-Style Fullscreen Loading Overlay (during boot / stop)
        AnimatedVisibility(
            visible = isLaunching || isStopping,
            modifier = Modifier.fillMaxSize(),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(
                        if (dark) Color(0xEA0A0D12) else Color(0xECF4F6FA)
                    ),
                contentAlignment = Alignment.Center,
            ) {
                Surface(
                    shape = RoundedCornerShape(30.dp),
                    color = cardBg,
                    modifier = Modifier
                        .padding(horizontal = 32.dp)
                        .border(1.dp, subtleBorder, RoundedCornerShape(30.dp)),
                ) {
                    Column(
                        modifier = Modifier.padding(horizontal = 32.dp, vertical = 30.dp),
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(16.dp),
                    ) {
                        HyperOsSpinner(size = 64.dp, strokeWidth = 5.dp)
                        Text(
                            text = if (isStopping) "ErvinOS Kapatılıyor..." else "ErvinOS",
                            fontSize = 20.sp,
                            fontWeight = FontWeight.Bold,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                        Text(
                            text = if (isStopping) "Container cgroup ve mount'lar temizleniyor" else launchStage,
                            fontSize = 13.sp,
                            color = secondaryText,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun SectionCard(
    title: String,
    cardBg: Color,
    border: Color,
    content: @Composable () -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(24.dp),
        color = cardBg,
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, border, RoundedCornerShape(24.dp)),
    ) {
        Column(
            modifier = Modifier.padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Text(
                text = title,
                fontSize = 15.sp,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            content()
        }
    }
}

@Composable
private fun StatusPill(
    icon: ImageVector,
    label: String,
    color: Color,
    modifier: Modifier = Modifier,
) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(16.dp))
            .background(color.copy(alpha = 0.12f))
            .padding(horizontal = 12.dp, vertical = 9.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(icon, null, tint = color, modifier = Modifier.size(16.dp))
        Spacer(Modifier.width(6.dp))
        Text(
            text = label,
            fontSize = 12.sp,
            fontWeight = FontWeight.SemiBold,
            color = color,
            maxLines = 1,
        )
    }
}

@Composable
private fun BridgeChip(icon: ImageVector, label: String, active: Boolean) {
    val tint = if (active) HyperGreen else Color(0xFF9CA3AF)
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(14.dp))
            .background(tint.copy(alpha = 0.12f))
            .padding(horizontal = 10.dp, vertical = 7.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(icon, null, tint = tint, modifier = Modifier.size(15.dp))
        Spacer(Modifier.width(6.dp))
        Text(label, fontSize = 12.sp, fontWeight = FontWeight.Medium, color = tint)
    }
}
