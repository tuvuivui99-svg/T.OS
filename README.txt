====================================================================
T.OS - TONG HOP SAN PHAM DU AN (ESP32-S3 + RUST GATEWAY + ANDROID)
====================================================================

Cau truc thu muc:

1. 1_Firmware_ESP32S3\
   - Firmware da build cho man hinh ESP32-S3 2.8" LCD (Sakuga VFX White Paper UI,
     tu dong goi y video YouTube ngau nhien, chong giat lag -220ms).
   - Cac file binary:
     * bootloader.bin        (0x0)
     * partition-table.bin   (0x8000)
     * ota_data_initial.bin  (0xd000)
     * xiaozhi.bin           (0x20000)
     * generated_assets.bin  (0x800000)
   - Cach nap nhanh:
     Nhan dup chay file "nap_firmware.bat" de tu dong quet va chon cong COM
     (hoac truyen truc tiep qua tham so: nap_firmware.bat COM27).

2. 2_Server_Rust\
   - Server Gateway 100% Rust doc lap (HTTP 0.0.0.0:8765, UDP Discovery 8764),
     tach rieng 2 luong giai ma (xiaozhi_yt_audio.s16 + xiaozhi_yt_video.mjpeg)
     de truyen muot 15 FPS / 24 kHz PCM ve ESP32-S3.
   - Cach chay nhanh:
     Nhan dup chay file "chay_server_rust.bat" (can co san yt-dlp va ffmpeg
     trong PATH he thong).
   - File kem theo: rust_video_server.exe, index.html, Cargo.toml, src\main.rs,
     app-debug.apk (ban phuc vu qua web).

3. 3_APK_Android\
   - T_OS_Companion.apk (va ban goc app-debug.apk) cho dien thoai Android.
   - Giao dien Sakuga VFX White Paper UI, tab Quet & Ket noi thiet bi ESP32.
   - Cach cai: Chep file .apk vao dien thoai Android va cai dat truc tiep.

4. 4_Ma_Nguon_OS_Chinh\
   - Cac file ma nguon C/C++ chinh cua he dieu hanh T.OS tren ESP32-S3
     (luu tru de tham khao / chinh sua):
     * smart_os_manager.h / smart_os_manager.cc
     * sesame_face_display.h / sesame_face_display.cc
     * companion_service.h / companion_service.cc
====================================================================
