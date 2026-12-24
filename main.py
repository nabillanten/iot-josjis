"""
Backend REST API - Smart Health Monitoring
Stack: FastAPI + SQLite + Paket Model ML (joblib) + Telegram Alert (Anti-Spam) + OTA Endpoint + Zona Waktu WIB (UTC+7)

Cara menjalankan:
1. Pastikan berjalan di virtual environment (venv) yang sama dengan project ML:
   pip install fastapi uvicorn pydantic requests joblib pandas scikit-learn
2. Jalankan server:
   uvicorn main:app --host 0.0.0.0 --port 8000 --reload
3. Buka dokumentasi interaktif (Swagger UI) di browser:
   http://localhost:8000/docs
"""

import os
import sqlite3
from datetime import datetime, timedelta, timezone
from typing import Any, Optional

import joblib
import pandas as pd
import requests
from fastapi import FastAPI, HTTPException, Query
from fastapi.responses import FileResponse
from pydantic import BaseModel, Field

# ==========================================
# KONFIGURASI
# ==========================================
DB_PATH = "health_monitoring.db"
FIRMWARE_DIR = "firmware"
MODEL_PATH = os.path.join("models", "paket_model.joblib")

# Zona waktu lokal: UTC+7 (WIB). Ubah ke hours=8 (WITA) atau hours=9 (WIT) jika perlu.
LOCAL_TZ = timezone(timedelta(hours=7))

# Konfigurasi OTA (ubah versi ini jika ada file .bin baru di folder firmware/)
LATEST_FIRMWARE_VERSION = "1.0.2"
LATEST_FIRMWARE_FILE = "firmware_v1.0.2.bin"

# Konfigurasi Telegram Bot (isi token & chat_id lewat environment variable atau default)
TELEGRAM_BOT_TOKEN = os.getenv("TELEGRAM_BOT_TOKEN", "9022335918:AAGe3S_m0iNLZRhvgxrIpNzSWo5czRt-a6M")
TELEGRAM_CHAT_ID = os.getenv("TELEGRAM_CHAT_ID", "969590328")
ALERT_COOLDOWN_MINUTES = 1  # Jeda minimal antar notif untuk status waspada/bahaya yang sama


def now_local() -> datetime:
    return datetime.now(LOCAL_TZ)


app = FastAPI(
    title="Smart Health Monitoring API",
    description="REST API untuk ESP32 (MAX30102 + DS18B20), integrasi ML, Node-RED, Telegram, & OTA",
    version="1.1.0",
)


# ==========================================
# INISIALISASI DATABASE (SQLite)
# ==========================================
def get_db_connection():
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    return conn


def init_db():
    os.makedirs(FIRMWARE_DIR, exist_ok=True)
    conn = get_db_connection()
    cursor = conn.cursor()
    cursor.execute("""
        CREATE TABLE IF NOT EXISTS vitals_history (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id TEXT NOT NULL,
            bpm INTEGER NOT NULL,
            spo2 INTEGER NOT NULL,
            temperature REAL NOT NULL,
            status TEXT NOT NULL,
            prediction_source TEXT NOT NULL,
            firmware_version TEXT,
            created_at TEXT NOT NULL
        )
    """)
    cursor.execute("""
        CREATE TABLE IF NOT EXISTS alert_logs (
            device_id TEXT PRIMARY KEY,
            last_status TEXT NOT NULL,
            last_alert_at TEXT NOT NULL
        )
    """)
    conn.commit()
    conn.close()


init_db()


# ==========================================
# SKEMA DATA (Pydantic)
# ==========================================
class VitalSignInput(BaseModel):
    device_id: str = Field(default="esp32-wearable-01", example="esp32-wearable-01")
    bpm: int = Field(..., ge=30, le=220, example=78)
    spo2: int = Field(..., ge=50, le=100, example=98)
    temperature: float = Field(..., ge=20.0, le=45.0, example=36.6)
    firmware_version: Optional[str] = Field(default="1.0.2", example="1.0.2")


# ==========================================
# MODEL MACHINE LEARNING (Event-Driven Hook)
# ==========================================
paket_model: Optional[dict[str, Any]] = None

if os.path.exists(MODEL_PATH):
    try:
        paket_model = joblib.load(MODEL_PATH)
        print(f"[ML] Berhasil memuat model dari '{MODEL_PATH}' (fitur: {paket_model.get('fitur')})")
    except Exception as e:
        print(f"[ML Error] Gagal memuat '{MODEL_PATH}': {e}. Menggunakan rule_fallback.")
else:
    print(f"[ML Warning] File '{MODEL_PATH}' tidak ditemukan. Menggunakan rule_fallback.")


def outside_of_range(X: pd.DataFrame, rentang: dict[str, tuple[float, float]]) -> pd.Series:
    out = pd.Series(False, index=X.index)
    for kolom, (bawah, atas) in rentang.items():
        out |= (X[kolom] < bawah) | (X[kolom] > atas)
    return out


def predict_health_status(bpm: int, spo2: int, temperature: float) -> tuple[str, str, Optional[dict[str, int]]]:
    """
    Memprediksi kondisi pasien: 'normal', 'waspada', atau 'bahaya'.
    Mengembalikan tuple: (status, sumber_prediksi, ml_detail)
    """
    # 1. Jika paket_model.joblib berhasil dimuat, gunakan pipeline ML
    if paket_model is not None:
        fitur = paket_model["fitur"]
        nilai_map = {
            "heart_rate": bpm,
            "oxygen_level": spo2,
            "temperature": temperature,
        }
        X = pd.DataFrame([[nilai_map[k] for k in fitur]], columns=fitur)

        baseline = int(outside_of_range(X, paket_model["rentang_klinis"]).iloc[0])
        pohon = int(paket_model["model"].predict(X)[0])
        ekstrem = int(outside_of_range(X, paket_model["batas_aman"]).iloc[0])
        final = baseline
        perlu_ditinjau = int(baseline != pohon)

        if ekstrem == 1:
            status = "bahaya"
        elif final == 1:
            status = "waspada"
        else:
            status = "normal"

        ml_detail = {
            "baseline": baseline,
            "pohon": pohon,
            "ekstrem": ekstrem,
            "final": final,
            "perlu_ditinjau": perlu_ditinjau,
        }
        return status, "paket_model_ml", ml_detail

    # 2. Fallback rule-based (jika file model belum tersedia)
    if spo2 < 90 or bpm < 50 or bpm > 120 or temperature >= 38.5 or temperature < 35.0:
        return "bahaya", "rule_fallback", None
    elif spo2 < 95 or bpm < 60 or bpm > 100 or temperature >= 37.5 or temperature < 36.0:
        return "waspada", "rule_fallback", None
    else:
        return "normal", "rule_fallback", None


# ==========================================
# NOTIFIKASI TELEGRAM (Anti-Spam)
# ==========================================
def maybe_send_telegram_alert(device_id: str, bpm: int, spo2: int, temp: float, status: str) -> bool:
    now = now_local()

    if status == "normal":
        # Update status terakhir saja jika kembali normal
        conn = get_db_connection()
        conn.execute(
            "INSERT OR REPLACE INTO alert_logs (device_id, last_status, last_alert_at) VALUES (?, ?, ?)",
            (device_id, status, now.isoformat()),
        )
        conn.commit()
        conn.close()
        return False

    conn = get_db_connection()
    row = conn.execute(
        "SELECT last_status, last_alert_at FROM alert_logs WHERE device_id = ?",
        (device_id,),
    ).fetchone()

    should_send = False

    if row is None:
        should_send = True
    else:
        last_status = row["last_status"]
        last_alert_at = datetime.fromisoformat(row["last_alert_at"])
        # Pengaman untuk data alert_logs lama yang belum memiliki info zona waktu
        if last_alert_at.tzinfo is None:
            last_alert_at = last_alert_at.replace(tzinfo=LOCAL_TZ)

        cooldown_passed = (now - last_alert_at) >= timedelta(minutes=ALERT_COOLDOWN_MINUTES)

        # Kirim jika status memburuk / berubah, atau jika cooldown sudah lewat
        if status != last_status or cooldown_passed:
            should_send = True

    if should_send:
        conn.execute(
            "INSERT OR REPLACE INTO alert_logs (device_id, last_status, last_alert_at) VALUES (?, ?, ?)",
            (device_id, status, now.isoformat()),
        )
        conn.commit()

        if TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID:
            emoji = "🚨" if status == "bahaya" else "⚠️"
            pesan = (
                f"{emoji} *PERINGATAN KESEHATAN ({status.upper()})*\n"
                f"Device: `{device_id}`\n"
                f"• Detak Jantung: *{bpm} BPM*\n"
                f"• SpO2: *{spo2}%*\n"
                f"• Suhu Tubuh: *{temp:.1f} °C*\n"
                f"Waktu: {now.strftime('%Y-%m-%d %H:%M:%S')} WIB"
            )
            try:
                requests.post(
                    f"https://api.telegram.org/bot{TELEGRAM_BOT_TOKEN}/sendMessage",
                    json={"chat_id": TELEGRAM_CHAT_ID, "text": pesan, "parse_mode": "Markdown"},
                    timeout=5,
                )
            except Exception as e:
                print(f"[Telegram Error] Gagal kirim notifikasi: {e}")

    conn.close()
    return should_send


# ==========================================
# ENDPOINTS REST API
# ==========================================
@app.get("/")
def root():
    return {
        "message": "Smart Health Monitoring API is running",
        "model_loaded": paket_model is not None,
        "timezone": "UTC+7 (WIB)",
        "docs": "/docs",
    }


@app.post("/api/vitals")
def receive_vitals(data: VitalSignInput):
    """Menerima hasil scan dari ESP32, menjalankan prediksi ML, simpan DB, & cek alert."""
    status, pred_source, ml_detail = predict_health_status(data.bpm, data.spo2, data.temperature)
    now_iso = now_local().isoformat()

    conn = get_db_connection()
    cursor = conn.cursor()
    cursor.execute(
        """
        INSERT INTO vitals_history
        (device_id, bpm, spo2, temperature, status, prediction_source, firmware_version, created_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?)
        """,
        (
            data.device_id,
            data.bpm,
            data.spo2,
            data.temperature,
            status,
            pred_source,
            data.firmware_version,
            now_iso,
        ),
    )
    record_id = cursor.lastrowid
    conn.commit()
    conn.close()

    alert_triggered = maybe_send_telegram_alert(
        data.device_id, data.bpm, data.spo2, data.temperature, status
    )

    response = {
        "id": record_id,
        "device_id": data.device_id,
        "bpm": data.bpm,
        "spo2": data.spo2,
        "temperature": data.temperature,
        "status": status,
        "prediction_source": pred_source,
        "alert_triggered": alert_triggered,
        "created_at": now_iso,
    }
    if ml_detail is not None:
        response["ml_detail"] = ml_detail
    return response


@app.get("/api/vitals/latest")
def get_latest_vital(device_id: Optional[str] = Query(default=None)):
    """Mengambil 1 data scan & status pasien terbaru (untuk Node-RED / Dashboard)."""
    conn = get_db_connection()
    if device_id:
        row = conn.execute(
            "SELECT * FROM vitals_history WHERE device_id = ? ORDER BY id DESC LIMIT 1",
            (device_id,),
        ).fetchone()
    else:
        row = conn.execute(
            "SELECT * FROM vitals_history ORDER BY id DESC LIMIT 1"
        ).fetchone()
    conn.close()

    if row is None:
        raise HTTPException(status_code=404, detail="Belum ada data vital sign tersimpan.")
    return dict(row)


@app.get("/api/vitals/history")
def get_vitals_history(
    limit: int = Query(default=50, ge=1, le=500),
    device_id: Optional[str] = Query(default=None),
):
    """Mengambil histori pengukuran & prediksi (untuk grafik Node-RED)."""
    conn = get_db_connection()
    if device_id:
        rows = conn.execute(
            "SELECT * FROM vitals_history WHERE device_id = ? ORDER BY id DESC LIMIT ?",
            (device_id, limit),
        ).fetchall()
    else:
        rows = conn.execute(
            "SELECT * FROM vitals_history ORDER BY id DESC LIMIT ?",
            (limit,),
        ).fetchall()
    conn.close()
    return {"count": len(rows), "data": [dict(r) for r in rows]}


# ==========================================
# ENDPOINTS OTA FIRMWARE UPDATE
# ==========================================
@app.get("/api/firmware/latest")
def check_latest_firmware():
    """ESP32 memanggil endpoint ini untuk cek apakah ada firmware kalibrasi terbaru."""
    return {
        "version": LATEST_FIRMWARE_VERSION,
        "filename": LATEST_FIRMWARE_FILE,
        "download_path": f"/api/firmware/download/{LATEST_FIRMWARE_FILE}",
    }


@app.get("/api/firmware/download/{filename}")
def download_firmware(filename: str):
    """Melayani file .bin firmware untuk diunduh oleh ESP32 via HTTP OTA."""
    safe_name = os.path.basename(filename)
    file_path = os.path.join(FIRMWARE_DIR, safe_name)
    if not os.path.exists(file_path):
        raise HTTPException(status_code=404, detail="File firmware tidak ditemukan.")
    return FileResponse(file_path, media_type="application/octet-stream", filename=safe_name)
