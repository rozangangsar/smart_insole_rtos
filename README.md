# Smart Insole ESP32 Firmware

Firmware ESP-IDF untuk insole kiri dan kanan, masing-masing 8 kanal kapasitif melalui dua FDC2214 serta IMU BMI160. Data dikirim melalui BLE ke Android atau UDP ke laptop. Target akuisisi produksi 50 Hz.

## Hardware

| Sambungan | Pin / alamat |
|---|---|
| SDA / SCL ESP32 | GPIO21 / GPIO22 |
| FDC2214 | 0x2A dan 0x2B |
| BMI160 | 0x68 atau 0x69 |
| Tombol mode | GPIO13 ke GND, internal pull-up |

Tahan tombol minimal 2 detik, lalu lepaskan untuk berganti BLE/UDP. Mode tersimpan di NVS. Nama BLE `SmartInsole-Left` dan `SmartInsole-Right`. UDP broadcast menuju port 9000. Detail paket tersedia di BLE_PROTOCOL_V1.md.

Kode arus CH0–CH3 per alamat memakai profil hasil tuning:

| Sisi | 0x2A | 0x2B |
|---|---|---|
| LEFT | 20,17,23,20 | 15,21,20,21 |
| RIGHT | 22,27,29,24 | 20,24,28,27 |

Profil RIGHT di repo memakai arus asli kanan. Eksperimen menyamakan arus kanan dengan kiri sebelumnya tidak dipakai sebagai konfigurasi utama. Arus perlu divalidasi untuk sensor dan PCB yang digunakan.

## Persiapan

Gunakan ESP-IDF 5.2.7 untuk ESP32. Jalankan perintah dari ESP-IDF PowerShell yang sudah diaktifkan. Salin `main/wifi_credentials.example.h` menjadi `main/wifi_credentials.local.h`, lalu isi SSID/password untuk mode UDP. File lokal tersebut diabaikan Git. BLE dapat dibangun dengan kredensial kosong.

## Build dan flash

Gunakan direktori build terpisah agar profil sisi dan mode pengujian tidak tercampur. Ganti COM3/COM7 sesuai port perangkat yang benar.

```powershell
idf.py -B build-left -D INSOLE_SIDE=LEFT build
idf.py -B build-left -p COM3 flash monitor

idf.py -B build-right -D INSOLE_SIDE=RIGHT build
idf.py -B build-right -p COM7 flash monitor
```

Console produksi 115200 baud. Kedua FDC dibaca bergantian melalui sleep/wake, I2C 400 kHz, RCOUNT 2304 dan SETTLECOUNT 2048. BMI160 memiliki ODR internal 100 Hz dan dibaca pada loop produksi. Jika IMU tidak menghasilkan sampel baru selama >2 detik atau terjadi error I2C, data ditandai invalid dan inisialisasi dicoba lagi setelah 5 detik.

## Firmware diagnostik

Scanner 100 kHz, tanpa menulis konfigurasi sensor:

```powershell
idf.py -B build-scanner -D I2C_SCANNER_TEST=ON build
idf.py -B build-scanner -p COM3 flash monitor
```

Raw FDC dan IMU melalui serial 921600 baud:

```powershell
idf.py -B build-graph-left -D INSOLE_SIDE=LEFT -D FDC2214_TEST=ON -D FDC_ISOLATED_SCAN=ON -D FDC_IDLE_TUNING=OFF -D FDC_DEFAULT_DRIVE=OFF -D FDC_FAST_UART=ON -D FDC_TARGET_HZ=50 -D FDC_I2C_HZ=400000 -D FDC_RCOUNT=2304 -D FDC_SETTLECOUNT=2048 -D FDC_READ_POLL_MS=1 build
idf.py -B build-graph-left -p COM3 flash
idf.py -B build-graph-left -p COM3 -b 921600 monitor
```

Untuk kanan, gunakan `INSOLE_SIDE=RIGHT` dan folder build baru. `FDC_ISOLATED_SCAN=OFF` membuat kedua FDC terus aktif. `FDC_DEFAULT_DRIVE=ON` memakai kode arus reset 0 untuk percobaan. Target frame adalah batas yang diminta, laju aktual harus diukur dari timestamp.

`main/bmi160_test.c` menyediakan pengujian identitas IMU. `main/sensor_udp_test.c` menyediakan diagnostik sensor melalui UDP. Gunakan satu flag diagnostik saja dalam setiap direktori build.

## Tes regresi

Dengan Python 3 dan compiler C host GCC yang tersedia pada PATH:

```powershell
python tests/test_imu_recovery.py
python tests/test_mode_button.py
python tests/test_sensor_packet_order.py
```

Variabel lingkungan `CC` dapat menunjuk lokasi executable GCC. Tes mengeksekusi fungsi C aktual dengan waktu, GPIO, atau I2C simulasi.

## Status pengujian

Firmware pemulihan sudah diuji pada perangkat kiri. Pada perangkat kanan pernah terjadi NACK BMI160 setelah beberapa menit, termasuk saat diagnostik tanpa BLE. Pemulihan software terus mencoba ulang, tetapi gangguan komunikasi yang menetap masih membutuhkan diagnosis hardware. Warning amplitudo FDC juga perlu diperiksa. Nilai pressure pada paket adalah response counts hasil baseline firmware, belum dikalibrasi menjadi satuan gaya/tekanan.
