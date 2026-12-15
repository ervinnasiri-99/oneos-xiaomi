# ErvinOS (`oneos-xiaomi`)

**ErvinOS**, **Xiaomi Redmi Note 15 Pro 4G (`charoite` / `25100RA69G`, MediaTek `MT6789` / Mali-G57 MC2, HyperOS 3 / Android 16 / GKI 6.12)** için geliştirilmiş **%100 sıfır-brick, bölüm flash'lamayan**, **120 Hz sıfır-kopya DMA-BUF**, **10-parmak çoklu dokunmatik** ve **`<1 sn` Standby hızlı geçiş** destekli containerized multi-OS motorudur.

> Mimari ilham / referans: [`fahadalijaved/OneOS`](https://github.com/fahadalijaved/OneOS/) (MIT / açık kaynak konseptler; Xiaomi HyperOS 3 / MediaTek MT6789 için sıfırdan temiz port ve **ErvinOS** markalaması).

## Sıfır-Brick Güvenlik Kuralları
1. **Hiçbir disk bölümüne dokunulmaz:** `fastboot`, `dd` blok yazma, `boot` / `init_boot` / `super` / `vendor` / `vbmeta` / `persist` / `nvram` / `lk` değişiklikleri yasaktır. Guest container içinden tüm host `/dev/block/*` düğümleri gizlenir.
2. **Host sistem salt-okunur kalır:** `/system`, `/vendor`, `/product`, `/system_ext`, `/odm` asla R/W mount edilmez.
3. **Tek klasör kuralı:** Tüm container dosyaları, overlay'ler, script'ler ve loglar yalnızca `/data/adb/oneos-mi/` altında yaşar. Tek bir `rm -rf /data/adb/oneos-mi` + yeniden başlatma cihazı %100 fabrika durumuna döndürür.
4. **Kalıcı boot hook yok:** İlk onaylı stabil sürüme kadar `post-fs-data.d` / `service.d` içine otomatik başlayan script konulmaz.
5. **Çift güvenlik watchdog'u:** `Ses Açma + Ses Kısma` 3 sn donanım tuşu + 60 sn otomatik geri dönüş zamanlayıcısı (`oneos-mi confirm` ile sınırsız oturum, donanım tuşu her zaman aktif).
6. **Gizlilik:** IMEI, seri numarası, IP, MAC, SSID veya kişisel veriler tüm log ve raporlardan otomatik maskelenir.

## Hızlı Başlangıç

```bash
# 1. Salt-okunur cihaz ve çekirdek denetimi
oneos-mi audit

# 2. Tüm POSIX betikleri + 9 ARM64 native yardımcıyı SHA-256 doğrulamalı dağıt
oneos-mi deploy --repo .

# 3. Faz 2 v2: Zero-Stop 120 Hz DMA-BUF + 10-parmak dokunmatik tam ekran (varsayılan: <1sn Standby)
oneos-mi start aosp16-bp2a --mode fullscreen --hz 120 --timeout 60

# 4. Oturumu onayla (60 sn geri sayımı kapatır, Vol+&Vol- 3sn aktif kalır)
oneos-mi confirm

# 5. Tam Kapat (Standby'daki konteyneri ve RAM'i tamamen boşaltır) veya temizlik
oneos-mi stop
oneos-mi cleanup --yes
```

## Doğrulanan Durum (`charoite`, HyperOS 3 / Android 16 / SELinux `Enforcing`)
- **Faz 0 (Tamamlandı):** Salt-okunur donanım/çekirdek/HAL denetimi (`oneos-mi audit`).
- **Faz 1 & 1.5 (Tamamlandı — Sıfır Reboot):**
  - İzole `binderfs`, `unshare -m` + `pivot_root`, `/dev/block` izolasyonu (loop FRP sandbox), `/dev/socket` (`oneos-prop-sink` + `lmkd` emici), `u:r:bpfloader:s0` `bpffs` klonlayıcı (`oneos-bpf-clone`), gerçek BoringSSL AES-256-GCM yazılım `KeyStore2` (`oneos-apex-stub`), `User 0` kilidi açık (`State: RUNNING_UNLOCKED`), **261 servis** ve `QuickstepLauncher`.
- **Faz 2 v2 (Canlı Doğrulamada):**
  - **Sıfır-Kopya 120/90/60 Hz DMA-BUF:** `oneos-headless-composer3` (`clientTarget` → `SCM_RIGHTS`) → `oneos-display-presenter` (`AHardwareBuffer_createFromHandle` `CLONE=3`, `gpu_stride=1088`, `dmabuf_clone=ok`).
  - **120 Hz 10-Parmak Multi-Touch:** `oneos-touch-router` (Goodix MT Protocol B, `EVIOCGRAB`) → `oneos-input-injector` (doğrudan guest `IInputManager` Binder tx 11).
  - **`<1 sn` Standby / Hızlı Geçiş + Tam Kapat:** `standby_detach.sh` + `guest_stop.sh`.
- **Faz 3 (Sırada):** HyperOS-stili **ErvinOS** Kotlin/Jetpack Compose Companion APK + PixelOS (GApps), ColorOS 15 ve One UI 7 profilleri.

Detaylı güvenlik politikası için [SECURITY.md](SECURITY.md) dosyasına bakın.
