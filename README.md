# Smart Health Monitoring IoT (ESP32, FastAPI, Machine Learning, Node-RED, & Telegram)

Sistem pemantauan kesehatan (*Smart Health Monitoring*) ini mengukur detak jantung (BPM), kadar oksigen darah (SpO2), dan suhu tubuh secara non-invasif menggunakan mikrokontroler ESP32. Data hasil pemindaian selama 30 detik dikirim melalui REST API (FastAPI) untuk diklasifikasikan oleh model *Machine Learning* (`paket_model.joblib`), disimpan ke SQLite dengan zona waktu WIB (`UTC+7`), divisualisasikan secara *real-time* di Node-RED, serta memicu peringatan otomatis ke Bot Telegram saat terdeteksi kondisi tidak normal.

Alur kerja sistem dari hulu ke hilir tersusun dalam lima tahapan yang saling terhubung. Seluruh langkah instalasi berikut disusun berurutan agar setiap komponen dapat diuji sebelum melanjutkan ke tahap berikutnya.

---

## 1. Komponen Perangkat Keras dan Rangkaian

Perangkat keras dibangun di atas breadboard dengan ESP32 sebagai pusat kendali yang membaca sensor optik MAX30102 dan probe suhu DS18B20 secara bersamaan, serta memberikan umpan balik suara melalui active buzzer `TMB12A03` 3V. Pastikan stiker putih penutup lubang suara pada bagian atas buzzer `TMB12A03` dilepas agar bunyi terdengar nyaring, dan hindari menggunakan modul sensor cahaya (LDR) 4-pin karena tidak diperlukan dalam rangkaian ini.

Tabel berikut merinci pemetaan pin antara mikrokontroler ESP32 dan setiap modul sensor maupun aktuator.

| Komponen | Pin Modul | Pin ESP32 | Keterangan |
| :--- | :--- | :--- | :--- |
| **MAX30102** | `VIN` | `3V3` | Catu daya 3.3V |
| **MAX30102** | `GND` | `GND` | Ground bersama |
| **MAX30102** | `SDA` | `GPIO 21` | Jalur data I2C |
| **MAX30102** | `SCL` | `GPIO 22` | Jalur clock I2C |
| **DS18B20** | `DATA` | `GPIO 4` | Jalur OneWire (dengan resistor pull-up) |
| **DS18B20** | `VCC` / `GND` | `3V3` / `GND` | Catu daya dan ground |
| **Buzzer TMB12A03** | Kaki Panjang (`+`) | `GPIO 18` | Sinyal kontrol digital (3.3V) |
| **Buzzer TMB12A03** | Kaki Pendek (`-`) | `GND` | Ground bersama |

---

## 2. Persiapan Environment dan Backend Python (FastAPI + ML)

Backend REST API (`main.py`) bertugas menerima payload JSON dari ESP32, menjalankan prediksi menggunakan `models/paket_model.joblib`, mencatat histori ke SQLite (`health_monitoring.db`), serta melayani endpoint OTA dan Node-RED. Sangat disarankan menjalankan server menggunakan *virtual environment* (`venv`) yang sama dengan lingkungan pelatihan model (`scikit-learn==1.9.1`, `pandas==3.1.2`, dan `joblib==1.6.0`) agar tidak terjadi perbedaan versi saat memuat file `.joblib`.

Sebelum menjalankan server, pastikan struktur folder kerja backend tersusun rapi dengan file model berada di dalam direktori `models/` dan folder `firmware/` tersedia untuk menampung file `.bin` OTA.

* **`main.py`**: Aplikasi utama FastAPI yang memuat endpoint API, integrasi ML, dan logika alert Telegram.
* **`requirements.txt`**: Daftar dependensi library Python dari lingkungan pelatihan model.
* **`models/paket_model.joblib`**: Paket model *Decision Tree* beserta `fitur` (`heart_rate`, `oxygen_level`, `temperature`), `rentang_klinis`, dan `batas_aman`.
* **`firmware/`**: Folder penyimpanan file binary firmware (`.bin`) untuk pembaruan OTA (dibuat otomatis saat `main.py` dijalankan).

Aktifkan *virtual environment* (`venv`) Python terlebih dahulu di PowerShell, lalu pasang seluruh dependensi proyek dan library backend berikut.

```powershell
pip install -r requirements.txt
pip install fastapi uvicorn pydantic requests joblib
```

Setelah instalasi selesai, jalankan server FastAPI menggunakan Uvicorn pada port `8000` dengan flag `--host 0.0.0.0` agar dapat diakses oleh ESP32 dalam satu jaringan WiFi.

```powershell
uvicorn main:app --host 0.0.0.0 --port 8000 --reload
```

Untuk memverifikasi backend, periksa log terminal saat startup dan pastikan muncul pesan `[ML] Berhasil memuat model dari 'models/paket_model.joblib'`, lalu buka `http://localhost:8000/docs` di browser untuk memastikan halaman Swagger UI tampil.

> Untuk memetakan hasil model ke 3 level risiko, backend mengklasifikasikan `ekstrem == 1` sebagai `bahaya`, `final == 1` (non-ekstrem) sebagai `waspada`, dan `final == 0` sebagai `normal`.

---

## 3. Setup Firmware ESP32 dan Kalibrasi OTA

Firmware `smart_health_scan_stage3.ino` menerapkan *state machine* pemindaian otomatis selama 30 detik (15 detik *warm-up* stabilisasi sinyal dan 15 detik *sampling* rata-rata) begitu jari menempel stabil selama 1 detik (`THRESHOLD_JARI = 50000`). Selain mengirim hasil akhir via `HTTP POST` ke `/api/vitals`, ESP32 secara otomatis memeriksa pembaruan firmware OTA setiap kali menyala dan setiap 5 menit saat berada pada kondisi `IDLE`.

Selama proses berjalan, buzzer `TMB12A03` memberikan penanda status secara *non-blocking*: **1x beep singkat** menandakan alat siap atau pemindaian dimulai, **tick pelan tiap 5 detik** menandakan proses pemindaian berlangsung, **2x beep cepat** menandakan hasil valid dan berhasil terkirim ke server, **3x beep pendek** menandakan gagal kirim HTTP, dan **1x beep panjang** menandakan pemindaian batal karena jari dilepas terlalu cepat.

Sebelum mengunggah kode melalui Arduino IDE, pasang tiga pustaka eksternal berikut melalui *Library Manager*: `SparkFun MAX3010x`, `OneWire`, dan `DallasTemperature` (pustaka `Wire`, `WiFi`, `HTTPClient`, dan `HTTPUpdate` sudah menjadi bawaan paket board ESP32). Buka `smart_health_scan_stage3.ino`, lalu sesuaikan konfigurasi WiFi dan alamat IP lokal komputer tempat Uvicorn berjalan (jangan gunakan `localhost` atau `127.0.0.1`).

```cpp
const char* WIFI_SSID        = "<NAMA_WIFI_2_4GHZ>";
const char* WIFI_KEY         = "<SANDI_WIFI>";
const char* SERVER_BASE_URL  = "http://<IP_LOKAL_SERVER>:8000";
const char* DEVICE_ID        = "esp32-wearable-01";
const char* FIRMWARE_VERSION = "1.0.0";
```

Ikuti urutan langkah berikut untuk unggah awal via kabel USB dan pengujian sensor pertama kali.

1. Sesuaikan nilai kalibrasi suhu `TEMP_OFFSET` jika diperlukan. Karena probe DS18B20 pada ujung jari mengukur suhu permukaan kulit (umumnya 32,5–33,0 °C) alih-alih suhu inti tubuh (36,0–37,5 °C), tambahkan offset sekitar `+3.8` setelah membandingkan dengan termometer medis.
2. Hubungkan ESP32 ke komputer via kabel USB, pilih board dan port COM yang sesuai, lalu klik **Upload**.
3. Buka **Serial Monitor** (baud rate `115200`), tempelkan jari pada MAX30102 sekaligus pegang ujung probe DS18B20, dan pastikan respons `[HTTP] Response (200)` muncul setelah 30 detik.

Pembaruan firmware selanjutnya dapat dilakukan secara nirkabel (*Over-The-Air* / OTA) tanpa mencolokkan kabel USB menggunakan alur berikut.

1. Ubah `FIRMWARE_VERSION` (misalnya menjadi `"1.0.2"`) dan parameter kalibrasi pada kode `.ino`, lalu klik **Sketch > Export Compiled Binary** (`Ctrl + Alt + S`) di Arduino IDE.
2. Ambil file `.ino.bin` dari folder hasil kompilasi, salin ke dalam folder `firmware/` di server backend, dan ubah namanya sesuai versi (misalnya `firmware_v1.0.2.bin`).
3. Perbarui `LATEST_FIRMWARE_VERSION` dan `LATEST_FIRMWARE_FILE` di bagian atas `main.py` agar cocok dengan versi dan nama file `.bin` terbaru.
4. Saat ESP32 di-restart atau melewati interval cek 5 menit dalam kondisi `IDLE`, perangkat akan mengunduh firmware baru dan melakukan *restart* otomatis.

---

## 4. Setup Dashboard Node-RED

Dashboard Node-RED berfungsi sebagai antarmuka pemantauan visual yang melakukan *polling* ke endpoint `GET /api/vitals/latest` dan `GET /api/vitals/history` setiap 5 detik. Tampilan dashboard mencakup tiga gauge metrik utama (BPM, SpO2, dan Suhu), indikator status kondisi pasien, grafik tren 20 pengukuran terakhir, serta tabel riwayat 10 pemindaian terbaru.

Pastikan Node.js versi LTS sudah terpasang di komputer, lalu pasang Node-RED secara global dan jalankan melalui PowerShell (biarkan terminal tetap terbuka selama dashboard digunakan).

```powershell
npm install -g --unsafe-perm node-red
node-red
```

Setelah server Node-RED aktif, lakukan konfigurasi palet dan import flow melalui browser.

1. Buka editor Node-RED di `http://localhost:1880`, klik menu garis tiga di pojok kanan atas, pilih **Manage palette**, pindah ke tab **Install**, lalu pasang **`node-red-dashboard`** (gunakan versi klasik, bukan `@flowfuse/node-red-dashboard`).
2. Klik kembali menu pojok kanan atas, pilih **Import**, unggah file `nodered_flow_smart_health.json`, pilih opsi **new flow**, dan klik **Import**.
3. Jika Node-RED dan `main.py` berjalan pada komputer yang berbeda, ubah `localhost` pada kedua node *HTTP Request* menjadi IP server backend; jika di komputer yang sama, biarkan `http://localhost:8000/...`.
4. Klik tombol **Deploy** di pojok kanan atas, lalu buka `http://localhost:1880/ui` untuk melihat dashboard.

> Jika dashboard masih kosong setelah di-deploy, pastikan minimal satu data pemindaian sudah masuk ke database SQLite (baik melalui ESP32 maupun Swagger UI), karena endpoint `/api/vitals/latest` mengembalikan status `404` ketika tabel masih kosong.

---

## 5. Setup Notifikasi Bot Telegram

Integrasi Bot Telegram pada `main.py` bersifat *event-driven* dan dilengkapi mekanisme anti-spam (`ALERT_COOLDOWN_MINUTES = 5`). Notifikasi hanya dikirim saat status bernilai `waspada` atau `bahaya`, serta menahan pengiriman berulang selama 5 menit apabila status bahaya yang sama muncul berturut-turut.

Tahap awal dilakukan langsung di aplikasi Telegram dan browser untuk memperoleh Token Bot serta Chat ID tujuan.

1. Buka Telegram, cari akun resmi **`@BotFather`**, kirim perintah `/newbot`, ikuti instruksi penamaan, dan salin **HTTP API Token** yang diberikan.
2. Buka tautan bot yang baru dibuat dari pesan `@BotFather`, lalu klik **Start** atau kirim satu pesan teks bebas (langkah ini wajib agar bot memiliki izin mengirim pesan balik).
3. Akses URL `https://api.telegram.org/bot<TOKEN_BOT>/getUpdates` di browser (ganti `<TOKEN_BOT>` dengan token dari `@BotFather`) dan salin angka `"id"` pada bagian `"chat"`.

Hentikan server Uvicorn yang sedang berjalan (`Ctrl + C`), masukkan token dan chat ID ke dalam *environment variable* PowerShell, lalu jalankan kembali server.

```powershell
$env:TELEGRAM_BOT_TOKEN="<TOKEN_BOT_TELEGRAM>"
$env:TELEGRAM_CHAT_ID="<CHAT_ID_TELEGRAM>"
uvicorn main:app --host 0.0.0.0 --port 8000 --reload
```

Untuk menguji pengiriman alert tanpa menunggu sensor, buka Swagger UI (`http://localhost:8000/docs`), pilih endpoint `POST /api/vitals`, lalu kirim payload simulasi kondisi bahaya berikut dan pastikan respons mengembalikan `"alert_triggered": true` serta pesan masuk ke Telegram.

```json
{
  "device_id": "esp32-wearable-01",
  "bpm": 135,
  "spo2": 88,
  "temperature": 38.8,
  "firmware_version": "1.0.2"
}
```

---

## 6. Struktur Repositori dan Panduan Push ke GitHub

Menjaga kebersihan repositori GitHub penting agar proyek mudah dijalankan ulang oleh kolaborator tanpa membocorkan kredensial sensitif maupun mengunggah file biner berukuran besar yang dihasilkan otomatis saat runtime.

Tabel berikut mengelompokkan file dan folder proyek berdasarkan statusnya saat melakukan `git push` ke GitHub.

| File / Folder | Status GitHub | Alasan |
| :--- | :--- | :--- |
| `main.py` | **Wajib Push** | Kode utama backend REST API, ML hook, OTA, dan Telegram |
| `smart_health_scan_stage3.ino` | **Wajib Push** | Firmware ESP32 final (ganti kredensial WiFi asli dengan placeholder) |
| `nodered_flow_smart_health.json` | **Wajib Push** | Konfigurasi flow dashboard Node-RED siap import |
| `requirements.txt` | **Wajib Push** | Daftar dependensi dan versi library Python untuk reproduksibilitas |
| `models/paket_model.joblib` | **Wajib Push** | Paket model ML aktif yang dimuat oleh `main.py` |
| `models/pohon_akhir.joblib` | **Opsional Push** | Artefak model Decision Tree mentah hasil notebook pelatihan |
| `smart_health.ipynb` | **Wajib Push** | Notebook eksperimen, evaluasi, dan pembuatan paket model ML |
| `simulation_testing.ipynb` | **Wajib Push** | Notebook simulasi pengujian model sebelum integrasi hardware |
| `dataset/` | **Opsional Push** | Dataset CSV kotor dan bersih (jika ingin pelatihan ulang model dapat direproduksi) |
| `README.md` | **Wajib Push** | Dokumentasi utama proyek dan panduan instalasi |
| `.gitignore` | **Wajib Push** | Aturan pengecualian file lokal dan sensitif |
| `venv/` & `__pycache__/` | **Jangan Push** | Lingkungan virtual dan cache Python spesifik per mesin |
| `health_monitoring.db` (`*.db`) | **Jangan Push** | Database SQLite lokal berisi log pengujian pribadi |
| `firmware/*.bin` & `build/` | **Jangan Push** | File biner hasil kompilasi Arduino (dapat dibuat ulang dari file `.ino`) |
| `.env` | **Jangan Push** | File penyimpanan token Telegram dan kredensial sensitif |

Buat file bernama `.gitignore` di root folder proyek sebelum menjalankan `git add .` dengan konfigurasi berikut.

```gitignore
# Python virtual environment & cache
venv/
__pycache__/
*.pyc

# Database lokal & file log
*.db
*.sqlite3

# Binary firmware hasil compile & build Arduino
firmware/*.bin
build/

# Kredensial & environment variables
.env
```

> Sebelum menjalankan `git commit` dan `git push`, periksa kembali file `smart_health_scan_stage3.ino` agar `WIFI_SSID` dan `WIFI_KEY` sudah dikembalikan ke placeholder, serta pastikan tidak ada token bot Telegram yang ditulis langsung (*hardcoded*) di dalam `main.py`.
