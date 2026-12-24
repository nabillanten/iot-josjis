// Tahap 3: Smart Health Monitoring (Auto-Trigger 30s Scan + Buzzer + WiFi HTTP POST + HTTP Pull OTA)
// Hardware: ESP32 + MAX30102 (I2C: 21, 22) + DS18B20 (GPIO 4) + Active Buzzer TMB12A03 (GPIO 18)
// Library Eksternal: SparkFun MAX3010x, OneWire, DallasTemperature
// Library Bawaan ESP32: Wire, WiFi, HTTPClient, HTTPUpdate

#include <Wire.h>

#include <OneWire.h>

#include <DallasTemperature.h>

#include <WiFi.h>

#include <HTTPClient.h>

#include <HTTPUpdate.h>

#include "MAX30105.h"

#include "spo2_algorithm.h"

// ==========================================
// KONFIGURASI WIFI, SERVER & OTA (WAJIB DIISI)
// ==========================================
const char * WIFI_SSID = "Anjani15";
const char * WIFI_KEY = "anjaniokti";

// Ganti <IP_SERVER> dengan IP lokal laptop/server tempat uvicorn berjalan (JANGAN pakai localhost)
const char * SERVER_BASE_URL = "http://192.168.1.12:8000";
const char * DEVICE_ID = "esp32-wearable-01";
const char * FIRMWARE_VERSION = "1.0.2";

// ==========================================
// PARAMETER KALIBRASI SENSOR (Ubah via OTA)
// ==========================================
const float TEMP_OFFSET = 3.8; // Misal +1.2 jika probe di jari lebih rendah dari suhu tubuh
const int BPM_OFFSET = 0;
const int SPO2_OFFSET = 0;

// ==========================================
// KONFIGURASI PIN & DURASI SCAN
// ==========================================
#define PIN_DS18B20 4
#define PIN_BUZZER 18

const unsigned long DURASI_DETEKSI_JARI = 1000; // Jari stabil 1 detik untuk auto-trigger
const unsigned long DURASI_WARMUP = 15000; // 15 detik pertama: stabilisasi sensor
const unsigned long DURASI_SCAN = 30000; // Total 30 detik (15s warm-up + 15s sampling)
const unsigned long INTERVAL_TICK = 5000; // Bunyi tick tiap 5 detik saat scan
const unsigned long INTERVAL_CEK_OTA = 300000; // Cek OTA berkala tiap 5 menit saat IDLE
const uint32_t THRESHOLD_JARI = 50000; // Batas IR untuk deteksi jari

MAX30105 particleSensor;
OneWire oneWire(PIN_DS18B20);
DallasTemperature suhuSensor( & oneWire);

// --- State Machine ---
enum StateScan {
  STATE_IDLE,
  STATE_DETECTING,
  STATE_SCANNING,
  STATE_WAIT_RELEASE
};
StateScan currentState = STATE_IDLE;

unsigned long waktuMulaiDeteksi = 0;
unsigned long waktuMulaiScan = 0;
unsigned long waktuTickTerakhir = 0;
unsigned long waktuLogTerakhir = 0;
unsigned long waktuCekOtaTerakhir = 0;

// --- Buffer SpO2 ---
const int32_t PANJANG_BUFFER = 100;
uint32_t irBuffer[100];
uint32_t redBuffer[100];
int32_t spo2;
int8_t validSpo2;
int32_t dummyHr;
int8_t dummyValidHr;

// --- Variabel Filter DC Removal & Peak Detection BPM ---
float dcFilterIR = 0;
float acSebelumnya = 0;
float acSekarang = 0;
bool sedangNaik = false;
unsigned long waktuPuncakTerakhir = 0;

const int UKURAN_RATA_BPM = 6;
int daftarBpm[UKURAN_RATA_BPM];
int indeksBpm = 0;
int jumlahSampelBpm = 0;
int bpmStabil = 0;

// --- Variabel Suhu Non-Blocking ---
float suhuTerakhir = DEVICE_DISCONNECTED_C;
unsigned long waktuRequestSuhu = 0;
bool sedangKonversiSuhu = false;

// --- Akumulator Rata-Rata Fase Sampling ---
long sumBpm = 0;
int countBpm = 0;
long sumSpo2 = 0;
int countSpo2 = 0;
float sumSuhu = 0;
int countSuhu = 0;

// --- Kontrol Buzzer Non-Blocking ---
int buzzRemaining = 0;
unsigned long buzzOnMs = 0;
unsigned long buzzOffMs = 0;
unsigned long buzzTimer = 0;
bool buzzState = false;

void startBeep(int jumlah, unsigned long onMs, unsigned long offMs) {
  buzzRemaining = jumlah;
  buzzOnMs = onMs;
  buzzOffMs = offMs;
  buzzState = true;
  buzzTimer = millis();
  digitalWrite(PIN_BUZZER, HIGH);
}

void updateBuzzer() {
  if (buzzRemaining <= 0) return;

  unsigned long sekarang = millis();
  if (buzzState) {
    if (sekarang - buzzTimer >= buzzOnMs) {
      digitalWrite(PIN_BUZZER, LOW);
      buzzState = false;
      buzzTimer = sekarang;
      buzzRemaining--;
    }
  } else {
    if (sekarang - buzzTimer >= buzzOffMs) {
      digitalWrite(PIN_BUZZER, HIGH);
      buzzState = true;
      buzzTimer = sekarang;
    }
  }
}

void resetSamplingData() {
  jumlahSampelBpm = 0;
  indeksBpm = 0;
  bpmStabil = 0;
  sumBpm = 0;
  countBpm = 0;
  sumSpo2 = 0;
  countSpo2 = 0;
  sumSuhu = 0;
  countSuhu = 0;
}

// ==========================================
// FUNGSI HELPER WIFI, HTTP POST, & OTA
// ==========================================
void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.print("Menghubungkan ke WiFi: ");
  Serial.println(WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_KEY);

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - startAttempt < 15000)) {
    delay(300);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nWiFi terhubung! IP ESP32: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[WARNING] WiFi gagal terhubung (timeout). Alat tetap berjalan offline.");
  }
}

// Ekstrak nilai string sederhana dari JSON (tanpa butuh library ArduinoJson)
String extractJsonString(const String & json,
  const String & key) {
  String pattern = "\"" + key + "\":\"";
  int startIdx = json.indexOf(pattern);
  if (startIdx == -1) return "";
  startIdx += pattern.length();
  int endIdx = json.indexOf("\"", startIdx);
  if (endIdx == -1) return "";
  return json.substring(startIdx, endIdx);
}

void cekDanJalankanOTA() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String checkUrl = String(SERVER_BASE_URL) + "/api/firmware/latest";
  Serial.println("[OTA] Mengecek pembaruan firmware...");

  http.begin(checkUrl);
  http.setTimeout(5000);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String payload = http.getString();
    String latestVersion = extractJsonString(payload, "version");
    String downloadPath = extractJsonString(payload, "download_path");

    if (latestVersion.length() > 0 && latestVersion != String(FIRMWARE_VERSION)) {
      Serial.print("[OTA] Versi baru ditemukan: ");
      Serial.print(latestVersion);
      Serial.print(" (saat ini: ");
      Serial.print(FIRMWARE_VERSION);
      Serial.println("). Memulai download...");

      http.end();

      WiFiClient client;
      String otaUrl = String(SERVER_BASE_URL) + downloadPath;
      t_httpUpdate_return ret = httpUpdate.update(client, otaUrl);

      switch (ret) {
      case HTTP_UPDATE_FAILED:
        Serial.printf("[OTA] Gagal (%d): %s\n",
          httpUpdate.getLastError(),
          httpUpdate.getLastErrorString().c_str());
        break;
      case HTTP_UPDATE_NO_UPDATES:
        Serial.println("[OTA] Tidak ada pembaruan.");
        break;
      case HTTP_UPDATE_OK:
        Serial.println("[OTA] Berhasil! Restarting...");
        break;
      }
      return;
    } else {
      Serial.println("[OTA] Firmware sudah versi terbaru (" + String(FIRMWARE_VERSION) + ").");
    }
  } else {
    Serial.printf("[OTA] Gagal cek versi, HTTP code: %d\n", httpCode);
  }
  http.end();
}

bool kirimDataKeServer(int bpm, int spo2Val, float suhu) {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("[HTTP] Tidak ada koneksi WiFi. Data batal dikirim.");
      return false;
    }
  }

  HTTPClient http;
  String postUrl = String(SERVER_BASE_URL) + "/api/vitals";
  http.begin(postUrl);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(8000);

  String jsonBody = "{";
  jsonBody += "\"device_id\":\"" + String(DEVICE_ID) + "\",";
  jsonBody += "\"bpm\":" + String(bpm) + ",";
  jsonBody += "\"spo2\":" + String(spo2Val) + ",";
  jsonBody += "\"temperature\":" + String(suhu, 2) + ",";
  jsonBody += "\"firmware_version\":\"" + String(FIRMWARE_VERSION) + "\"";
  jsonBody += "}";

  Serial.println("[HTTP] Mengirim data ke " + postUrl);
  Serial.println("[HTTP] Payload: " + jsonBody);

  int httpCode = http.POST(jsonBody);
  if (httpCode > 0) {
    String response = http.getString();
    Serial.printf("[HTTP] Response (%d): %s\n", httpCode, response.c_str());
    http.end();
    return (httpCode >= 200 && httpCode < 300);
  } else {
    Serial.printf("[HTTP] Gagal POST, error: %s\n", http.errorToString(httpCode).c_str());
    http.end();
    return false;
  }
}

// ==========================================
// SETUP & LOOP UTAMA
// ==========================================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  connectWiFi();
  cekDanJalankanOTA();
  waktuCekOtaTerakhir = millis();

  Wire.begin(21, 22);
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    Serial.println("MAX30102 tidak terdeteksi. Cek wiring.");
    while (true) {
      delay(1000);
    }
  }

  particleSensor.setup(55, 4, 2, 100, 411, 4096);

  suhuSensor.begin();
  suhuSensor.setResolution(10);
  suhuSensor.setWaitForConversion(false);
  suhuSensor.requestTemperatures();
  waktuRequestSuhu = millis();
  sedangKonversiSuhu = true;

  // Isi buffer awal
  for (int i = 0; i < PANJANG_BUFFER; i++) {
    while (!particleSensor.available()) {
      particleSensor.check();
    }
    redBuffer[i] = particleSensor.getRed();
    irBuffer[i] = particleSensor.getIR();
    particleSensor.nextSample();
  }
  dcFilterIR = irBuffer[PANJANG_BUFFER - 1];

  startBeep(1, 80, 0);
  Serial.println("\n=== SISTEM SIAP (v" + String(FIRMWARE_VERSION) + ") ===");
  Serial.println("Tempelkan jari pada sensor untuk memulai scan otomatis...");
}

void loop() {
  updateBuzzer();

  // Cek OTA berkala hanya saat alat IDLE agar tidak mengganggu sesi scan
  if (currentState == STATE_IDLE && (millis() - waktuCekOtaTerakhir >= INTERVAL_CEK_OTA)) {
    waktuCekOtaTerakhir = millis();
    cekDanJalankanOTA();
  }

  // 1. Baca suhu DS18B20 non-blocking tiap 2 detik
  if (sedangKonversiSuhu && (millis() - waktuRequestSuhu >= 200)) {
    suhuTerakhir = suhuSensor.getTempCByIndex(0);
    sedangKonversiSuhu = false;
  } else if (!sedangKonversiSuhu && (millis() - waktuRequestSuhu >= 2000)) {
    suhuSensor.requestTemperatures();
    waktuRequestSuhu = millis();
    sedangKonversiSuhu = true;
  }
  // 2. Geser buffer SpO2
  for (int i = 25; i < PANJANG_BUFFER; i++) {
    redBuffer[i - 25] = redBuffer[i];
    irBuffer[i - 25] = irBuffer[i];
  }
  // 3. Ambil 25 sampel baru + deteksi puncak BPM
  for (int i = 75; i < PANJANG_BUFFER; i++) {
    while (!particleSensor.available()) {
      particleSensor.check();
      updateBuzzer();
    }
    redBuffer[i] = particleSensor.getRed();
    irBuffer[i] = particleSensor.getIR();
    particleSensor.nextSample();
    updateBuzzer();
    uint32_t irVal = irBuffer[i];
    if (irVal > THRESHOLD_JARI) {
      if (dcFilterIR == 0) dcFilterIR = (float) irVal;
      dcFilterIR = 0.90 * dcFilterIR + 0.10 * (float) irVal;
      acSebelumnya = acSekarang;
      acSekarang = (float) irVal - dcFilterIR;
      if (acSekarang > acSebelumnya && acSekarang > 80.0) {
        sedangNaik = true;
      } else if (sedangNaik && acSekarang < acSebelumnya) {
        sedangNaik = false;
        unsigned long sekarang = millis();
        unsigned long selisih = sekarang - waktuPuncakTerakhir;
        if (selisih >= 430 && selisih <= 1300) {
          int bpmBaru = 60000 / selisih;
          daftarBpm[indeksBpm] = bpmBaru;
          indeksBpm = (indeksBpm + 1) % UKURAN_RATA_BPM;
          if (jumlahSampelBpm < UKURAN_RATA_BPM) jumlahSampelBpm++;
          int total = 0;
          for (int k = 0; k < jumlahSampelBpm; k++) {
            total += daftarBpm[k];
          }
          bpmStabil = total / jumlahSampelBpm;
        }
        if (selisih >= 430) {
          waktuPuncakTerakhir = sekarang;
        }
      }
    } else {
      dcFilterIR = 0;
      acSekarang = 0;
      sedangNaik = false;
    }
  }
  // 4. Hitung SpO2 hanya saat sedang scanning agar lebih hemat CPU
  bool jariMenempel = irBuffer[PANJANG_BUFFER - 1] > THRESHOLD_JARI;
  if (currentState == STATE_SCANNING) {
    maxim_heart_rate_and_oxygen_saturation(
      irBuffer, PANJANG_BUFFER, redBuffer, &
      spo2, & validSpo2, & dummyHr, & dummyValidHr);
  }
  // 5. Logika State Machine
  unsigned long sekarang = millis();
  switch (currentState) {
  case STATE_IDLE:
    if (jariMenempel) {
      waktuMulaiDeteksi = sekarang;
      currentState = STATE_DETECTING;
      Serial.println("Jari terdeteksi, menstabilkan...");
    }
    break;
  case STATE_DETECTING:
    if (!jariMenempel) {
      currentState = STATE_IDLE;
    } else if (sekarang - waktuMulaiDeteksi >= DURASI_DETEKSI_JARI) {
      resetSamplingData();
      waktuMulaiScan = sekarang;
      waktuTickTerakhir = sekarang;
      waktuLogTerakhir = 0;
      currentState = STATE_SCANNING;
      startBeep(1, 120, 0);
      Serial.println("\n[MULAI SCAN 30 DETIK] Tahan posisi jari...");
    }
    break;
  case STATE_SCANNING:
    if (!jariMenempel) {
      startBeep(1, 500, 0);
      Serial.println("[BATAL] Jari dilepas sebelum scan selesai.");
      resetSamplingData();
      currentState = STATE_IDLE;
      break;
    } {
      unsigned long elapsed = sekarang - waktuMulaiScan;
      // Tick pelan tiap 5 detik (70 ms agar lebih jelas terdengar)
      if (elapsed < (DURASI_SCAN - 1000) && (sekarang - waktuTickTerakhir >= INTERVAL_TICK)) {
        waktuTickTerakhir = sekarang;
        startBeep(1, 70, 0);
      }
      // Fase sampling (detik ke-15 sampai ke-30)
      if (elapsed >= DURASI_WARMUP && elapsed < DURASI_SCAN) {
        if (bpmStabil > 0) {
          sumBpm += bpmStabil;
          countBpm++;
        }
        if (validSpo2 == 1 && spo2 >= 50 && spo2 <= 100) {
          sumSpo2 += spo2;
          countSpo2++;
        }
        if (suhuTerakhir != DEVICE_DISCONNECTED_C && suhuTerakhir > 20.0 && suhuTerakhir < 45.0) {
          sumSuhu += suhuTerakhir;
          countSuhu++;
        }
      }
      // Log progress ke Serial tiap ~1 detik
      if (sekarang - waktuLogTerakhir >= 1000) {
        waktuLogTerakhir = sekarang;
        int detik = elapsed / 1000;
        Serial.print(elapsed < DURASI_WARMUP ? "[Warm-up " : "[Sampling ");
        Serial.print(detik);
        Serial.print("s/30s] BPM: ");
        Serial.print(bpmStabil > 0 ? String(bpmStabil) : "-");
        Serial.print(" | SpO2: ");
        Serial.print(validSpo2 ? String(spo2) : "-");
        Serial.print(" | Suhu: ");
        Serial.println(suhuTerakhir != DEVICE_DISCONNECTED_C ? String(suhuTerakhir + TEMP_OFFSET, 1) + " C" : "-");
      }
      // Selesai 30 detik -> Hitung rata-rata + Kalibrasi -> Kirim ke REST API
      if (elapsed >= DURASI_SCAN) {
        Serial.println("\n=== HASIL SCAN FINAL ===");
        if (countBpm > 0 && countSpo2 > 0 && countSuhu > 0) {
          int avgBpm = constrain((int)(sumBpm / countBpm) + BPM_OFFSET, 30, 220);
          int avgSpo2 = constrain((int)(sumSpo2 / countSpo2) + SPO2_OFFSET, 50, 100);
          float avgSuhu = constrain((sumSuhu / countSuhu) + TEMP_OFFSET, 20.0, 45.0);
          Serial.print("Rata-rata BPM  : ");
          Serial.println(avgBpm);
          Serial.print("Rata-rata SpO2 : ");
          Serial.print(avgSpo2);
          Serial.println("%");
          Serial.print("Rata-rata Suhu : ");
          Serial.print(avgSuhu, 2);
          Serial.println(" C");
          bool terkirim = kirimDataKeServer(avgBpm, avgSpo2, avgSuhu);
          if (terkirim) {
            startBeep(2, 120, 100); // 2x beep cepat: Selesai & Terkirim
          } else {
            startBeep(3, 80, 80); // 3x beep pendek: Scan valid tapi gagal kirim ke server
          }
        } else {
          startBeep(1, 500, 0); // 1x beep panjang: Data tidak lengkap/kurang stabil
          Serial.println("Data tidak lengkap/kurang stabil. Silakan ulangi scan.");
        }
        Serial.println("Lepaskan jari dari sensor...");
        currentState = STATE_WAIT_RELEASE;
      }
    }
    break;
  case STATE_WAIT_RELEASE:
    if (!jariMenempel) {
      Serial.println("\nSiap untuk scan berikutnya. Tempelkan jari...");
      currentState = STATE_IDLE;
    }
    break;
  }
}