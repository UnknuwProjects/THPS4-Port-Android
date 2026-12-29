# Changelog

[English](CHANGELOG.md) · [Bahasa Indonesia](CHANGELOG.id.md) · [Español](CHANGELOG.es.md) · [Português](CHANGELOG.pt.md)

Apa yang berubah di tiap rilis publik THPS4 Android, yang terbaru di atas.

## 1.2.1 - 29 Desember 2026

- **Rasio aspek 4:3 diperbaiki.** Memilih 4:3 sekarang memberi gambar 4:3 yang benar, bukan gambar widescreen yang diperas. Mulai ulang game sekali sesudah mengganti rasio aspek.

## 1.2.0 - 7 Desember 2026

- **Model 3D kustom untuk character pack.** Satu pack bisa membawa modelnya sendiri untuk semua bagian skater: kepala, badan atas, kaki, body, sepatu, dan bentuk papan. Skater aslinya tidak pernah disentuh.
- **Override tekstur yang benar-benar nempel.** Pack bisa mengarahkan tekstur cat ulang skater bawaan ke gambarnya sendiri lewat head_texture, shirt_texture, pants_texture dan shoes_texture.
- **Converter model OBJ.** tools/model_converter.py mengubah OBJ Wavefront jadi model game, lengkap dengan grup tulang untuk animasi dan baking tekstur PNG. Lihat docs/MODS.md.
- **Contoh mod disertakan.** ModPohonSawit.zip adalah skater pohon sawit naik rakit batang kayu; ModContohLengkap.zip menunjukkan tekstur pelangi bernomor, bentuk badan yang diubah, dan suara skater kustom. Keduanya membawa panduannya sendiri di dalam.

## 1.1.0 - 30 November 2026

- **Bahasa Spanyol dan Portugis Brasil.** Seluruh game, semua 2.632 teks, plus panel dan launcher, sekarang berbahasa Spanyol dan Portugis Brasil di samping Inggris dan Indonesia.
- **Teks level diterjemahkan.** Dialog, nama dan deskripsi goal di semua level, 610 teks, ikut diterjemahkan.
- **Semua pengaturan tinggal di dalam game.** Pengaturan Port di menu Options memuat grafis, kontrol, pemetaan tombol, layout sentuh, musik, cheat dan tentang, di submenunya masing-masing.
- **Main Online dari menu game sendiri.** Buat atau gabung room bernama sebelum memilih skater, dengan pilihan Server atau LAN. Tanpa ketik alamat.
- **System Link, sampai 8 pemain** lewat LAN dan Wi-Fi. Tamu menekan Start sekali dan langsung masuk ke level host.
- **Dibangun untuk HP yang lebih lemah.** Preset low-end, resolusi dinamis dan cap 90 FPS.
- **Catatan crash.** Kalau game menutup sendiri, dia menulis catatan crash ke thps4.log dulu.
- **Salinan hasil paket ulang tidak bisa lagi jalan.** Game memeriksa tanda tangannya sendiri saat menyala dan berhenti kalau bukan yang resmi.

## 1.0.3 - 19 November 2026

- **Buka Semua Level sekarang bekerja.** Yang disetel adalah saklar yang sama dengan yang dipakai kode cheat bawaan game.
- **Cheat baru: Cash Tak Terbatas dan Pro Points Penuh.** Cash ditahan di 999.999, Pro Points di angka penuh 190. Pilihan tersimpan.
- **Kontrol sentuh berperilaku benar di game 2 pemain.** Tombol di layar tetap tampil untuk pemain yang membutuhkannya, masing-masing dengan transparansinya sendiri.
- **Mouse sekarang analog kanan yang sebenarnya**, dengan gerakan yang ditangkap penuh dan slider sensitivitas.
- **Panel menggulir dan bernavigasi** sebagaimana mestinya, termasuk dengan gamepad.
- **Pembaruan diunduh di dalam launcher**, dengan progress bar dan kecepatan langsung, lalu diserahkan ke installer HP.

## 1.0.2 - 19 November 2026

- **2P Online tidak lagi pecah di tengah sesi.** Game menunggu HP lawan, bukan menebak inputnya. Sesi hanya berakhir sesudah diam 20 detik, dan panel menampilkan alasannya.
- **Mengajak main cukup satu ketuk.** Tombol Salin untuk kode host dan IP, plus tombol Tempel di kolom isian kode.
- **Mode 30 FPS tidak mengubah kecepatan game.** Yang dibatasi hanya yang tampil di layar, bukan game-nya. Meter FPS menghitung frame yang benar-benar sampai ke layar.
- **Pengaturan cheat tersimpan** antar sesi.

## 1.0.1 - 19 November 2026

- **Layar hitam di HP Vulkan 1.1 diperbaiki**, contohnya Galaxy S9. Renderer menuntut fungsi Vulkan 1.2 yang tidak pernah dipakai; sekarang berpegang pada baseline Vulkan 1.1.

## 1.0.0 - 19 November 2026

Rilisan publik pertama.

- Game penuh: career, free skate, create-a-skater, split-screen 2P. Data game tidak disertakan; port membaca data game atau ISO milikmu dari folder THPS4.
- **Launcher: Impor ISO** menemukan ISO di penyimpananmu dan memindahkannya ke folder THPS4.
- **Pengaturan Port di dalam game**, di menu Options bawaan: grafis, bahasa, kredit.
- **Terjemahan Indonesia penuh**, 2.632 teks, plus Inggris.
- Panel pengaturan dan overlay performa (L3+R3): FPS, GPU, CPU, RAM, baterai.
- Dukungan mod: character pack, texture pack, musik kustom.
- Panel cheat dengan 19 cheat bawaan game plus unlock extras.
- Perlindungan save: save yang dibuat dengan skater mod tetap bisa dimuat sesudah mod-nya dihapus.
- Multiplayer System Link plus 2P Online eksperimental.
