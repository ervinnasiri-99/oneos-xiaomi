# oneos-xiaomi

**Xiaomi Redmi Note 15 Pro 4G (`charoite` / `25100RA69G`, MediaTek `MT6789` / Mali-G57 MC2, HyperOS 3 / Android 16 / GKI 6.12)** için **%100 sıfır-brick, bölüm flash'lamayan** containerized multi-OS switcher ve host kontrol aracı.

Mimari referans: [`fahadalijaved/OneOS`](https://github.com/fahadalijaved/OneOS/) (MIT / GPL uyumlu açık kaynak konseptler; Xiaomi HyperOS 3 / MediaTek MT6789 için sıfırdan temiz port).

## Sıfır-Brick Güvenlik Kuralları
1. **Hiçbir disk bölümüne dokunulmaz:** `fastboot`, `dd` blok yazma, `boot` / `init_boot` / `super` / `vendor` / `vbmeta` / `persist` / `nvram` / `lk` değişiklikleri yasaktır.
2. **Host sistem salt-okunur kalır:** `/system`, `/vendor`, `/product`, `/system_ext`, `/odm` asla R/W mount edilmez.
3. **Tek klasör kuralı:** Tüm container dosyaları, overlay'ler, script'ler ve loglar yalnızca `/data/adb/oneos-mi/` altında yaşar. Tek bir `rm -rf /data/adb/oneos-mi` + yeniden başlatma cihazı %100 fabrika durumuna döndürür.
4. **Kalıcı boot hook yok:** İlk onaylı stabil sürüme kadar `post-fs-data.d` / `service.d` içine otomatik başlayan script konulmaz.
5. **Gizlilik:** IMEI, seri numarası, IP, MAC, SSID veya kişisel veriler tüm log ve raporlardan otomatik maskelenir.

## Hızlı Başlangıç

```bash
# 1. Salt-okunur cihaz ve çekirdek denetimi
cargo run -- audit

# 2. Cihaz runtime betiklerini /data/adb/oneos-mi/bin/ altına dağıt (SHA-256 doğrulamalı)
cargo run -- deploy

# 3. Faz 1: Host ekranına dokunmadan izole BinderFS + VirtualDisplay testi
cargo run -- start aosp16 --mode virtual

# 4. Log ve ekran görüntüsü çekme
cargo run -- logs
cargo run -- screenshot

# 5. Durdurma veya eksiksiz temizlik
cargo run -- stop
cargo run -- cleanup
```

## Doğrulanan Durum (`charoite`, HyperOS 3 / Android 16 / SELinux `Enforcing`)
- **Faz 0 (Tamamlandı):** Salt-okunur donanım/çekirdek/HAL denetimi (`oneos-mi audit`).
- **Faz 1 & 1.5 (Tamamlandı — Sıfır Reboot):**
  - İzole `binderfs`, özel `unshare -m` + `pivot_root`, izole `/dev/socket` (`oneos-prop-sink`), `u:r:bpfloader:s0` izole `bpffs` (`oneos-bpf-clone`), RAM-içi izole `KeyStore2` / `apexservice` (`oneos-apex-stub`), `u:r:hal_graphics_allocator_default:s0` Mali-G57 GPU allocator ve sıfır-donanım-temaslı `oneos-headless-composer3`.
  - AOSP 16 (`BP2A.250605.031.A3`) izole konteyneri **253 aktif servis**, `FinishBooting`, `com.android.systemui`, `com.android.settings` ve canlı `1080×2392` `screencap -p` çıktısıyla host HyperOS 3'e dokunmadan doğrulandı.
- **Faz 2 (Sırada):** Çift güvenlik watchdog'u (`Ses+ & Ses-` 3 sn donanım tuşu + 60 sn otomatik geri dönüş) ve host servislerini kapatmayan tam ekran görüntü devri.

Detaylı güvenlik politikası için [SECURITY.md](SECURITY.md) dosyasına bakın.
