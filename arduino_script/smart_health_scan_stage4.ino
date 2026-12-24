// Tahap 4: Smart Health Monitoring (WiFiManager + Preferences NVS + Remote Config + OTA)
// Hardware: ESP32 + MAX30102 (I2C: 21, 22) + DS18B20 (GPIO 4) + Active Buzzer TMB12A03 (GPIO 18)
// Library Eksternal: SparkFun MAX3010x, OneWire, DallasTemperature, WiFiManager (by tzapu)
// Library Bawaan ESP32: Wire, WiFi, HTTPClient, HTTPUpdate, Preferences

#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"

// ==========================================
// KONFIGURASI DEFAULT & FIRMWARE
// ==========================================
const char* FIRMWARE_VERSION = "1.1.0";
const char* AP_PORTAL_NAME   = "SmartHealth-Setup";

// Nilai default awal (akan ditimpa oleh data tersimpan di Preferences / Portal WiFiManager)
String serverBaseUrl = "http://192.168.1.12:8000";
String deviceId      = "esp32-wearable-01";
float  tempOffset    = 3.8;
int    bpmOffset     = 0;
int    spo2Offset    = 0;

// ==========================================
// KONFIGURASI PIN & DURASI SCAN
// ==========================================
#define PIN_DS18B20 4
#define PIN_BUZZER  18
#define PIN_BOOT    0   // Tombol BOOT bawaan ESP32 (tekan & tahan 3 detik saat IDLE untuk buka ulang Portal WiFi)

const unsigned long DURASI_DETEKSI_JARI = 1000;    // Jari stabil 1 detik untuk auto-trigger
const unsigned long DURASI_WARMUP       = 15000;   // 15 detik pertama: stabilisasi sensor
const unsigned long DURASI_SCAN         = 30000;   // Total 30 detik (15s warm-up + 15s sampling)
const unsigned long INTERVAL_TICK       = 5000;    // Bunyi tick tiap 5 detik saat scan
const unsigned long INTERVAL_CEK_OTA    = 300000;  // Cek OTA & Remote Config tiap 5 menit saat IDLE
const uint32_t THRESHOLD_JARI           = 50000;   // Batas IR untuk deteksi jari

MAX30105 particleSensor;
OneWire oneWire(PIN_DS18B20);
DallasTemperature suhuSensor(&oneWire);
Preferences prefs;

bool shouldSaveConfig = false;
unsigned long bootHoldStart = 0;

// --- State Machine ---
enum StateScan {
  STATE_IDLE,
  STATE_DETECTING,
  STATE_SCANNING,
  STATE_WAIT_RELEASE
};
StateScan currentState = STATE_IDLE;

unsigned long waktuMulaiDeteksi   = 0;
unsigned long waktuMulaiScan      = 0;
unsigned long waktuTickTerakhir   = 0;
unsigned long waktuLogTerakhir    = 0;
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
// PENYIMPANAN CONFIG PERMANEN (Preferences / NVS)
// ==========================================
void normalizeServerUrl() {
  serverBaseUrl.trim();
  while (serverBaseUrl.endsWith("/")) {
    serverBaseUrl.remove(serverBaseUrl.length() - 1);
  }
}

void loadConfigFromNVS() {
  prefs.begin("smarthealth", true);
  serverBaseUrl = prefs.getString("server_url", serverBaseUrl);
  deviceId      = prefs.getString("device_id", deviceId);
  tempOffset    = prefs.getFloat("temp_offset", tempOffset);
  bpmOffset     = prefs.getInt("bpm_offset", bpmOffset);
  spo2Offset    = prefs.getInt("spo2_offset", spo2Offset);
  prefs.end();

  normalizeServerUrl();
  Serial.println("[CONFIG] Dimuat dari NVS:");
  Serial.println("  Server URL  : " + serverBaseUrl);
  Serial.println("  Device ID   : " + deviceId);
  Serial.printf("  Temp Offset : %.2f C\n", tempOffset);
}

void saveConfigToNVS() {
  normalizeServerUrl();
  prefs.begin("smarthealth", false);
  prefs.putString("server_url", serverBaseUrl);
  prefs.putString("device_id", deviceId);
  prefs.putFloat("temp_offset", tempOffset);
  prefs.putInt("bpm_offset", bpmOffset);
  prefs.putInt("spo2_offset", spo2Offset);
  prefs.end();
  Serial.println("[CONFIG] Pengaturan berhasil disimpan permanen ke NVS.");
}

// ==========================================
// WIFIMANAGER PORTAL KONFIGURASI
// ==========================================
void saveConfigCallback() {
  shouldSaveConfig = true;
}

void setupWiFiPortal(bool forcePortal) {
  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setConfigPortalTimeout(180); // Timeout 3 menit jika tidak ada yang konfigurasi

  char bufServerUrl[120];
  char bufDeviceId[48];
  char bufTempOffset[16];

  serverBaseUrl.toCharArray(bufServerUrl, sizeof(bufServerUrl));
  deviceId.toCharArray(bufDeviceId, sizeof(bufDeviceId));
  snprintf(bufTempOffset, sizeof(bufTempOffset), "%.2f", tempOffset);

  WiFiManagerParameter paramServer("server_url", "Server URL (http://IP_SERVER:8000)", bufServerUrl, sizeof(bufServerUrl));
  WiFiManagerParameter paramDevice("device_id", "Device ID", bufDeviceId, sizeof(bufDeviceId));
  WiFiManagerParameter paramTemp("temp_offset", "Kalibrasi Suhu Offset (C)", bufTempOffset, sizeof(bufTempOffset));

  wm.addParameter(&paramServer);
  wm.addParameter(&paramDevice);
  wm.addParameter(&paramTemp);

  bool connected = false;
  if (forcePortal) {
    Serial.println("[WiFiManager] Membuka portal konfigurasi: " + String(AP_PORTAL_NAME));
    startBeep(2, 100, 100);
    connected = wm.startConfigPortal(AP_PORTAL_NAME);
  } else {
    connected = wm.autoConnect(AP_PORTAL_NAME);
  }

  if (shouldSaveConfig) {
    String newUrl = String(paramServer.getValue());
    String newDev = String(paramDevice.getValue());
    float newTemp = String(paramTemp.getValue()).toFloat();

    if (newUrl.length() > 0) serverBaseUrl = newUrl;
    if (newDev.length() > 0) deviceId = newDev;
    tempOffset = newTemp;

    saveConfigToNVS();
    shouldSaveConfig = false;
  }

  if (connected) {
    Serial.print("[WiFi] Terhubung! IP ESP32: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("[WARNING] Gagal konek WiFi (timeout). Alat tetap berjalan offline.");
  }
}

void cekTriggerResetPortal() {
  if (currentState != STATE_IDLE) return;

  // 1. Trigger via tombol BOOT ditahan 3 detik
  if (digitalRead(PIN_BOOT) == LOW) {
    if (bootHoldStart == 0) {
      bootHoldStart = millis();
    } else if (millis() - bootHoldStart >= 3000) {
      Serial.println("\n[RESET] Tombol BOOT ditahan 3 detik. Membuka Portal WiFiManager...");
      bootHoldStart = 0;
      setupWiFiPortal(true);
    }
  } else {
    bootHoldStart = 0;
  }

  // 2. Trigger via Serial Monitor (ketik: reset)
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    cmd.toLowerCase();
    if (cmd == "reset" || cmd == "config") {
      Serial.println("\n[RESET] Perintah Serial diterima. Membuka Portal WiFiManager...");
      setupWiFiPortal(true);
    }
  }
}

// ==========================================
// HELPER JSON, REMOTE CONFIG, OTA & HTTP POST
// ==========================================
String extractJsonString(const String& json, const String& key) {
  String pattern = "\"" + key + "\":\"";
  int startIdx = json.indexOf(pattern);
  if (startIdx == -1) return "";
  startIdx += pattern.length();
  int endIdx = json.indexOf("\"", startIdx);
  if (endIdx == -1) return "";
  return json.substring(startIdx, endIdx);
}

bool extractJsonNumber(const String& json, const String& key, float& outVal) {
  String pattern = "\"" + key + "\":";
  int startIdx = json.indexOf(pattern);
  if (startIdx == -1) return false;
  startIdx += pattern.length();
  while (startIdx < (int)json.length() && json[startIdx] == ' ') startIdx++;
  int endIdx = startIdx;
  while (endIdx < (int)json.length() &&
         (isDigit(json[endIdx]) || json[endIdx] == '.' || json[endIdx] == '-')) {
    endIdx++;
  }
  if (endIdx == startIdx) return false;
  outVal = json.substring(startIdx, endIdx).toFloat();
  return true;
}

// Ambil kalibrasi dari backend (GET /api/config) jika endpoint tersedia
void syncRemoteConfig() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String configUrl = serverBaseUrl + "/api/config";
  http.begin(configUrl);
  http.setTimeout(4000);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String payload = http.getString();
    float newTemp = tempOffset;
    float newBpm  = (float)bpmOffset;
    float newSpo2 = (float)spo2Offset;
    bool changed = false;

    if (extractJsonNumber(payload, "temp_offset", newTemp) && fabs(newTemp - tempOffset) > 0.001) {
      tempOffset = newTemp;
      changed = true;
    }
    if (extractJsonNumber(payload, "bpm_offset", newBpm) && (int)newBpm != bpmOffset) {
      bpmOffset = (int)newBpm;
      changed = true;
    }
    if (extractJsonNumber(payload, "spo2_offset", newSpo2) && (int)newSpo2 != spo2Offset) {
      spo2Offset = (int)newSpo2;
      changed = true;
    }

    if (changed) {
      saveConfigToNVS();
      Serial.printf("[REMOTE CONFIG] Kalibrasi diperbarui -> Temp: %.2f, BPM: %d, SpO2: %d\n",
                    tempOffset, bpmOffset, spo2Offset);
    }
  }
  http.end();
}

void cekDanJalankanOTA() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String checkUrl = serverBaseUrl + "/api/firmware/latest";
  Serial.println("[OTA] Mengecek pembaruan firmware...");

  http.begin(checkUrl);
  http.setTimeout(5000);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String payload = http.getString();
    String latestVersion = extractJsonString(payload, "version");
    String downloadPath  = extractJsonString(payload, "download_path");

    if (latestVersion.length() > 0 && latestVersion != String(FIRMWARE_VERSION)) {
      Serial.print("[OTA] Versi baru ditemukan: ");
      Serial.print(latestVersion);
      Serial.print(" (saat ini: ");
      Serial.print(FIRMWARE_VERSION);
      Serial.println("). Memulai download...");

      http.end();

      WiFiClient client;
      String otaUrl = serverBaseUrl + downloadPath;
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
    Serial.println("[HTTP] Tidak ada koneksi WiFi. Data batal dikirim.");
    return false;
  }

  HTTPClient http;
  String postUrl = serverBaseUrl + "/api/vitals";
  http.begin(postUrl);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(8000);

  String jsonBody = "{";
  jsonBody += "\"device_id\":\"" + deviceId + "\",";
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
  pinMode(PIN_BOOT, INPUT_PULLUP);
  digitalWrite(PIN_BUZZER, LOW);

  loadConfigFromNVS();
  setupWiFiPortal(false);
  syncRemoteConfig();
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
  Serial.println("Tip: Tahan tombol BOOT 3 detik atau ketik 'reset' untuk ubah WiFi/Server.");
  Serial.println("Tempelkan jari pada sensor untuk memulai scan otomatis...");
}

void loop() {
  updateBuzzer();
  cekTriggerResetPortal();

  // Cek Remote Config & OTA berkala hanya saat alat IDLE agar tidak mengganggu sesi scan
  if (currentState == STATE_IDLE && (millis() - waktuCekOtaTerakhir >= INTERVAL_CEK_OTA)) {
    waktuCekOtaTerakhir = millis();
    syncRemoteConfig();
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
      if (dcFilterIR == 0) dcFilterIR = (float)irVal;
      dcFilterIR = 0.90 * dcFilterIR + 0.10 * (float)irVal;
      acSebelumnya = acSekarang;
      acSekarang = (float)irVal - dcFilterIR;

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
      irBuffer, PANJANG_BUFFER, redBuffer,
      &spo2, &validSpo2, &dummyHr, &dummyValidHr);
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
      }

      {
        unsigned long elapsed = sekarang - waktuMulaiScan;

        // Tick pelan tiap 5 detik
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

        // Log progress ke Serial tiap ~1 detik (sudah menampilkan + tempOffset)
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
          Serial.println(suhuTerakhir != DEVICE_DISCONNECTED_C ? String(suhuTerakhir + tempOffset, 1) + " C" : "-");
        }

        // Selesai 30 detik -> Hitung rata-rata + Kalibrasi -> Kirim ke REST API
        if (elapsed >= DURASI_SCAN) {
          Serial.println("\n=== HASIL SCAN FINAL ===");
          if (countBpm > 0 && countSpo2 > 0 && countSuhu > 0) {
            int avgBpm    = constrain((int)(sumBpm / countBpm) + bpmOffset, 30, 220);
            int avgSpo2   = constrain((int)(sumSpo2 / countSpo2) + spo2Offset, 50, 100);
            float avgSuhu = constrain((sumSuhu / countSuhu) + tempOffset, 20.0, 45.0);

            Serial.print("Rata-rata BPM  : "); Serial.println(avgBpm);
            Serial.print("Rata-rata SpO2 : "); Serial.print(avgSpo2); Serial.println("%");
            Serial.print("Rata-rata Suhu : "); Serial.print(avgSuhu, 2); Serial.println(" C");

            bool terkirim = kirimDataKeServer(avgBpm, avgSpo2, avgSuhu);
            if (terkirim) {
              startBeep(2, 120, 100);
            } else {
              startBeep(3, 80, 80);
            }
          } else {
            startBeep(1, 500, 0);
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
