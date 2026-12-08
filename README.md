# Lilpray Notch Lite

Notch kecil di tengah atas layar Windows yang hanya menampilkan dua hal:
**jam** dan **sedang mendengarkan apa**. Versi ringan dari Smart Notch
(Microsoft Store, sekitar 400,7 MB, Electron) — dibuat dari nol dengan
C++ native, tanpa Electron, tanpa Chromium, tanpa installer, tanpa akun,
tanpa internet.

> Repo GitHub resmi Smart Notch (`Avenger11764/Smart-notch`) sudah dicek:
> isinya hanya dokumen dan screenshot, source aplikasinya disimpan privat.
> Proyek ini **bukan** klon/fork dari kode tersebut — desain dan kode
> ditulis sendiri dari nol, hanya fungsinya yang setara untuk 2 fitur ini.

## Fitur

- **Jam:** `HH:MM` di mode kecil, `HH:MM:SS` + tanggal di mode besar.
- **Now Playing (SMTC Windows):** judul, artis, album, nama aplikasi sumber
  (Spotify, Apple Music, Chrome, Edge, VLC, dan pemutar lain yang terdaftar
  di System Media Transport Controls), status play/pause, progress bar,
  waktu elapsed dan remaining (`03:13` / `-01:03`), artwork 62x62.
- **Kontrol:** Prev / Play-Pause / Next, diklik langsung di notch.
- **Tray icon:** klik kanan untuk `Jalankan saat startup` dan `Keluar`;
  double-click tray untuk membuka/menutup notch.
- **Startup (opsional, default OFF):** hanya ditulis ke
  `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` saat user memilih
  menu tray tersebut.

## Desain mengikuti Nusa

Desain mengikuti [Nusa](https://rama2555.github.io/nusa/) — bukan desain
generik. Token desainnya:

| Token | Nilai |
|---|---|
| Background notch | Hitam pekat `#000000` |
| Font | `Segoe UI Variable Text`, fallback `Segoe UI`, sans-serif |
| Teks | Putih; teks sekunder `rgba(255,255,255,.5)` |
| Ukuran expanded (Music) | `420 x 140 px`, radius sudut `32 px` |
| Ukuran collapsed | `320 x 40 px` |
| Ring indikator | Hijau `#30C759` saat Playing, abu-abu saat Paused |
| Equalizer | 5 bar putih, 2 px, animasi naik-turun saat Playing, diam saat Paused |
| Progress bar | Tinggi `4 px`, background `rgba(255,255,255,.22)`, fill putih |
| Artwork | `62 x 62 px`, sudut membulat `~8 px`; kalau gagal, kotak abu-abu gelap |
| Kontrol | Ikon putih `17 px`, berjajar di tengah bawah, jarak antar tombol `~45 px` |
| Animasi expand/collapse | Spring `cubic-bezier(.34,1.32,.5,1)`, ~300 ms, lebar/tinggi diinterpolasi (bukan lompat instan) |
| Aksen gradient | `#19B8FF -> #2D5BFF -> #7B4BFF` hanya untuk glow/aksen kecil bila perlu; **tidak** dipakai untuk background notch |

Perbedaan yang sengaja dibuat dari Nusa (agar tetap bersih, hanya 1 panel):

- Header expanded memakai format tanggal Inggris singkat seperti contoh
  Nusa: `Fri 20 Nov 2026` + jam bold di tengah atas.
- Dots pagination **dihilangkan**: hanya ada 1 panel, dan baris bawah
  sudah dipakai kontrol Prev / Play-Pause / Next.
- Gradient biru-ungu **tidak dipakai** di v1 — notch tetap hitam polos.
- Ring hijau di sini bukan progress lagu, melainkan indikator Playing/
  Paused (penuh hijau saat Playing, abu-abu saat Paused).

## Cara pakai

1. Jalankan `LilprayNotchLite.exe`. Notch muncul di tengah atas layar.
2. Arahkan mouse ke notch (atau klik) untuk membuka tampilan besar.
3. Klik Prev / Play-Pause / Next untuk mengontrol pemutar yang sedang jalan.
4. Gerakkan mouse keluar dari notch — notch mengecil lagi setelah 1,5 detik.
5. Klik kanan ikon di system tray untuk startup otomatis atau keluar.

## Cara build

### Via GitHub Actions (disarankan)

Push ke branch `main` (atau jalankan manual via `workflow_dispatch`),
workflow `.github/workflows/build.yml` akan compile dengan MSVC di
`windows-latest` dan mengunggah artifact `lilpray-notch-lite-exe` berisi
`LilprayNotchLite.exe`.

### Lokal di Windows

Butuh Visual Studio / Build Tools dengan MSVC + **Windows SDK 10.0.19041
atau lebih baru** (dipakai `AppInfo::GetFromAppUserModelId`), lalu dari
Developer Command Prompt:

```bat
cl.exe /nologo /EHsc /std:c++17 /O2 /MT /DUNICODE /D_UNICODE /FeLilprayNotchLite.exe main.cpp /link /SUBSYSTEM:WINDOWS windowsapp.lib gdiplus.lib user32.lib gdi32.lib shell32.lib ole32.lib advapi32.lib
```

Satu file `main.cpp` saja, tanpa library eksternal.

## Repo tujuan (penting)

Proyek ini **belum punya repo**. Saat tahap push nanti, buat **repo baru
yang terpisah** dengan nama yang disarankan `lilpray-notch-lite`, lalu push
file-file di sini ke repo baru tersebut.

**Jangan** push ke repo lama manapun — misalnya `apriandri/u-music` atau
repo lilpray music lainnya. Itu proyek yang berbeda.

## Target ukuran / RAM

| | Target |
|---|---|
| Ukuran exe | < 2 MB (`/MT`, static CRT, tanpa runtime tambahan) |
| RAM idle | < 15 MB |

Angka di atas adalah target desain; hasil pastinya baru bisa dipastikan
setelah build pertama di GitHub Actions dan dites di Windows.

## Batasan v1

- **Monitor utama saja.** Posisi notch dihitung dari layar utama
  (`GetSystemMetrics(SM_CXSCREEN)`); multi-monitor belum didukung penuh.
- **SMTC butuh Windows 10 17763+.** Di Windows yang lebih lama, Now Playing
  tidak muncul (jam tetap jalan).
- **Artwork tergantung aplikasi media.** Ada pemutar yang tidak menyediakan
  thumbnail lewat SMTC — saat itu tampil kotak abu-abu gelap, bukan crash.
- **Nama aplikasi sumber** diambil dari `AppInfo::GetFromAppUserModelId`;
  untuk aplikasi non-packaged (misalnya Chrome/VLC klasik) dipakai
  pemetaan nama yang dikenal, kalau tidak dikenal dipakai AUMID yang
  dibersihkan.
- Notch tidak bisa di-drag (posisi tetap tengah atas) dan tidak ada
  pengaturan ukuran/tema di v1.
- Belum ada lirik, widget lain, Ask/Translate, volume, atau Bluetooth —
  sengaja, sesuai permintaan: hanya jam + Now Playing.
