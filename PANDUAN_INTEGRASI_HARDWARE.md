# Panduan Integrasi Hardware Lobsense (DO-BT188 BLE, RS485 & Gateway MQTT)

Dokumen ini ditujukan untuk **Tim Hardware** dalam rangka perakitan, konfigurasi, flashing, dan pengujian integrasi sensor **Dissolved Oxygen (DO-BT188)** ke dalam sistem multi-board Lobsense.

---

## 1. Arsitektur Sistem & Alur Komunikasi

Sistem pemantauan kolam lobster Lobsense menggunakan arsitektur **Dual-ESP32** terisolasi yang dihubungkan melalui bus industri **RS485**:

```
+------------------------------------+
|         Sensor DO-BT188            |
|       (MAC: DC:23:52:33:20:8B)     |
+------------------------------------+
                  |
                  | [BLE 2.4 GHz - Service 0xFD50]
                  v
+------------------------------------+
|       Lobsense-Sensor-Relay        |
|     (ESP32-WROOM-32E N4 / DevKit)  |
|                                    |
| - Analog: ADS1115 (pH, TDS, Turb)  |
| - 1-Wire: DS18B20 (Suhu Air)       |
| - Kontrol: Aerator & Feeder Relay  |
| - BLE: DO-BT188 Client             |
| - RS485: Slave Node (9600 bps)     |
+------------------------------------+
                  |
                  | [RS485 Bus: A (+), B (-), GND]
                  | Frame: DATA,seq,ph,tds,turb,temp,do,CRC
                  v
+------------------------------------+
|          Lobsense-MQTT             |
|       (ESP32-S3-DevKitC-1)         |
|                                    |
| - I2C: DFRobot GNSS TEL0157 (GPS)  |
| - I2C: RTC DS3231 (Timestamp)      |
| - RS485: Master Poller             |
| - Network: WiFiManager & TLS MQTT  |
| - Broker: 103.67.78.91:1883        |
+------------------------------------+
```

### Mengapa BLE ditempatkan di Board Relay?
1. **Zero RF Interference di Gateway:** ESP32-S3 gateway menangani beban berat jaringan (Wi-Fi 2.4 GHz, MQTT TCP/IP, I2C GNSS, RTC). Menghilangkan stack Bluetooth dari ESP32-S3 mencegah crash memory controller radio (*btdm panic*) dan perebutan antena 2.4 GHz.
2. **Utilisasi Board Relay Maksimal:** Board Relay (ESP32-WROOM-32E) tidak menggunakan Wi-Fi sama sekali, sehingga radio Bluetooth-nya menganggur 100% dan bebas didedikasikan untuk membaca sensor DO-BT188 secara kontinu tanpa interferensi.

---

## 2. Tabel Pinout & Pengkabelan (Wiring)

### A. Board 1: Lobsense-Sensor-Relay (`ESP32-WROOM-32E N4`)
| Komponen / Fungsi | Pin ESP32 Relay | Keterangan / Modul |
| :--- | :--- | :--- |
| **RS485 RX** | **GPIO 19** | Terhubung ke pin RO modul MAX485/RS485 |
| **RS485 TX** | **GPIO 18** | Terhubung ke pin DI modul MAX485/RS485 |
| **I2C SDA** | **GPIO 21** | Terhubung ke pin SDA modul ADC ADS1115 (0x48) |
| **I2C SCL** | **GPIO 22** | Terhubung ke pin SCL modul ADC ADS1115 (0x48) |
| **DS18B20 (1-Wire)** | **GPIO 4** | Sensor suhu air (butuh pull-up 4.7kΩ ke 3.3V) |
| **Relay Aerator 1** | **GPIO 16** | Kontrol pompa aerator 1 |
| **Relay Aerator 2** | **GPIO 17** | Kontrol pompa aerator 2 |
| **Feeder (Pakan)** | **GPIO 15** | Trigger pulsa 400ms (Active-LOW, IDLE=HIGH) |
| **DO-BT188** | **Wireless BLE** | Tuya BLE v4 Encrypted Client (MAC: `DC:23:52:33:20:8B`) |

*Catatan Saluran ADS1115:*
- Channel `A0` : Sensor pH Air
- Channel `A1` : Sensor TDS Air
- Channel `A2` : Sensor Kekeruhan Air (Turbidity)

---

### B. Board 2: Lobsense-MQTT (`ESP32-S3-DevKitC-1`)
| Komponen / Fungsi | Pin ESP32-S3 | Keterangan / Modul |
| :--- | :--- | :--- |
| **RS485 RX** | **GPIO 18** | Terhubung ke pin RO modul MAX485/RS485 |
| **RS485 TX** | **GPIO 17** | Terhubung ke pin DI modul MAX485/RS485 |
| **I2C SDA** | **GPIO 8** | Terhubung ke pin SDA DFRobot GNSS & DS3231 |
| **I2C SCL** | **GPIO 9** | Terhubung ke pin SCL DFRobot GNSS & DS3231 |
| **Wi-Fi** | Antena On-Board | Portal Setup: `Lobsense-Setup` / `Lobsense123` |

---

### C. Sambungan Bus RS485 Antara Dua Board
Pastikan jalur transmisi RS485 terhubung sebagai berikut:
- **Pin A (+)** modul RS485 Relay $\leftrightarrow$ **Pin A (+)** modul RS485 MQTT
- **Pin B (-)** modul RS485 Relay $\leftrightarrow$ **Pin B (-)** modul RS485 MQTT
- **GND** modul RS485 $\leftrightarrow$ **Common Ground (GND)** sistem

---

## 3. Spesifikasi Protokol RS485

- **Baud Rate:** `9600 bps`, 8 Data Bits, No Parity, 1 Stop Bit (`SERIAL_8N1`).
- **Format Checksum:** CRC16-CCITT (Polynomial `0x1021`, Initial `0xFFFF`), diwakili 4 digit heksadesimal huruf kapital di akhir paket sebelum `\n`.

### A. Perintah Query (Master $\rightarrow$ Slave)
```text
GET,XXXX\n
```

### B. Paket Respons Telemetri Sensor (Slave $\rightarrow$ Master)
```text
DATA,<sequence>,<ph>,<tds>,<turbidity>,<water_temperature>,<dissolved_oxygen>,<CRC16>\n
```

**Contoh Paket Valid (DO Terbaca):**
```text
DATA,101,7.25,450.0,1.250,28.50,7.13,D531
```
*Artinya:* Urutan #101, pH=7.25, TDS=450.0 ppm, Turbidity=1.250 V, Suhu=28.50 °C, Dissolved Oxygen = **7.13 mg/L**.

**Contoh Paket Fallback (Sensor DO Belum Terhubung / Habis Baterai):**
```text
DATA,102,7.10,420.0,1.100,28.00,nan,8AD3
```
*Artinya:* Jika DO bernilai `nan`, Gateway MQTT akan otomatis mengirimkan nilai `null` ke cloud JSON tanpa menyebabkan sistem hang/crash.

---

## 4. Panduan Flashing Firmware

Firmware dikembangkan menggunakan PlatformIO. Anda dapat mem-flash langsung menggunakan **VS Code dengan ekstensi PlatformIO** atau melalui **Terminal CLI**.

### Langkah Flashing Board 1: Lobsense-Sensor-Relay
1. Buka folder `firmware/Lobsense-Sensor-Relay` di VS Code.
2. Sambungkan board **ESP32-WROOM-32E** ke laptop via kabel USB.
3. Jalankan perintah terminal:
   ```bash
   pio run -t upload
   ```
4. Buka Serial Monitor (baud rate **115200**):
   ```bash
   pio device monitor -b 115200
   ```
5. **Log yang diharapkan muncul di Serial Monitor Relay:**
   ```text
   ADS1115 siap pada 0x48.
   [DO_BLE] Inisialisasi Tuya BLE Client untuk target: dc:23:52:33:20:8b
   ESP32 sensor/relay/feeder/DO-BLE siap.
   [DO_BLE] Memulai scan BLE untuk target DO-BT188...
   [DO_BLE] Target Ditemukan! MAC: dc:23:52:33:20:8b | RSSI: -54 dBm | Name: TY
   [DO_BLE] Melakukan koneksi GATT ke sensor DO-BT188...
   [DO_BLE] Sukses terhubung ke GATT DO-BT188!
   [DO_BLE] Service Tuya 0xFD50 berhasil ditemukan!
   [DO_BLE] CCCD Descriptor 0x2902: write result: 1
   [DO_BLE] Memulai Handshake Tuya BLE v4 (0x40) dengan Key4...
   [DO_BLE] Handshake Step 1: Device Info Diterima dari DO-BT188!
   [DO_BLE] Handshake Step 2: Session Key5 Siap. Menjadwalkan CMD_PAIR...
   [DO_BLE] Handshake Step 3: >>> PAIRING TUYA SUKSES! Sesi BLE Terenkripsi Aktif. <<<
   [DO_BLE] -> Time Sync (0x8011) & Query DP (0x0007) terkirim!
   [DO_BLE_DP] DP 0x08 (8): type=2, len=4, raw=272 -> Suhu: 27.2 °C
   [DO_BLE_DP] DP 0x8D (141): type=2, len=4, raw=765 -> DO: 7.65 mg/L
   [DO_BLE] >>> TERDETEKSI KADAR DO: 7.65 mg/L (raw: 765) <<<
   ```

---

### Langkah Flashing Board 2: Lobsense-MQTT
1. Buka folder `firmware/Lobsense-MQTT` di VS Code.
2. Sambungkan board **ESP32-S3** ke laptop via kabel USB.
3. Jalankan perintah terminal:
   ```bash
   pio run -t upload
   ```
4. Buka Serial Monitor (baud rate **115200**):
   ```bash
   pio device monitor -b 115200
   ```
5. **Log yang diharapkan muncul di Serial Monitor Gateway (Polling Tiap 60 Detik):**
   ```text
   ESP32-S3 Gateway mulai: RS485 Master, GNSS I2C, RTC DS3231, MQTT siap.
   [WiFiManager] Wi-Fi tersambung, IP: 192.168.1.x
   [MQTT] Terhubung ke broker 103.67.78.91:1883
   ================= [DEBUG SENSOR & TELEMETRY] =================
   Seq No          : 101
   pH              : 11.57
   TDS             : 125.1 ppm
   Turbidity NTU   : 0.00 NTU
   Water Temp      : 26.31 *C
   Dissolved Oxygen: 7.65 mg/L [RS485 dari Relay Board]
   ==============================================================
   ```

---

## 5. Troubleshooting & Tips Hardware

1. **Auto-Reconnect Sensor DO-BT188:**
   - Jika sensor DO dimatikan, dipindahkan ke luar jangkauan, atau kehabisan baterai, ESP32 Relay akan otomatis mendeteksi diskoneksi dan menjalankan *background scanner* tiap 15 detik.
   - Saat sensor dinyalakan kembali di dekat ESP32, sistem akan **otomatis tersambung kembali (*auto-reconnect*) dalam 5–15 detik** tanpa perlu menekan tombol restart/EN pada ESP32.
2. **Kalibrasi Sensor Kekeruhan (TS-300B):**
   - Rangkaian TS-300B + ADC ADS1115 pada air bersih menghasilkan tegangan optik maksimum stabil di `1.442 V` (terkalibrasi sebagai `0.00 NTU`).
   - Formula baru berbasis hukum atenuasi optik eksponensial (Beer-Lambert), stabil dari lonjakan noise milivolt.
3. **Sensor DO-BT188 Menampilkan 000.0 di Layar:**
   - Pastikan tutup membran probe DO terpasang rapat dan basah dengan elektrolit.
   - Lakukan kalibrasi udara (100% saturasi) dengan menekan tombol CAL sesuai manual probe jika diperlukan.
4. **Kabel RS485 Terbalik:**
   - Jika log Gateway selalu menampilkan `Timeout menunggu data ESP32 sensor melalui RS485`, periksa polaritas kabel **A** dan **B**. Tukar kabel A dan B jika perlu.
5. **Penyimpanan Flash Board Relay:**
   - Firmware Relay telah dikonfigurasi dengan skema partisi `min_spiffs.csv` (alokasi memori aplikasi 1.9MB), sehingga pemakaian flash hanya **57.6%** dan RAM **13.2%** pada chip ESP32-WROOM-32E 4MB.
