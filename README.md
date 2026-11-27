# Lobsense MQTT — ESP32-S3

Proyek PlatformIO untuk gateway ESP32-S3 DevKitC-1 tanpa sensor BME. Gateway
membaca DFRobot GNSS TEL0157 dan RTC DS3231 melalui I²C, menerima
pH/TDS/turbidity/DS18B20 dan mengendalikan relay aerator pada board sensor
terpisah melalui RS485, lalu mengirim telemetri dan menerima perintah aerator
melalui MQTT.

## Wi-Fi dan MQTT

Wi-Fi memakai library custom `MakerindoWiFiManager` yang disertakan di
`lib/MakerindoWiFiManager`. Kredensial jaringanBCE9 disimpan di Preferences pada
ESP32. Saat belum ada jaringan tersimpan atau koneksi gagal, perangkat membuka
access point `Lobsense-Setup`; hubungkan ponsel/komputer ke AP dan buka
`http://192.168.4.1` untuk memilih jaringan dan memasukkan password.

Portal saat ini memakai password AP `Lobsense123` (`WIFI_AP_PASSWORD` di
`src/main.cpp`). Ganti dengan password unik (minimal 8 karakter) sebelum
deployment.

Setiap menjalankan target **PlatformIO: Upload**, firmware diberi ID reset baru.
Pada boot pertama setelah upload, firmware menghapus kredensial Wi-Fi tersimpan
satu kali dan portal konfigurasi muncul. Kredensial baru yang dimasukkan lewat
portal akan bertahan pada reboot normal; build tanpa upload tidak mereset Wi-Fi.

Konfigurasi saat ini di `src/main.cpp` memakai broker `103.67.78.91:1883`,
client ID `LOBSTER-ESP32-001`, dan topic telemetry
`lobsense/telemetry/LOBSTER-ESP32-001`. Username/password broker masih kosong;
isi `MQTT_USERNAME` dan `MQTT_PASSWORD` bila broker mewajibkan autentikasi.
Topic perintah aerator tetap `lobsense/aerator`.

## Pin dan perangkat

| Perangkat | ESP32-S3 |
| --- | --- |
| DFRobot GNSS TEL0157 SDA / SCL | GPIO 8 / GPIO 9 |
| RTC DS3231 SDA / SCL | GPIO 8 / GPIO 9 |
| RS485 RX / TX | GPIO 18 / GPIO 17 |
| RS485 DE/RE | GPIO 16 |

GNSS TEL0157 memakai alamat I²C `0x20` dan RTC DS3231 memakai `0x68`; keduanya
berbagi bus I²C. Tidak ada sensor BME di firmware ini, sehingga `ambient_temperature`
dikirim sebagai `null`. Set waktu RTC ke waktu lokal WIB (UTC+7); firmware
mengubahnya menjadi Unix timestamp UTC. Jika RTC belum valid atau flag
oscillator-stop (OSF) DS3231 masih aktif, field `timestamp` dikirim sebagai
`null`. UART RS485 berjalan pada 9600 baud, 8-N-1. Sesuaikan pin dan baud di
`src/main.cpp` bila rangkaian berbeda. Pastikan level tegangan dan ground
perangkat sesuai dengan ESP32-S3.

Pada board sensor ESP32 terpisah, firmware acuan menggunakan pin berikut:

| Sensor/RS485/relay | Board sensor |
| --- | --- |
| pH analog | GPIO 34 |
| TDS analog | GPIO 35 |
| Turbidity analog | GPIO 32 |
| DS18B20 data | GPIO 4 |
| Relay aerator | GPIO 25 |
| RS485 RX / TX | GPIO 16 / GPIO 17 |

Pasang resistor pull-up 4.7 kΩ dari data DS18B20 ke 3.3 V. Pastikan tegangan
output analog tidak melebihi 3.3 V. pH belum menghasilkan nilai sampai tegangan
buffer pH 4 dan pH 7 dikalibrasi pada firmware board sensor. Turbidity yang
dikirim saat ini adalah tegangan AO, bukan NTU terkalibrasi.

## Protokol RS485

Board sensor (ESP32 terpisah) membaca pH, TDS, turbidity, dan DS18B20, serta
harus menerima baris `GET,<CRC16-HEX>` dan `RELAY,ON,<CRC16-HEX>` /
`RELAY,OFF,<CRC16-HEX>`, diakhiri newline. CRC menggunakan polinomial `0x1021`
dan nilai awal `0xFFFF`. Untuk permintaan data, board membalas:

```text
DATA,<sequence>,<ph>,<tds_ppm>,<turbidity_voltage>,<water_temperature_c>,<CRC16-HEX>
```

Nilai sensor yang tidak tersedia dikirim sebagai `nan`. Perintah relay harus
dikonfirmasi dengan baris `ACK,ON,<CRC16-HEX>` atau `ACK,OFF,<CRC16-HEX>`.
CRC balasan dihitung atas isi sebelum koma checksum terakhir. Baris dengan
format atau checksum tidak valid diabaikan.

## MQTT

- Telemetri dikirim ke topic `lobsense/telemetry/LOBSTER-ESP32-001` setiap 1
  menit, setelah balasan `GET` RS485 valid dan koneksi MQTT tersedia.
- Perintah aerator diterima dari topic `lobsense/aerator` dengan payload tepat
  `ON` atau `OFF`. Perintah dikirim melalui RS485 dan dicoba ulang sampai ACK
  valid diterima.
- Payload mengikuti struktur WQMS dengan `serial_number`, `timestamp`,
  `cage_code`, koordinat GNSS, serta `raw_values`. Suhu air berasal dari
  DS18B20. Tidak ada BME sehingga `ambient_temperature` bernilai `null`.
  pH/TDS berasal dari board sensor lewat RS485. Data DO, flow, daya, dan status
  pompa yang tidak diukur oleh program ini dikirim sebagai `null`. Field
  turbidity bernama `turbidity_voltage` karena board mengirim tegangan AO,
  bukan NTU terkalibrasi. Lokasi dan altitude dikirim `null` sebelum GNSS
  mendapat fix.

Contoh payload (nilai selain `null` hanya ilustrasi):

```json
{
  "serial_number": "IOT-NODE-001",
  "timestamp": 1729504852,
  "cage_code": "CAGE-A01",
  "latitude": -8.652930,
  "longitude": 116.319519,
  "altitude": 1.20,
  "raw_values": {
    "temperature_node": 27.45,
    "ambient_temperature": null,
    "ph": 7.82,
    "tds": 420.5,
    "raw_dissolved_oxygen": null,
    "turbidity_voltage": 1.234,
    "flow_rate": null,
    "solar_voltage": null,
    "solar_current": null,
    "battery_voltage": null,
    "battery_current": null,
    "pump_status": null
  }
}
```

Serial Monitor pada 115200 baud menampilkan diagnostik. MQTT memakai port
non-TLS `1883`; pastikan koneksi jaringan dapat menjangkau broker dan isi
kredensial bila autentikasi diperlukan. Konfigurasi AP juga perlu diganti
sebelum perangkat dipasang di lapangan.

## Build dan upload

1. Buka folder ini di VS Code dengan ekstensi PlatformIO atau gunakan PlatformIO
   CLI.
2. Build environment `esp32-s3-devkitc-1`.
3. Hubungkan board, upload firmware, lalu buka Serial Monitor pada 115200 baud.
