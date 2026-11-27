#include <Arduino.h>
#include <DFRobot_GNSS.h>
#include <MakerindoWiFiManager.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <WiFi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "secret.h"

#ifndef WIFI_CREDENTIALS_RESET_ID
#define WIFI_CREDENTIALS_RESET_ID 0
#endif

// Wi-Fi Setup Portal
const char WIFI_PREFERENCES_NAMESPACE[] = "lobsense-wifi";
const char RESET_PREFERENCES_NAMESPACE[] = "lobsense-reset";
const char RESET_PREFERENCES_KEY[] = "wifi-reset-id";
constexpr uint32_t WIFI_RESET_ID = WIFI_CREDENTIALS_RESET_ID;

// MQTT Configuration
const char MQTT_CLIENT_ID[] = "LOBSTER-ESP32-001";
const char MQTT_TELEMETRY_TOPIC[] = "lobsense/telemetry/LOBSTER-ESP32-001";
const char MQTT_AERATOR_TOPIC[] = "lobsense/aerator";
const char MQTT_FEEDER_TOPIC[] = "lobsense/feeder"; 
const char WQMS_SERIAL_NUMBER[] = "IOT-NODE-001";
const char WQMS_CAGE_CODE[] = "CAGE-A01";

// ESP32-S3 DevKit Pins
const int I2C_SDA_PIN = 8;
const int I2C_SCL_PIN = 9;
const int RS485_RX_PIN = 18;
const int RS485_TX_PIN = 17;
const uint8_t RTC_I2C_ADDRESS = 0x68;
const uint32_t RS485_BAUD = 9600;

// Timing Constants
const uint32_t POLL_INTERVAL_MS = 60000; // 60 detik sekali (1 menit)
const uint32_t MQTT_RETRY_INTERVAL_MS = 5000;
const uint32_t COMMAND_RETRY_INTERVAL_MS = 1000;
const uint32_t GNSS_RETRY_INTERVAL_MS = 5000;
const int32_t RTC_UTC_OFFSET_SECONDS = 7 * 60 * 60;

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
HardwareSerial rs485(1);
DFRobot_GNSS_I2C gnss(&Wire, GNSS_DEVICE_ADDR);
MakerindoWiFiManager wifiManager;

bool resetWifiCredentialsForUpload() {
  if (WIFI_RESET_ID == 0) return true;

  Preferences resetPreferences;
  if (!resetPreferences.begin(RESET_PREFERENCES_NAMESPACE, false)) {
    Serial.println(F("[WiFiManager] Gagal membuka penanda reset Wi-Fi."));
    return false;
  }
  if (resetPreferences.getUInt(RESET_PREFERENCES_KEY, 0) == WIFI_RESET_ID) {
    resetPreferences.end();
    return true;
  }
  resetPreferences.end();

  Preferences wifiPreferences;
  if (!wifiPreferences.begin(WIFI_PREFERENCES_NAMESPACE, false)) {
    Serial.println(F("[WiFiManager] Gagal membuka kredensial Wi-Fi."));
    return false;
  }
  const bool credentialsCleared = wifiPreferences.clear();
  wifiPreferences.end();
  if (!credentialsCleared) {
    Serial.println(F("[WiFiManager] Gagal menghapus kredensial Wi-Fi."));
    return false;
  }

  if (!resetPreferences.begin(RESET_PREFERENCES_NAMESPACE, false)) {
    Serial.println(F("[WiFiManager] Gagal menyimpan penanda reset Wi-Fi."));
    return false;
  }
  const size_t bytesWritten = resetPreferences.putUInt(RESET_PREFERENCES_KEY, WIFI_RESET_ID);
  const bool resetRecorded = (bytesWritten == sizeof(WIFI_RESET_ID)) &&
                             (resetPreferences.getUInt(RESET_PREFERENCES_KEY, 0) == WIFI_RESET_ID);
  resetPreferences.end();
  if (!resetRecorded) {
    Serial.println(F("[WiFiManager] Gagal memverifikasi penanda reset Wi-Fi."));
    return false;
  }

  Serial.printf("[WiFiManager] Kredensial Wi-Fi dihapus untuk upload %lu.\n",
                static_cast<unsigned long>(WIFI_RESET_ID));
  return true;
}

uint32_t lastPollAt = 0;
bool initialTelemetrySent = false;
uint32_t lastMqttRetryAt = 0;
uint32_t lastAeratorRetryAt = 0;
uint32_t lastFeederRetryAt = 0;
uint32_t lastGnssRetryAt = 0;

int8_t pendingAeratorCommand = -1; // -1: idle, 1: ON, 0: OFF
int8_t pendingFeederCommand = -1;  // -1: idle, 1: ON, 0: OFF
bool gnssAvailable = false;

struct SensorReadings {
  uint32_t sequence;
  float ph;
  float tdsPpm;
  float turbidityVoltage;
  float waterTemperatureC;
  float dissolvedOxygen;
  bool phValid;
  bool tdsValid;
  bool turbidityValid;
  bool temperatureValid;
  bool doValid;
};

uint16_t crc16(const char *data) {
  uint16_t crc = 0xFFFF;
  while (*data != '\0') {
    crc ^= static_cast<uint8_t>(*data++) << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
  }
  return crc;
}

uint8_t bcdToDecimal(uint8_t value) {
  return static_cast<uint8_t>((value >> 4) * 10 + (value & 0x0F));
}

bool readRtcRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(RTC_I2C_ADDRESS);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0 ||
      Wire.requestFrom(RTC_I2C_ADDRESS, static_cast<uint8_t>(1)) != 1) {
    return false;
  }
  value = Wire.read();
  return true;
}

bool isLeapYear(uint16_t year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

uint8_t daysInMonth(uint16_t year, uint8_t month) {
  constexpr uint8_t DAYS_PER_MONTH[] = {31, 28, 31, 30, 31, 30,
                                        31, 31, 30, 31, 30, 31};
  if (month == 2 && isLeapYear(year)) return 29;
  return DAYS_PER_MONTH[month - 1];
}

bool readRtcUnixTimestamp(uint32_t &timestamp) {
  Wire.beginTransmission(RTC_I2C_ADDRESS);
  Wire.write(static_cast<uint8_t>(0));
  if (Wire.endTransmission(false) != 0 ||
      Wire.requestFrom(RTC_I2C_ADDRESS, static_cast<uint8_t>(7)) != 7) {
    return false;
  }

  const uint8_t secondsRegister = Wire.read();
  const uint8_t minutesRegister = Wire.read();
  const uint8_t hoursRegister = Wire.read();
  Wire.read();
  const uint8_t dayOfMonthRegister = Wire.read();
  const uint8_t monthRegister = Wire.read();
  const uint8_t yearRegister = Wire.read();

  uint8_t rtcStatus = 0;
  if (!readRtcRegister(0x0F, rtcStatus) || (rtcStatus & 0x80) != 0) return false;

  const uint8_t second = bcdToDecimal(secondsRegister & 0x7F);
  const uint8_t minute = bcdToDecimal(minutesRegister & 0x7F);
  uint8_t hour = 0;
  if ((hoursRegister & 0x40) != 0) {
    const uint8_t hour12 = bcdToDecimal(hoursRegister & 0x1F);
    hour = static_cast<uint8_t>((hour12 % 12) + ((hoursRegister & 0x20) != 0 ? 12 : 0));
  } else {
    hour = bcdToDecimal(hoursRegister & 0x3F);
  }

  const uint8_t dayOfMonth = bcdToDecimal(dayOfMonthRegister & 0x3F);
  const uint8_t month = bcdToDecimal(monthRegister & 0x1F);
  const uint16_t year = static_cast<uint16_t>(2000 + bcdToDecimal(yearRegister));
  if (second > 59 || minute > 59 || hour > 23 || month < 1 || month > 12 ||
      dayOfMonth < 1 || dayOfMonth > daysInMonth(year, month)) {
    return false;
  }

  int64_t daysSinceEpoch = 0;
  for (uint16_t calendarYear = 1970; calendarYear < year; ++calendarYear) {
    daysSinceEpoch += isLeapYear(calendarYear) ? 366 : 365;
  }
  for (uint8_t calendarMonth = 1; calendarMonth < month; ++calendarMonth) {
    daysSinceEpoch += daysInMonth(year, calendarMonth);
  }
  daysSinceEpoch += dayOfMonth - 1;

  const int64_t utcTimestamp =
      daysSinceEpoch * 86400 + hour * 3600 + minute * 60 + second -
      RTC_UTC_OFFSET_SECONDS;
  if (utcTimestamp < 0 || utcTimestamp > static_cast<int64_t>(UINT32_MAX)) {
    return false;
  }

  timestamp = static_cast<uint32_t>(utcTimestamp);
  return true;
}

bool parseFloatField(const char *text, float &value) {
  if (text == nullptr || *text == '\0') return false;
  char *end = nullptr;
  value = strtof(text, &end);
  return end != text && *end == '\0' && isfinite(value);
}

bool parseNullableFloatField(const char *text, float &value, bool &valid) {
  if (text == nullptr) return false;
  if (strcmp(text, "nan") == 0) {
    value = 0.0f;
    valid = false;
    return true;
  }
  valid = parseFloatField(text, value);
  return valid;
}

bool parseSensorFrame(char *line, SensorReadings &readings) {
  char *checksumSeparator = strrchr(line, ',');
  if (checksumSeparator == nullptr || checksumSeparator[1] == '\0') return false;

  char *checksumEnd = nullptr;
  const unsigned long receivedChecksum = strtoul(checksumSeparator + 1, &checksumEnd, 16);
  if (checksumEnd == checksumSeparator + 1 || *checksumEnd != '\0' || receivedChecksum > 0xFFFF) {
    return false;
  }
  *checksumSeparator = '\0';
  if (crc16(line) != static_cast<uint16_t>(receivedChecksum)) return false;

  char *savePointer = nullptr;
  char *token = strtok_r(line, ",", &savePointer);
  if (token == nullptr || strcmp(token, "DATA") != 0) return false;

  token = strtok_r(nullptr, ",", &savePointer);
  if (token == nullptr) return false;
  char *sequenceEnd = nullptr;
  const unsigned long sequence = strtoul(token, &sequenceEnd, 10);
  if (sequenceEnd == token || *sequenceEnd != '\0' || sequence > 0xFFFFFFFF) return false;
  readings.sequence = static_cast<uint32_t>(sequence);

  token = strtok_r(nullptr, ",", &savePointer);
  if (!parseNullableFloatField(token, readings.ph, readings.phValid)) return false;

  token = strtok_r(nullptr, ",", &savePointer);
  if (!parseNullableFloatField(token, readings.tdsPpm, readings.tdsValid)) return false;

  token = strtok_r(nullptr, ",", &savePointer);
  if (!parseNullableFloatField(token, readings.turbidityVoltage, readings.turbidityValid)) return false;

  token = strtok_r(nullptr, ",", &savePointer);
  if (!parseNullableFloatField(token, readings.waterTemperatureC, readings.temperatureValid)) return false;

  token = strtok_r(nullptr, ",", &savePointer);
  if (!parseNullableFloatField(token, readings.dissolvedOxygen, readings.doValid)) return false;

  return strtok_r(nullptr, ",", &savePointer) == nullptr;
}

bool sendCommandAndReceive(const char *command, char *response,
                           size_t responseSize, uint32_t timeoutMs) {
  while (rs485.available() > 0) rs485.read();

  char frame[64];
  const int frameLength = snprintf(frame, sizeof(frame), "%s,%04X\n",
                                   command,
                                   static_cast<unsigned int>(crc16(command)));
  if (frameLength < 0 || static_cast<size_t>(frameLength) >= sizeof(frame)) {
    Serial.println(F("Perintah RS485 terlalu panjang."));
    return false;
  }

  Serial.print(F("[RS485 TX] Mengirim: "));
  Serial.print(frame);

  rs485.write(reinterpret_cast<const uint8_t *>(frame), static_cast<size_t>(frameLength));
  rs485.flush();

  size_t length = 0;
  const uint32_t startedAt = millis();
  while (static_cast<uint32_t>(millis() - startedAt) < timeoutMs) {
    while (rs485.available() > 0) {
      const char incoming = static_cast<char>(rs485.read());
      if (incoming == '\n') {
        response[length] = '\0';
        if (length > 0 && response[length - 1] == '\r') {
          response[length - 1] = '\0';
        }
        Serial.print(F("[RS485 RX LENGKAP] "));
        Serial.println(response);
        return length > 0;
      }
      if (length + 1 < responseSize) {
        response[length++] = incoming;
      } else {
        response[0] = '\0';
        Serial.println(F("Balasan RS485 terlalu panjang; dibuang."));
        return false;
      }
    }
    delay(1);
  }
  response[length] = '\0';
  if (length > 0) {
    Serial.printf("[RS485 RX SEBAGIAN (tanpa newline)]: '%s' (Hex: ", response);
    for (size_t i = 0; i < length; ++i) {
      Serial.printf("%02X ", static_cast<uint8_t>(response[i]));
    }
    Serial.println(F(")"));
  } else {
    Serial.println(F("[RS485 RX] 0 byte diterima (jalur hening total)."));
  }
  return false;
}

bool nullableJsonField(char *output, size_t outputSize, bool valid,
                       double value, uint8_t decimals) {
  if (!valid || !isfinite(value)) {
    return snprintf(output, outputSize, "null") > 0;
  }
  return snprintf(output, outputSize, "%.*f", decimals, value) > 0;
}

void printDebugSensor(const SensorReadings &readings, uint32_t timestamp,
                      bool gpsLocationValid, double lat, double lon, double alt) {
  Serial.println(F("\n================= [DEBUG SENSOR & TELEMETRY] ================="));
  Serial.printf("Seq No          : %lu\n", static_cast<unsigned long>(readings.sequence));
  Serial.printf("Timestamp (UTC) : %lu\n", static_cast<unsigned long>(timestamp));
  
  if (readings.phValid)           Serial.printf("pH              : %.2f\n", readings.ph);
  else                            Serial.println(F("pH              : INVALID / NULL"));
  
  if (readings.tdsValid)          Serial.printf("TDS             : %.1f ppm\n", readings.tdsPpm);
  else                            Serial.println(F("TDS             : INVALID / NULL"));
  
  if (readings.turbidityValid)    Serial.printf("Turbidity       : %.2f NTU\n", readings.turbidityVoltage);
  else                            Serial.println(F("Turbidity       : INVALID / NULL"));
  
  if (readings.temperatureValid)  Serial.printf("Water Temp      : %.2f *C\n", readings.waterTemperatureC);
  else                            Serial.println(F("Water Temp      : INVALID / NULL"));

  if (readings.doValid) {
    Serial.printf("Dissolved Oxygen: %.2f mg/L [RS485 dari Relay Board]\n", readings.dissolvedOxygen);
  } else {
    Serial.println(F("Dissolved Oxygen: NULL / OFFLINE (RS485 nan)"));
  }

  if (gpsLocationValid) {
    Serial.printf("GPS Location    : Lat=%.6f, Lon=%.6f, Alt=%.2f m\n", lat, lon, alt);
  } else {
    Serial.println(F("GPS Location    : No Fix / Unavailable"));
  }
  Serial.println(F("==============================================================\n"));
}

void publishTelemetry(const SensorReadings &readings) {
  if (!mqttClient.connected()) return;

  char phField[16];
  char tdsField[16];
  char turbidityField[16];
  char waterTemperatureField[16];
  char latitudeField[24];
  char longitudeField[24];
  char altitudeField[24];
  char timestampField[16];
  char rawDissolvedOxygenField[8];
  char pumpStatusField[8];

  uint32_t timestamp = 0;
  if (readRtcUnixTimestamp(timestamp)) {
    snprintf(timestampField, sizeof(timestampField), "%lu", static_cast<unsigned long>(timestamp));
  } else {
    snprintf(timestampField, sizeof(timestampField), "null");
    Serial.println(F("RTC DS3231 tidak valid; timestamp dikirim null."));
  }

  nullableJsonField(phField, sizeof(phField), readings.phValid, readings.ph, 2);
  nullableJsonField(tdsField, sizeof(tdsField), readings.tdsValid, readings.tdsPpm, 1);
  nullableJsonField(turbidityField, sizeof(turbidityField), readings.turbidityValid, readings.turbidityVoltage, 3);
  nullableJsonField(waterTemperatureField, sizeof(waterTemperatureField), readings.temperatureValid, readings.waterTemperatureC, 2);

  bool gpsLocationValid = false;
  bool gpsAltitudeValid = false;
  double latitudeDegrees = 0.0;
  double longitudeDegrees = 0.0;
  double altitudeMeters = 0.0;
  if (gnssAvailable) {
    const sLonLat_t latitude = gnss.getLat();
    const sLonLat_t longitude = gnss.getLon();
    const uint8_t satellitesUsed = gnss.getNumSatUsed();
    latitudeDegrees = latitude.latitudeDegree;
    longitudeDegrees = longitude.lonitudeDegree;
    if (latitude.latDirection == 'S') latitudeDegrees = -latitudeDegrees;
    if (longitude.lonDirection == 'W') longitudeDegrees = -longitudeDegrees;
    altitudeMeters = gnss.getAlt();

    gpsLocationValid =
        satellitesUsed > 0 && isfinite(latitudeDegrees) &&
        isfinite(longitudeDegrees) && latitudeDegrees >= -90.0 &&
        latitudeDegrees <= 90.0 && longitudeDegrees >= -180.0 &&
        longitudeDegrees <= 180.0;
    gpsAltitudeValid = satellitesUsed > 0 && isfinite(altitudeMeters);
  }
  nullableJsonField(latitudeField, sizeof(latitudeField), gpsLocationValid, latitudeDegrees, 6);
  nullableJsonField(longitudeField, sizeof(longitudeField), gpsLocationValid, longitudeDegrees, 6);
  nullableJsonField(altitudeField, sizeof(altitudeField), gpsAltitudeValid, altitudeMeters, 2);

  if (readings.doValid) {
    snprintf(rawDissolvedOxygenField, sizeof(rawDissolvedOxygenField), "%.2f", readings.dissolvedOxygen);
  } else {
    snprintf(rawDissolvedOxygenField, sizeof(rawDissolvedOxygenField), "null");
  }
  snprintf(pumpStatusField, sizeof(pumpStatusField), "null");

  // Cetak Debug Monitor Sensor
  printDebugSensor(readings, timestamp, gpsLocationValid, latitudeDegrees, longitudeDegrees, altitudeMeters);

  char payload[768];
  const int payloadLength = snprintf(
      payload, sizeof(payload),
      "{\"serial_number\":\"%s\",\"timestamp\":%s,"
      "\"cage_code\":\"%s\",\"latitude\":%s,\"longitude\":%s,"
      "\"altitude\":%s,\"raw_values\":{"
      "\"temperature_node\":%s,"
      "\"ph\":%s,\"tds\":%s,\"raw_dissolved_oxygen\":%s,"
      "\"turbidity\":%s,\"turbidity_voltage\":%s,\"pump_status\":%s}}",
      WQMS_SERIAL_NUMBER, timestampField, WQMS_CAGE_CODE, latitudeField,
      longitudeField, altitudeField, waterTemperatureField, phField, tdsField,
      rawDissolvedOxygenField, turbidityField, turbidityField, pumpStatusField);

  if (payloadLength < 0 || static_cast<size_t>(payloadLength) >= sizeof(payload)) {
    Serial.println(F("Payload telemetry terlalu panjang."));
    return;
  }
  if (!mqttClient.publish(MQTT_TELEMETRY_TOPIC, payload)) {
    Serial.println(F("Gagal publish telemetry MQTT."));
  } else {
    Serial.print(F("MQTT TX: "));
    Serial.println(payload);
  }
}

// Handler untuk Relay Aerator
void handleAeratorCommand() {
  if (pendingAeratorCommand < 0) return;
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastAeratorRetryAt) < COMMAND_RETRY_INTERVAL_MS) {
    return;
  }
  lastAeratorRetryAt = now;

  const bool turnOn = (pendingAeratorCommand == 1);
  const char *command = turnOn ? "RELAY,ON" : "RELAY,OFF";
  char response[64];
  Serial.printf("[Relay] Mengirim perintah RS485: %s ...\n", command);
  if (!sendCommandAndReceive(command, response, sizeof(response), 500)) {
    Serial.println(F("[Relay] Timeout / tidak ada balasan dari ESP32 sensor."));
    return;
  }

  char expectedPayload[16];
  snprintf(expectedPayload, sizeof(expectedPayload), "ACK,%s", turnOn ? "ON" : "OFF");
  char *checksumSeparator = strrchr(response, ',');
  bool validAck = false;
  if (checksumSeparator != nullptr && checksumSeparator[1] != '\0') {
    char *checksumEnd = nullptr;
    const unsigned long received = strtoul(checksumSeparator + 1, &checksumEnd, 16);
    if (checksumEnd != checksumSeparator + 1 && *checksumEnd == '\0' && received <= 0xFFFF) {
      *checksumSeparator = '\0';
      validAck = (strcmp(response, expectedPayload) == 0) &&
                 (crc16(response) == static_cast<uint16_t>(received));
    }
  }

  if (!validAck) {
    Serial.printf("[Relay] Balasan tidak valid: '%s'\n", response);
    return;
  }

  pendingAeratorCommand = -1;
  Serial.printf("[Relay] Sukses: Aerator %s dikonfirmasi oleh node sensor.\n", turnOn ? "ON" : "OFF");
}

// Handler untuk Feeder Motor
void handleFeederCommand() {
  if (pendingFeederCommand < 0) return;
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastFeederRetryAt) < COMMAND_RETRY_INTERVAL_MS) {
    return;
  }
  lastFeederRetryAt = now;

  const bool turnOn = (pendingFeederCommand == 1);
  const char *command = turnOn ? "FEEDER,ON" : "FEEDER,OFF";
  char response[64];
  Serial.printf("[Feeder] Mengirim perintah RS485: %s ...\n", command);
  if (!sendCommandAndReceive(command, response, sizeof(response), 500)) {
    Serial.println(F("[Feeder] Timeout / tidak ada balasan dari ESP32 sensor."));
    return;
  }

  char expectedPayload[16];
  snprintf(expectedPayload, sizeof(expectedPayload), "ACK,FEEDER,%s", turnOn ? "ON" : "OFF");
  char *checksumSeparator = strrchr(response, ',');
  bool validAck = false;
  if (checksumSeparator != nullptr && checksumSeparator[1] != '\0') {
    char *checksumEnd = nullptr;
    const unsigned long received = strtoul(checksumSeparator + 1, &checksumEnd, 16);
    if (checksumEnd != checksumSeparator + 1 && *checksumEnd == '\0' && received <= 0xFFFF) {
      *checksumSeparator = '\0';
      validAck = (strcmp(response, expectedPayload) == 0) &&
                 (crc16(response) == static_cast<uint16_t>(received));
    }
  }

  if (!validAck) {
    Serial.printf("[Feeder] Balasan tidak valid: '%s'\n", response);
    return;
  }

  pendingFeederCommand = -1;
  Serial.printf("[Feeder] Sukses: Feeder %s dikonfirmasi oleh node sensor.\n", turnOn ? "ON" : "OFF");
}

// Fungsi helper untuk mengekstrak perintah ON/OFF dari raw string atau JSON payload
int parseOnOffCommand(const char *payloadStr) {
  if (payloadStr == nullptr || payloadStr[0] == '\0') return -1;

  // Cek jika plain text
  if (strcasecmp(payloadStr, "ON") == 0 || strcasecmp(payloadStr, "\"ON\"") == 0 ||
      strcasecmp(payloadStr, "1") == 0 || strcasecmp(payloadStr, "true") == 0) {
    return 1;
  }
  if (strcasecmp(payloadStr, "OFF") == 0 || strcasecmp(payloadStr, "\"OFF\"") == 0 ||
      strcasecmp(payloadStr, "0") == 0 || strcasecmp(payloadStr, "false") == 0) {
    return 0;
  }

  // Cek jika berbentuk JSON (misal {"status":"ON"}, {"state":true}, {"action":"ON"}, dll)
  // Cari kata kunci status ON/true/1
  if (strstr(payloadStr, "\"ON\"") != nullptr || strstr(payloadStr, "\"on\"") != nullptr ||
      strstr(payloadStr, ":true") != nullptr || strstr(payloadStr, ": true") != nullptr ||
      strstr(payloadStr, ":1") != nullptr || strstr(payloadStr, ": 1") != nullptr) {
    return 1;
  }

  // Cari kata kunci status OFF/false/0
  if (strstr(payloadStr, "\"OFF\"") != nullptr || strstr(payloadStr, "\"off\"") != nullptr ||
      strstr(payloadStr, ":false") != nullptr || strstr(payloadStr, ": false") != nullptr ||
      strstr(payloadStr, ":0") != nullptr || strstr(payloadStr, ": 0") != nullptr) {
    return 0;
  }

  return -1; // Format tidak dikenal
}

void mqttCallback(char *topic, uint8_t *payload, unsigned int length) {
  // Salin payload ke string aman null-terminated (mendukung JSON hingga 128 karakter)
  char message[128];
  const unsigned int copyLen = (length < sizeof(message) - 1) ? length : (sizeof(message) - 1);
  memcpy(message, payload, copyLen);
  message[copyLen] = '\0';

  Serial.printf("[MQTT RX] Topik: %s | Pesan: %s\n", topic, message);

  const int cmd = parseOnOffCommand(message);

  if (strcmp(topic, MQTT_AERATOR_TOPIC) == 0) {
    if (cmd == 1) {
      pendingAeratorCommand = 1;
      Serial.println(F("[MQTT] Permintaan Aerator ON diterima."));
    } else if (cmd == 0) {
      pendingAeratorCommand = 0;
      Serial.println(F("[MQTT] Permintaan Aerator OFF diterima."));
    } else {
      Serial.println(F("[MQTT] Payload Aerator tidak valid (harus ON/OFF atau format JSON status)."));
    }
  } else if (strcmp(topic, MQTT_FEEDER_TOPIC) == 0) {
    if (cmd == 1) {
      pendingFeederCommand = 1;
      Serial.println(F("[MQTT] Permintaan Feeder ON diterima."));
    } else if (cmd == 0) {
      pendingFeederCommand = 0;
      Serial.println(F("[MQTT] Permintaan Feeder OFF diterima."));
    } else {
      Serial.println(F("[MQTT] Payload Feeder tidak valid (harus ON/OFF atau format JSON status)."));
    }
  }
}

void serviceMqtt(uint32_t now) {
  if (wifiManager.isConnected() && !mqttClient.connected() &&
      static_cast<uint32_t>(now - lastMqttRetryAt) >= MQTT_RETRY_INTERVAL_MS) {
    lastMqttRetryAt = now;
    const bool connected =
        MQTT_USERNAME[0] == '\0'
            ? mqttClient.connect(MQTT_CLIENT_ID)
            : mqttClient.connect(MQTT_CLIENT_ID, MQTT_USERNAME, MQTT_PASSWORD);
    if (connected) {
      Serial.println(F("MQTT tersambung."));
      if (mqttClient.subscribe(MQTT_AERATOR_TOPIC)) {
        Serial.printf("Berhasil subscribe: %s\n", MQTT_AERATOR_TOPIC);
      }
      if (mqttClient.subscribe(MQTT_FEEDER_TOPIC)) {
        Serial.printf("Berhasil subscribe: %s\n", MQTT_FEEDER_TOPIC);
      }
    } else {
      Serial.print(F("MQTT gagal konek, state="));
      Serial.println(mqttClient.state());
    }
  }
  mqttClient.loop();
}

void serviceGnss(uint32_t now) {
  if (gnssAvailable ||
      static_cast<uint32_t>(now - lastGnssRetryAt) < GNSS_RETRY_INTERVAL_MS) {
    return;
  }
  lastGnssRetryAt = now;
  gnssAvailable = gnss.begin();
  if (gnssAvailable) {
    gnss.enablePower();
    gnss.setGnss(eGPS_BeiDou_GLONASS);
    Serial.println(F("DFRobot GNSS TEL0157 siap melalui I2C."));
  } else {
    Serial.println(F("DFRobot GNSS TEL0157 tidak ditemukan; GPS null."));
  }
}

bool pollSensorEsp32() {
  char response[160];
  bool gotData = sendCommandAndReceive("GET", response, sizeof(response), 2000);
  if (!gotData) {
    // Retry otomatis setelah jeda 200ms jika ada collision/noise pada bus RS485
    delay(200);
    gotData = sendCommandAndReceive("GET", response, sizeof(response), 2000);
  }

  if (!gotData) {
    Serial.println(F("Timeout menunggu data ESP32 sensor melalui RS485 setelah retry. Mengirim heartbeat cadangan..."));
    SensorReadings emptyReadings = {};
    emptyReadings.sequence = 0;
    emptyReadings.phValid = false;
    emptyReadings.tdsValid = false;
    emptyReadings.turbidityValid = false;
    emptyReadings.temperatureValid = false;
    emptyReadings.doValid = false;
    publishTelemetry(emptyReadings);
    return false;
  }

  SensorReadings readings;
  if (!parseSensorFrame(response, readings)) {
    // Coba retry pembacaan sekali lagi jika terjadi error checksum CRC transient
    delay(200);
    if (sendCommandAndReceive("GET", response, sizeof(response), 2000) && parseSensorFrame(response, readings)) {
      publishTelemetry(readings);
      return true;
    }

    Serial.println(F("Data RS485 tidak valid atau CRC tidak cocok. Mengirim heartbeat cadangan..."));
    SensorReadings emptyReadings = {};
    emptyReadings.sequence = 0;
    emptyReadings.phValid = false;
    emptyReadings.tdsValid = false;
    emptyReadings.turbidityValid = false;
    emptyReadings.temperatureValid = false;
    emptyReadings.doValid = false;
    publishTelemetry(emptyReadings);
    return false;
  }

  publishTelemetry(readings);
  return true;
}

void setup() {
  Serial.begin(115200);

  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  lastGnssRetryAt = millis() - GNSS_RETRY_INTERVAL_MS;
  serviceGnss(millis());

  rs485.begin(RS485_BAUD, SERIAL_8N1, RS485_RX_PIN, RS485_TX_PIN);

  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(768);

  if (!resetWifiCredentialsForUpload()) {
    Serial.println(F("[WiFiManager] Reset tidak berhasil; mencoba Wi-Fi tersimpan."));
  }
  if (!wifiManager.begin(WIFI_AP_SSID, WIFI_AP_PASSWORD, WIFI_PREFERENCES_NAMESPACE)) {
    Serial.println(F("WiFiManager gagal memulai Wi-Fi/portal konfigurasi."));
  }

  Serial.println(F("ESP32-S3 Gateway mulai: RS485 Master, GNSS I2C, RTC DS3231, MQTT siap."));
}

void loop() {
  wifiManager.loop();
  const uint32_t now = millis();
  serviceGnss(now);
  serviceMqtt(now);
  handleAeratorCommand();
  handleFeederCommand(); // EKSEKUSI PENDING FEEDER

  if (!initialTelemetrySent) {
    if (mqttClient.connected()) {
      Serial.println(F("[Inisialisasi] Mengirim telemetry pertama kali saat start..."));
      pollSensorEsp32();
      initialTelemetrySent = true;
      lastPollAt = now;
    }
  } else if (static_cast<uint32_t>(now - lastPollAt) >= POLL_INTERVAL_MS) {
    lastPollAt = now;
    pollSensorEsp32();
  }

  mqttClient.loop();
}