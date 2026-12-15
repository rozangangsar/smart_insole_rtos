# Smart Insole D-07 · revisi 01

Berkas ini mendampingi Bab 4, 5, 7, dan 8 C601. Setiap sesi berasal dari rekaman perangkat tim. Ada empat peserta, delapan sesi normal dan enam sesi abnormal yang diperagakan. Kelas 1 berarti abnormal. Nomor S01 sampai S14 mengikuti urutan isi arsip asli. Huruf A sampai D mengelompokkan peserta secara konsisten, termasuk ketika identitas rekaman berubah antarsesi. Angka di bawah bersifat eksploratif karena pemilihan rancangan dipengaruhi oleh pemeriksaan kesalahan pada kumpulan data yang sama.

## Periksa tabel laporan

Jalankan dari folder ini dengan Python 3.12. Pemeriksaan ini hanya membaca keluaran yang disertakan.

~~~powershell
py -3.12 verify_report.py
~~~

- `results/all_metrics.csv` berisi 12 konfigurasi × 10 pengulangan. `results/all_sessions.csv` menyimpan skor dan label setiap sesi uji. `repeat=0` adalah pengulangan pertama.
- `results/oof/rms.csv` memuat skor tiap jendela uji pada pengulangan pertama. `results/folds` menyimpan empat berkas bobot hasil pemisahan peserta pada pengulangan itu.
- `results/quality_by_repair.csv` membandingkan posisi yang memenuhi syarat dengan dan tanpa interpolasi. `quality.csv` memuat tahap seleksi lengkap.
- `results/fsm_original.csv` berasal dari logika Android sebelum revisi. Pada lima rekaman A ada enam urutan lengkap dalam 63 interval. `fsm_revision.csv`, `fsm_events.csv`, dan `fsm_cycles.csv` mendokumentasikan aturan baru. Sebanyak 112 dari 636 kandidat memuat urutan acuan pada 14 rekaman. Tidak ada anotasi video yang menetapkan kebenaran kejadian.
- `results/parity.csv` membandingkan dua aplikasi setelah pelatihan akhir. Keputusan identik pada 14 sesi. Angka ini mengukur kesesuaian implementasi. Gunakan hasil LOSO untuk membahas klasifikasi pada peserta yang tidak ikut dilatih.
- `results/deployment/pressure15.json` memuat bobot akhir, dilatih dari 1.007 jendela seluruh peserta setelah evaluasi. SHA-256 berkas ini sama dengan model Android dan komputer.
- `results/run.json` memberikan sidik arsip, versi Python dan PyTorch, urutan putaran, parameter, serta sidik skrip pelatihan. Biarkan pengaturan akhir baris dari .gitattributes agar sidik sesuai.

## Membaca perbandingan

| Konfigurasi | Jendela | Sesi | Akurasi rata-rata |
|---|---:|---:|---:|
| fixed_strict_all · seperti prosedur awal | 1.043 | 14 | 72,9% |
| rms_strict_all · hanya ganti skala | 1.043 | 14 | 92,1% |
| rms_repair_all · tambah interpolasi | 1.063 | 14 | 92,9% |
| rms_strict_motion · seleksi tanpa interpolasi | 946 | 13 | 88,5% |
| fixed · pembagi tetap setelah seleksi | 1.007 | 14 | 75,0% |
| z_score | 1.007 | 14 | 87,9% |
| minmax | 1.007 | 14 | 91,4% |
| robust | 1.007 | 14 | 69,3% |
| z_scaled · z-score dikali 0,2 | 1.007 | 14 | 94,3% |
| rms · revisi yang dipasang | 1.007 | 14 | 94,3% |

Akurasi historis 78,6% adalah 11/14 pada satu pelatihan awal. Setiap pengulangan memakai pembagian peserta yang sama dan inisialisasi berbeda. S07 tidak lolos syarat cakupan pada rms_strict_motion. Bila ingin membandingkan skala secara langsung, gunakan baris yang memiliki jendela dan sesi yang sama. Model baru mempertahankan dua detik, pergeseran 0,5 detik dan kanal kiri 1–8 diikuti kanan 1–5, 7, 8. Normalisasi setiap kanal menggunakan 0,2 × (x − rerata) / maks(RMS terpusat, 40). Arsitektur tetap terdiri dari delapan filter dengan kernel lima, ReLU, empat bagian waktu, dan lapisan keluaran dua kelas. Ambang rerata skor abnormal adalah 0,5.

## Reproduksi dari arsip asli

Arsip rekaman bersifat privat dan tidak disertakan. Simpan arsip asli tanpa membongkar atau menyusun ulang ZIP. Gunakan komputer yang memiliki Python 3.12 dan ruang kosong untuk lingkungan virtual. Pelatihan rujukan memakai PyTorch 2.10.0 CPU, dua utas, dan versi pustaka pada requirements.txt. Hasil numerik dapat berbeda antarversi atau perangkat.

~~~powershell
py -3.12 -m venv .venv
& .\.venv\Scripts\python.exe -m pip install -r requirements.txt
& .\.venv\Scripts\python.exe .\reproduce.py --archive "$HOME\Downloads\Dataset smartinsole_capstone.zip" --out .\ulangan_baru
~~~

Perintah menjalankan penghitungan mutu sesi, evaluasi FSM revisi, sepuluh pengulangan LOSO, perbandingan RF dan XGBoost, lalu pelatihan bobot aplikasi. Folder keluaran harus baru atau kosong agar hasil lama tetap dapat ditelusuri. Penghitungan ulang tidak membuat bukti Android atau hasil versi lama secara otomatis. Keduanya merupakan keluaran implementasi yang terpisah.

`replay_check.py` menangani format pertukaran rekaman antara pengujian Android dan program komputer. Fungsi `compare` menerima dua arsip keluaran dan tujuan CSV. Arsip keluaran perangkat dan berkas akuisisi tidak disimpan di Git. Jika memiliki kedua arsip keluaran, sesuaikan jalurnya pada perintah berikut.

~~~powershell
py -3.12 -c "from pathlib import Path as P; from replay_check import compare; compare(P('evidence/pc_results.zip'),P('evidence/phone_results.zip'),P('perbandingan_ulang.csv'))"
~~~

Perintah terakhir membutuhkan NumPy. Pilih Python dari lingkungan virtual jika NumPy hanya terpasang di sana.
