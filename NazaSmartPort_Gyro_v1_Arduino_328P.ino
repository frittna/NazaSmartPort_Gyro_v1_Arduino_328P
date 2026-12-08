// ****************************************************************************************************************************
// NazaDecoder - S.Port Telemetry Bridge                                                                   @frittna Oct 10, 2026
// Naza-M V1/V2 to FrSky SmartPort - Arduino
// Integrates all GPS data and compass heading from DJI Naza-M V1/V2 -> to FrSky SmartPort telemetry data channel S.Port.
//                           Version with additional MPU6000/6050 gyro chip for attitude/orientation data
//                           + ACS758LCB-050B Current Sensor on A0 (RSSI Pin)
// ****************************************************************************************************************************

#include <Arduino.h>
#include <math.h>
#include <Wire.h>
#include <EEPROM.h>
#include <avr/eeprom.h>
#include <FrSkySportSensor.h>
#include <FrSkySportSensorGps.h>
#include <FrSkySportSensorVario.h>
#include <FrSkySportSensorRpm.h>
#include <FrSkySportTelemetry.h>
#include <FrSkySportSingleWireSerial.h>
#include <NazaDecoder.h>
#include <SPI.h>

// Montageanpassung: Index 0/1/2 = gX/gY/gZ; Vorzeichen nach Bedarf ändern.
#define SPORT_X_SOURCE 0
#define SPORT_X_SIGN 1
#define SPORT_Y_SOURCE 1
#define SPORT_Y_SIGN 1
#define SPORT_Z_SOURCE 2
#define SPORT_Z_SIGN 1
#define ACC_SPORT_SCALE 1000.0f
#define PITCH_GYRO_SIGN 1
#define ROLL_GYRO_SIGN 1
// Sensorwinkel bei waagerechtem Modell, vor SPORT_X/Y/Z_SOURCE und SIGN.
#define MPU_LEVEL_PITCH_DEG 0.0f
#define MPU_LEVEL_ROLL_DEG 0.0f

// --- Stromsensor Konfiguration (ACS758LCB-050B an RSSI / A1) ---
#define CURRENT_ADC_PIN A1  // ist der orig. RSSI (ADC1-Pin24) gewesen. Wird mit 1K in Serie zum ADC1 und mit 100n gegen GND geführt. Tip:
//                                 statt dem orig. RSSI Spannungsteiler 22K/1K gleich den R1K statt 22K geben und statt dem alten 1K einen 100nF einlöten.
#define CURRENT_SIGN 1.0f       // Auf -1.0f ändern, falls der Strom negativ angezeigt wird
#define ADC_REF_VOLTAGE 5.0f    // Referenzspannung (Vcc) in Volt
#define ACS_SENSITIVITY 0.040f  // ACS758LCB-050B = 40 mV/A = 0.040 V/A
#define CURRENT_DEADBAND 0.05f  // Rauschunterdrückung unterhalb von 0.05 A -> 0.0 A

#undef LED_BUILTIN
#define LED_BUILTIN 9
#define MPU_ADDR 0x68
#define USE_TESTDATA 0
#define SERIAL_MONITOR 0

// SmartPort-IDs für Gyro (horz.lua)
static const uint8_t ACC_SENSOR_ID = 0x1B;
static const uint16_t ACC_X_DATA_ID = 0x0700;
static const uint16_t ACC_Y_DATA_ID = 0x0710;
static const uint16_t ACC_Z_DATA_ID = 0x0720;
static const uint8_t CAL_SENSOR_ID = FrSkySportSensor::ID27;  // 0xBA, reserved for commands
static const uint16_t CAL_DATA_ID = 0x50FE;
static const uint16_t DIAG_DATA_ID = 0x50FD;
static const uint16_t DIAG_AXIS_ID = 0x50F8;
static const uint16_t DIAG_STATUS_ID = 0x50FB;
static const uint16_t ACC_SAVE_ID = 0x50FC;
static const uint16_t ACC_SAVE_ACK_ID = 0x50F7;

static void requestLevelCalibration(uint32_t token);
static void requestAccDiagnostic(uint16_t token, uint8_t position);
static void requestAccSave(uint16_t token);
static uint8_t diagState = 0, diagStage = 0, diagStatus = 0, diagSamples = 0;
static uint8_t diagPosition = 0, diagMask = 0;
static uint16_t diagToken = 0;
static bool diagValid = false;
static uint32_t diagStarted = 0, diagFinished = 0;
static int32_t diagSum[3];
static int16_t diagMin[3], diagMax[3], diagValues[3];
static int16_t diagPositions[6][3];
static bool accAckPending = false;
static uint16_t accAckToken = 0;
static uint8_t accAckStatus = 0;

// SmartPort-IDs für Stromsensor (eigene physische ID 0x0A vermeidet Bus-Konflikte)
static const uint8_t CURR_SENSOR_ID = FrSkySportSensor::ID11;  // 0x6A
static const uint16_t CURR_DATA_ID = 0x0200;                   // Standard FrSky Curr ID (Einheit: 0.1 A)

class FrSkySportSensorAccCustom : public FrSkySportSensor {
public:
  FrSkySportSensorAccCustom()
    : FrSkySportSensor((FrSkySportSensor::SensorId)ACC_SENSOR_ID),
      accXData(0), accYData(0), accZData(0), sendStage(0), ackPending(false), ackValue(0) {}

  void acknowledge(uint32_t token, uint8_t status) {
    ackValue = (token << 8) | status;
    ackPending = true;
  }

  void setData(float accX, float accY, float accZ) {
    accXData = (int32_t)(accX * ACC_SPORT_SCALE);
    accYData = (int32_t)(accY * ACC_SPORT_SCALE);
    accZData = (int32_t)(accZ * ACC_SPORT_SCALE);
  }

  virtual uint16_t send(FrSkySportSingleWireSerial& serial, uint8_t id, uint32_t now) {
    (void)now;
    if (id != sensorId) return 0;
    if (ackPending) {
      serial.sendData(CAL_DATA_ID, ackValue);
      ackPending = false;
      return CAL_DATA_ID;
    }
    if (accAckPending) {
      serial.sendData(ACC_SAVE_ACK_ID, ((uint32_t)accAckToken << 12) | accAckStatus);
      accAckPending = false;
      return ACC_SAVE_ACK_ID;
    }
    if (diagStage) {
      const uint16_t dataId = (diagStage == 4) ? DIAG_STATUS_ID : DIAG_AXIS_ID + diagStage - 1;
      const uint16_t data = (diagStage == 4) ? diagStatus :
          ((uint16_t)diagValues[diagStage - 1] >> 4);
      serial.sendData(dataId, ((uint32_t)diagToken << 12) | data);
      if (diagStage == 4) diagStage = 0;
      else diagStage++;
      return dataId;
    }
    switch (sendStage) {
      case 0:
        serial.sendData(ACC_X_DATA_ID, accXData);
        sendStage = 1;
        return ACC_X_DATA_ID;
      case 1:
        serial.sendData(ACC_Y_DATA_ID, accYData);
        sendStage = 2;
        return ACC_Y_DATA_ID;
      default:
        serial.sendData(ACC_Z_DATA_ID, accZData);
        sendStage = 0;
        return ACC_Z_DATA_ID;
    }
  }

private:
  int32_t accXData, accYData, accZData;
  uint8_t sendStage;
  bool ackPending;
  uint32_t ackValue;
};

class FrSkySportSensorCurrCustom : public FrSkySportSensor {
public:
  FrSkySportSensorCurrCustom()
    : FrSkySportSensor((FrSkySportSensor::SensorId)CURR_SENSOR_ID),
      currData(0) {}

  void setData(float currentAmps) {
    // FrSky SmartPort erwartet Strom in Zehntel-Ampere (z. B. 12.5 A -> 125)
    currData = (int32_t)roundf(currentAmps * 10.0f);
  }

  virtual uint16_t send(FrSkySportSingleWireSerial& serial, uint8_t id, uint32_t now) {
    (void)now;
    if (id != sensorId) return 0;
    serial.sendData(CURR_DATA_ID, currData);
    return CURR_DATA_ID;
  }

private:
  int32_t currData;
};

FrSkySportSensorGps gpsSensor;
FrSkySportSensorVario varioSensor;
FrSkySportSensorRpm rpmSensor;
FrSkySportSensorAccCustom gyroSensor;
FrSkySportSensorCurrCustom currSensor;
FrSkySportSingleWireSerial sportSerial;
NazaDecoder naza;

static uint8_t sportState = 0, sportLength = 0;
static uint8_t sportFrame[8];
static bool sportEscape = false;
static uint32_t sportFrameStart = 0;

static void serviceSport() {
  while (sportSerial.port->available()) {
    const uint8_t byte = (uint8_t)sportSerial.port->read();
    if (byte == 0x7E) {
      sportState = 1;
      sportEscape = false;
      continue;
    }
    if (sportState == 1) {
      sportState = 0;
      if (byte == CAL_SENSOR_ID) {
        sportState = 2;
        sportLength = 0;
        sportFrameStart = millis();
      } else {
        const uint32_t now = millis();
        gpsSensor.send(sportSerial, byte, now);
        varioSensor.send(sportSerial, byte, now);
        rpmSensor.send(sportSerial, byte, now);
        gyroSensor.send(sportSerial, byte, now);
        currSensor.send(sportSerial, byte, now);
      }
    } else if (sportState == 2) {
      if (byte == 0x7D && !sportEscape) {
        sportEscape = true;
        continue;
      }
      const uint8_t decoded = sportEscape ? byte ^ 0x20 : byte;
      sportEscape = false;
      if (sportLength == 0 && decoded != 0x31) {
        sportState = 0;
        continue;
      }
      sportFrame[sportLength++] = decoded;
      if (sportLength == sizeof(sportFrame)) {
        uint16_t crc = 0;
        for (uint8_t i = 0; i < 7; i++) {
          crc += sportFrame[i];
          crc += crc >> 8;
          crc &= 0xff;
        }
        const uint16_t dataId = (uint16_t)sportFrame[1] | ((uint16_t)sportFrame[2] << 8);
        if (sportFrame[7] == (uint8_t)(0xff - crc)) {
          const uint32_t token = (uint32_t)sportFrame[3] | ((uint32_t)sportFrame[4] << 8)
                               | ((uint32_t)sportFrame[5] << 16) | ((uint32_t)sportFrame[6] << 24);
          if (dataId == CAL_DATA_ID && token && token <= 0x00ffffffUL)
            requestLevelCalibration(token);
          else if (dataId == DIAG_DATA_ID && (token & 0x0fff) && token <= 0x5fff)
            requestAccDiagnostic((uint16_t)(token & 0x0fff), (uint8_t)(token >> 12));
          else if (dataId == ACC_SAVE_ID && token && token <= 4095)
            requestAccSave((uint16_t)token);
        }
        sportState = 0;
      }
    }
  }
  if (sportState == 2 && millis() - sportFrameStart > 50UL) sportState = 0;
}

static const uint32_t GYRO_WARMUP_TIME = 25000UL;
static const uint32_t MPU_UPDATE_INTERVAL = 40UL;
static const uint32_t CURR_UPDATE_INTERVAL = 50UL;  // Strom alle 50 ms (20 Hz) messen
static uint32_t systemStartTime = 0;
static uint32_t warmupCompleteLedStart = 0;
static uint32_t ledPulseStart = 0;
static uint32_t lastUpdate = 0;
static uint32_t lastCurrUpdate = 0;
static uint32_t lastFilterTime = 0;

static float gyroBiasX = 0.0f;
static float gyroBiasY = 0.0f;
static float gyroBiasZ = 0.0f;
static float gyroBiasSumX = 0.0f;
static float gyroBiasSumY = 0.0f;
static float gyroBiasSumZ = 0.0f;
static uint16_t gyroBiasSamples = 0;
static const uint16_t GYRO_BIAS_SAMPLE_COUNT = 25;

// Nullpunkt-Kalibrierung für ACS758LCB-050B (~512 ADC-Counts bei 2.5V)
static float currZeroAdc = 512.0f;
static float currFilteredAmps = 0.0f;

static const uint32_t LED_PULSE_DURATION = 50UL;
static const uint32_t WARMUP_LED_DURATION = 1500UL;
static bool gyroBiasReady = false;
static bool angleInitialized = false;
static float anglePitch = 0.0f;
static float angleRoll = 0.0f;
static float levelPitchSin, levelPitchCos, levelRollSin, levelRollCos;
static uint8_t levelSlot = 0xff, levelSequence = 0;
static uint8_t calibrationState = 0, calibrationSamples = 0;
static uint32_t calibrationToken = 0, lastCalibrationToken = 0;
static uint32_t calibrationStarted = 0, lastCalibrationFinished = 0;
static uint8_t lastCalibrationStatus = 0;
static int32_t calibrationSumX = 0, calibrationSumY = 0, calibrationSumZ = 0;
static int16_t calibrationMin[3], calibrationMax[3];
static uint8_t levelRecord[9], levelWriteStage = 0, levelWriteSlot = 0;
static const uint8_t LEVEL_MARKER = 0xa7;
static const uint8_t ACC_MARKER = 0xb9;
static bool accCalValid = false;
static uint8_t accSlot = 0xff, accWriteState = 0, accWriteStage = 0, accWriteSlot = 0;
static uint16_t accSequence = 0, accSaveToken = 0, lastAccSaveToken = 0;
static uint8_t lastAccSaveStatus = 0, accRecord[16];
static uint32_t lastAccSaveFinished = 0;
static int16_t accBias[3] = {0, 0, 0};
static uint16_t accScale[3] = {16384, 16384, 16384};

static void setLevelAngles(float pitch, float roll) {
  levelPitchSin = sinf(pitch * 0.01745329252f);
  levelPitchCos = cosf(pitch * 0.01745329252f);
  levelRollSin = sinf(roll * 0.01745329252f);
  levelRollCos = cosf(roll * 0.01745329252f);
}

static uint8_t recordChecksum(const uint8_t *record, uint8_t length) {
  uint8_t crc = 0;
  for (uint8_t i = 1; i < length - 1; i++) {
    crc ^= record[i];
    for (uint8_t bit = 0; bit < 8; bit++)
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
  }
  return crc;
}

static uint16_t recordWord(const uint8_t *record, uint8_t offset) {
  return (uint16_t)record[offset] | ((uint16_t)record[offset + 1] << 8);
}

static void putRecordWord(uint8_t *record, uint8_t offset, uint16_t value) {
  record[offset] = (uint8_t)value;
  record[offset + 1] = (uint8_t)(value >> 8);
}

static bool readAccRecord(uint8_t slot, uint8_t *record) {
  for (uint8_t i = 0; i < 16; i++) record[i] = EEPROM.read(14 + slot * 16 + i);
  if (record[0] != ACC_MARKER || record[15] != recordChecksum(record, 16)) return false;
  for (uint8_t i = 0; i < 3; i++) {
    const int16_t bias = (int16_t)recordWord(record, 3 + i * 2);
    const uint16_t scale = recordWord(record, 9 + i * 2);
    if (bias < -8192 || bias > 8192 || scale < 13107 || scale > 21846) return false;
  }
  return true;
}

static void loadAccCalibration() {
  uint8_t a[16], b[16];
  const bool validA = readAccRecord(0, a);
  const bool validB = readAccRecord(1, b);
  accCalValid = validA || validB;
  accSlot = 0xff;
  accSequence = 0;
  for (uint8_t i = 0; i < 3; i++) {
    accBias[i] = 0;
    accScale[i] = 16384;
  }
  if (!accCalValid) return;
  accSlot = (validB && (!validA ||
      (int16_t)(recordWord(b, 1) - recordWord(a, 1)) > 0)) ? 1 : 0;
  const uint8_t *record = accSlot ? b : a;
  accSequence = recordWord(record, 1);
  for (uint8_t i = 0; i < 3; i++) {
    accBias[i] = (int16_t)recordWord(record, 3 + i * 2);
    accScale[i] = recordWord(record, 9 + i * 2);
  }
}

static bool readLevelRecord(uint8_t slot, uint8_t *record) {
  const uint8_t length = accCalValid ? 9 : 7;
  const int address = accCalValid ? 46 + slot * 9 : slot * 7;
  for (uint8_t i = 0; i < length; i++) record[i] = EEPROM.read(address + i);
  if (record[0] != LEVEL_MARKER || record[length - 1] != recordChecksum(record, length))
    return false;
  if (accCalValid && recordWord(record, 6) != accSequence) return false;
  const int16_t pitch = (int16_t)recordWord(record, 2);
  const int16_t roll = (int16_t)recordWord(record, 4);
  return pitch >= -9000 && pitch <= 9000 && roll >= -18000 && roll <= 18000;
}

static void loadLevelCalibration() {
  uint8_t a[9], b[9];
  const bool validA = readLevelRecord(0, a);
  const bool validB = readLevelRecord(1, b);
  levelSlot = 0xff;
  levelSequence = 0;
  if (!validA && !validB) {
    setLevelAngles(MPU_LEVEL_PITCH_DEG, MPU_LEVEL_ROLL_DEG);
    return;
  }
  levelSlot = (validB && (!validA || (int8_t)(b[1] - a[1]) > 0)) ? 1 : 0;
  const uint8_t *record = levelSlot ? b : a;
  levelSequence = record[1];
  const int16_t pitch = (int16_t)recordWord(record, 2);
  const int16_t roll = (int16_t)recordWord(record, 4);
  setLevelAngles((float)pitch / 100.0f, (float)roll / 100.0f);
}

static void finishLevelCalibration(uint8_t status) {
  calibrationState = 0;
  lastCalibrationToken = calibrationToken;
  lastCalibrationStatus = status;
  lastCalibrationFinished = millis();
  gyroSensor.acknowledge(calibrationToken, status);
}

static void requestLevelCalibration(uint32_t token) {
  if (calibrationState != 0) {
    if (token != calibrationToken) gyroSensor.acknowledge(token, 2);
    return;
  }
  if (token == lastCalibrationToken && millis() - lastCalibrationFinished <= 15000UL) {
    gyroSensor.acknowledge(token, lastCalibrationStatus);
    return;
  }
  calibrationToken = token;
  if (!gyroBiasReady || !angleInitialized || diagState || accWriteState) {
    finishLevelCalibration(2);
    return;
  }
  calibrationSamples = 0;
  calibrationSumX = calibrationSumY = calibrationSumZ = 0;
  calibrationStarted = millis();
  calibrationState = 1;
}

static void finishAccDiagnostic(uint8_t status) {
  diagState = 0;
  diagStatus = status;
  diagValid = true;
  diagFinished = millis();
  diagStage = status ? 4 : 1;
}

static void requestAccDiagnostic(uint16_t token, uint8_t position) {
  if (diagState) return;
  if (diagValid && token == diagToken && millis() - diagFinished <= 15000UL) {
    if (!diagStage) diagStage = diagStatus ? 4 : 1;
    return;
  }
  diagToken = token;
  diagPosition = position;
  if (!position) diagMask = 0;
  diagStage = 0;
  if (!gyroBiasReady || !angleInitialized || calibrationState || accWriteState) {
    finishAccDiagnostic(2);
    return;
  }
  diagSamples = 0;
  for (uint8_t i = 0; i < 3; i++) diagSum[i] = 0;
  diagStarted = millis();
  diagState = 1;
}

static void sampleAccDiagnostic(int16_t x, int16_t y, int16_t z,
                                int16_t gx, int16_t gy, int16_t gz) {
  if (!diagState) return;
  if (fabsf((float)gx - gyroBiasX) > 524.0f ||
      fabsf((float)gy - gyroBiasY) > 524.0f ||
      fabsf((float)gz - gyroBiasZ) > 524.0f) {
    finishAccDiagnostic(1);
    return;
  }
  const int16_t values[3] = {x, y, z};
  for (uint8_t i = 0; i < 3; i++) {
    if (!diagSamples) diagMin[i] = diagMax[i] = values[i];
    if (values[i] < diagMin[i]) diagMin[i] = values[i];
    if (values[i] > diagMax[i]) diagMax[i] = values[i];
    if ((int32_t)diagMax[i] - diagMin[i] > 655) {
      finishAccDiagnostic(1);
      return;
    }
    diagSum[i] += values[i];
  }
  if (++diagSamples < 25) return;
  for (uint8_t i = 0; i < 3; i++) {
    diagValues[i] = (int16_t)(diagSum[i] / 25);
    diagPositions[diagPosition][i] = diagValues[i];
  }
  diagMask |= (uint8_t)(1U << diagPosition);
  finishAccDiagnostic(0);
}

static void finishAccSave(uint8_t status) {
  accWriteState = 0;
  lastAccSaveToken = accSaveToken;
  lastAccSaveStatus = status;
  lastAccSaveFinished = millis();
  accAckToken = accSaveToken;
  accAckStatus = status;
  accAckPending = true;
}

static void requestAccSave(uint16_t token) {
  if (accWriteState) return;
  if (token == lastAccSaveToken && millis() - lastAccSaveFinished <= 15000UL) {
    accAckToken = token;
    accAckStatus = lastAccSaveStatus;
    accAckPending = true;
    return;
  }
  accSaveToken = token;
  if (calibrationState || diagState || !gyroBiasReady || !angleInitialized) {
    finishAccSave(2);
    return;
  }
  if (diagMask != 0x3f) {
    finishAccSave(3);
    return;
  }
  if (accCalValid && accSequence == 0xffff) {
    finishAccSave(4);
    return;
  }
  uint8_t used = 0;
  accRecord[0] = ACC_MARKER;
  putRecordWord(accRecord, 1, (uint16_t)(accSequence + 1));
  for (uint8_t axis = 0; axis < 3; axis++) {
    uint8_t low = 0, high = 0;
    for (uint8_t i = 1; i < 6; i++) {
      if (diagPositions[i][axis] < diagPositions[low][axis]) low = i;
      if (diagPositions[i][axis] > diagPositions[high][axis]) high = i;
    }
    const int32_t minimum = diagPositions[low][axis];
    const int32_t maximum = diagPositions[high][axis];
    const uint32_t span = (uint32_t)(maximum - minimum);
    const int32_t bias = (maximum + minimum) / 2;
    const uint8_t bits = (uint8_t)((1U << low) | (1U << high));
    if (low == high || (used & bits) || minimum > -8192 || maximum < 8192 ||
        span < 24576UL || span > 40960UL || bias < -8192 || bias > 8192) {
      finishAccSave(3);
      return;
    }
    used |= bits;
    putRecordWord(accRecord, 3 + axis * 2, (uint16_t)(int16_t)bias);
    putRecordWord(accRecord, 9 + axis * 2,
                  (uint16_t)((536870912UL + span / 2) / span));
  }
  for (uint8_t i = 0; i < 6; i++) {
    float sum = 0;
    for (uint8_t axis = 0; axis < 3; axis++) {
      const float value = ((float)diagPositions[i][axis] -
          (int16_t)recordWord(accRecord, 3 + axis * 2)) *
          recordWord(accRecord, 9 + axis * 2) / 268435456.0f;
      sum += value * value;
    }
    if (sum < 0.85f * 0.85f || sum > 1.15f * 1.15f) {
      finishAccSave(3);
      return;
    }
  }
  accRecord[15] = recordChecksum(accRecord, 16);
  accWriteSlot = (accSlot == 0) ? 1 : 0;
  accWriteStage = 0;
  accWriteState = 1;
}

static void serviceAccWrite() {
  if (!accWriteState || !eeprom_is_ready()) return;
  const int address = 14 + accWriteSlot * 16;
  if (accWriteStage == 0) EEPROM.update(address, 0);
  else if (accWriteStage <= 15) EEPROM.update(address + accWriteStage, accRecord[accWriteStage]);
  else if (accWriteStage == 16) EEPROM.update(address, ACC_MARKER);
  else {
    uint8_t check[16];
    if (!readAccRecord(accWriteSlot, check)) {
      finishAccSave(4);
      return;
    }
    for (uint8_t i = 0; i < 16; i++) {
      if (check[i] != accRecord[i]) {
        finishAccSave(4);
        return;
      }
    }
    loadAccCalibration();
    loadLevelCalibration();
    angleInitialized = false;
    diagMask = 0;
    finishAccSave(1);
    return;
  }
  accWriteStage++;
}

static int16_t correctedAcc(int16_t raw, uint8_t axis) {
  const int32_t corrected = ((int32_t)raw - accBias[axis]) * accScale[axis] / 16384L;
  if (corrected > 32767) return 32767;
  if (corrected < -32768) return -32768;
  return (int16_t)corrected;
}

static void sampleLevelCalibration(int16_t x, int16_t y, int16_t z,
                                   int16_t gx, int16_t gy, int16_t gz) {
  if (calibrationState != 1) return;
  const float magnitude = sqrtf((float)x * x + (float)y * y + (float)z * z) / 16384.0f;
  if (magnitude < 0.85f || magnitude > 1.15f) {
    finishLevelCalibration((uint8_t)(10 + roundf(magnitude * 50.0f)));
    return;
  }
  if (fabsf((float)gx - gyroBiasX) > 524.0f ||
      fabsf((float)gy - gyroBiasY) > 524.0f ||
      fabsf((float)gz - gyroBiasZ) > 524.0f) {
    finishLevelCalibration(5);
    return;
  }
  const int16_t v[3] = {x, y, z};
  for (uint8_t i = 0; i < 3; i++) {
    if (calibrationSamples == 0) calibrationMin[i] = calibrationMax[i] = v[i];
    if (v[i] < calibrationMin[i]) calibrationMin[i] = v[i];
    if (v[i] > calibrationMax[i]) calibrationMax[i] = v[i];
    if ((int32_t)calibrationMax[i] - calibrationMin[i] > 655) {
      finishLevelCalibration(6);
      return;
    }
  }
  calibrationSumX += x;
  calibrationSumY += y;
  calibrationSumZ += z;
  if (++calibrationSamples < 25) return;

  const float ax = (float)calibrationSumX;
  const float ay = (float)calibrationSumY;
  const float az = (float)calibrationSumZ;
  const int16_t pitch = (int16_t)roundf(atan2f(-ax, sqrtf(ay * ay + az * az)) * 5729.57795f);
  const int16_t roll = (int16_t)roundf(atan2f(ay, az) * 5729.57795f);
  levelWriteSlot = (levelSlot == 0) ? 1 : 0;
  levelRecord[0] = LEVEL_MARKER;
  levelRecord[1] = levelSequence + 1;
  levelRecord[2] = (uint8_t)pitch;
  levelRecord[3] = (uint8_t)((uint16_t)pitch >> 8);
  levelRecord[4] = (uint8_t)roll;
  levelRecord[5] = (uint8_t)((uint16_t)roll >> 8);
  const uint8_t length = accCalValid ? 9 : 7;
  if (accCalValid) putRecordWord(levelRecord, 6, accSequence);
  levelRecord[length - 1] = recordChecksum(levelRecord, length);
  levelWriteStage = 0;
  calibrationState = 2;
}

static void serviceLevelWrite() {
  if (calibrationState != 2 || !eeprom_is_ready()) return;
  const uint8_t length = accCalValid ? 9 : 7;
  const int address = accCalValid ? 46 + levelWriteSlot * 9 : levelWriteSlot * 7;
  if (levelWriteStage == 0) EEPROM.update(address, 0);
  else if (levelWriteStage < length) EEPROM.update(address + levelWriteStage, levelRecord[levelWriteStage]);
  else if (levelWriteStage == length) EEPROM.update(address, LEVEL_MARKER);
  else {
    uint8_t check[9];
    if (!readLevelRecord(levelWriteSlot, check)) {
      finishLevelCalibration(4);
      return;
    }
    for (uint8_t i = 0; i < length; i++) {
      if (check[i] != levelRecord[i]) {
        finishLevelCalibration(4);
        return;
      }
    }
    loadLevelCalibration();
    finishLevelCalibration(1);
    return;
  }
  levelWriteStage++;
}

#if USE_TESTDATA == 1
float dummyLatitude = 48.8584f;
float dummyLongitude = 2.2945f;
float dummyAltitude = 100.5f;
float dummySpeed = 5.5f;
float dummyCourse = 45.0f;
float dummyVertSpeed = 1.2f;
uint8_t dummySatellites = 9;
uint8_t dummyFixType = 3;
uint8_t dummyYear = 26;
uint8_t dummyMonth = 9;
uint8_t dummyDay = 26;
uint8_t dummyHour = 14;
uint8_t dummyMinute = 35;
uint8_t dummySecond = 0;
#endif

static void writeMpuRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission(true);
}

static int16_t readMpuWord() {
  const uint16_t highByte = (uint8_t)Wire.read();
  const uint16_t lowByte = (uint8_t)Wire.read();
  return (int16_t)((highByte << 8) | lowByte);
}

static float wrapAngle(float angle) {
  while (angle > 180.0f) angle -= 360.0f;
  while (angle < -180.0f) angle += 360.0f;
  return angle;
}

static void calibrateCurrentSensorZero() {
  // Erste Messung verwerfen (ADC-Multiplexer einschwingen)
  (void)analogRead(CURRENT_ADC_PIN);
  delay(5);

  uint32_t sum = 0;
  const uint8_t samples = 32;
  for (uint8_t i = 0; i < samples; i++) {
    sum += (uint16_t)analogRead(CURRENT_ADC_PIN);
    delay(2);
  }
  currZeroAdc = (float)sum / (float)samples;
}

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, HIGH);
  delay(130);
  digitalWrite(LED_BUILTIN, LOW);
  delay(130);
  digitalWrite(LED_BUILTIN, HIGH);
  delay(130);
  digitalWrite(LED_BUILTIN, LOW);
  delay(500);

  Serial.begin(115200);
  Wire.begin();
  Wire.setClock(400000);

  // MAX7456 in den Tiefschlaf versetzen
  pinMode(6, OUTPUT);
  digitalWrite(6, LOW);
  SPI.begin();
  SPI.transfer(0x00);
  SPI.transfer(0x08);
  digitalWrite(6, HIGH);

  writeMpuRegister(0x6B, 0x00);  // MPU aufwecken
  writeMpuRegister(0x1C, 0x00);  // Beschleunigung: +/-2 g
  writeMpuRegister(0x1B, 0x00);  // Gyro: +/-250 Grad/s

  loadAccCalibration();
  loadLevelCalibration();

  // Ruhestrom-Nullpunkt des ACS758 beim Start einmessen - zäht dann mehr oder weniger nur die Motorenlast
  //calibrateCurrentSensorZero();
  // Fester Trade-off: Nutzt du den festen Nullpunkt um die Mitte - zählt dann den Gesamtverbrauch vom Start weg
  currZeroAdc = 511.5f;

  sportSerial.begin(FrSkySportSingleWireSerial::SOFT_SERIAL_PIN_7);

  systemStartTime = millis();
  lastFilterTime = systemStartTime;
  lastUpdate = systemStartTime;
  lastCurrUpdate = systemStartTime;
  Serial.flush();
}

void loop() {
  serviceSport();
  serviceAccWrite();
  serviceLevelWrite();
  if (calibrationState == 1 && millis() - calibrationStarted > 5000UL)
    finishLevelCalibration(4);
  if (diagState && millis() - diagStarted > 5000UL)
    finishAccDiagnostic(3);
#if USE_TESTDATA == 0
  while (Serial.available() > 0) {
    uint8_t msgType = naza.decode(Serial.read());
    if (msgType == NazaDecoder::NAZA_MESSAGE_GPS_TYPE) {
      rpmSensor.setData(0, (float)naza.getSatellites(), (float)naza.getFixType());
      const float latitude = naza.getLatitude();
      const float longitude = naza.getLongitude();
      const float altitude = naza.getAltitude();
      if (naza.getFixType() >= 2 && isfinite(latitude) && isfinite(longitude) && isfinite(altitude) && fabs(latitude) <= 90.0f && fabs(longitude) <= 180.0f && altitude <= 3000.0f) {
        gpsSensor.setData(latitude, longitude, altitude, naza.getSpeed(), naza.getHeading(),
                          naza.getYear(), naza.getMonth(), naza.getDay(), naza.getHour(),
                          naza.getMinute(), naza.getSecond());
        varioSensor.setData(altitude, naza.getVerticalSpeedIndicator());
      }
      digitalWrite(LED_BUILTIN, HIGH);
      ledPulseStart = millis();
    }
  }
#endif

  const uint32_t now = millis();
  if (ledPulseStart > 0 && now - ledPulseStart >= LED_PULSE_DURATION) {
    if (warmupCompleteLedStart == 0 || now - warmupCompleteLedStart >= WARMUP_LED_DURATION) {
      digitalWrite(LED_BUILTIN, LOW);
      ledPulseStart = 0;
    }
  }
  if (warmupCompleteLedStart > 0 && now - warmupCompleteLedStart >= WARMUP_LED_DURATION) {
    digitalWrite(LED_BUILTIN, LOW);
    warmupCompleteLedStart = 0;
  }

  // --- Stromsensor auslesen (alle 50 ms) ---
  if (now - lastCurrUpdate >= CURR_UPDATE_INTERVAL) {
    lastCurrUpdate = now;
    // 4-fach Oversampling gegen ADC-Rauschen
    uint16_t rawSum = 0;
    for (uint8_t i = 0; i < 4; i++) {
      rawSum += (uint16_t)analogRead(CURRENT_ADC_PIN);
    }
    const float rawAvg = (float)rawSum * 0.25f;
    const float deltaVolts = (rawAvg - currZeroAdc) * (ADC_REF_VOLTAGE / 1023.0f);
    float instantAmps = (deltaVolts / ACS_SENSITIVITY) * CURRENT_SIGN;

    if (fabsf(instantAmps) < CURRENT_DEADBAND) {
      instantAmps = 0.0f;
    }

    // Sanfter Tiefpass (EMA) für ruhige Anzeige auf der Q X7
    currFilteredAmps = 0.7f * currFilteredAmps + 0.3f * instantAmps;
    currSensor.setData(currFilteredAmps);
  }

  if (now - lastUpdate >= MPU_UPDATE_INTERVAL && (uint32_t)(now - systemStartTime) >= GYRO_WARMUP_TIME) {
    lastUpdate = now;
    Wire.beginTransmission(MPU_ADDR);
    Wire.write(0x3B);
    Wire.endTransmission(false);
    Wire.requestFrom(MPU_ADDR, (uint8_t)14, (uint8_t) true);
    if (Wire.available() >= 14) {
      const int16_t sensorX = readMpuWord();
      const int16_t sensorY = readMpuWord();
      const int16_t sensorZ = readMpuWord();
      const int16_t tempRaw = readMpuWord();
      const int16_t gyroRawX = readMpuWord();
      const int16_t gyroRawY = readMpuWord();
      const int16_t gyroRawZ = readMpuWord();
      (void)tempRaw;
      sampleAccDiagnostic(sensorX, sensorY, sensorZ, gyroRawX, gyroRawY, gyroRawZ);
      const int16_t accRawX = correctedAcc(sensorX, 0);
      const int16_t accRawY = correctedAcc(sensorY, 1);
      const int16_t accRawZ = correctedAcc(sensorZ, 2);
      sampleLevelCalibration(accRawX, accRawY, accRawZ, gyroRawX, gyroRawY, gyroRawZ);
      const float accX = (float)accRawX / 16384.0f;
      const float accY = (float)accRawY / 16384.0f;
      const float accZ = (float)accRawZ / 16384.0f;
      const float accPitch = atan2f(-accX, sqrtf(accY * accY + accZ * accZ)) * 57.2957795f;
      const float accRoll = atan2f(accY, accZ) * 57.2957795f;
      const uint32_t filterNow = millis();
      const float dt = (float)(filterNow - lastFilterTime) / 1000.0f;
      lastFilterTime = filterNow;
      if (!gyroBiasReady) {
        gyroBiasSumX += (float)gyroRawX;
        gyroBiasSumY += (float)gyroRawY;
        gyroBiasSumZ += (float)gyroRawZ;
        gyroBiasSamples++;
        if (gyroBiasSamples >= GYRO_BIAS_SAMPLE_COUNT) {
          gyroBiasX = gyroBiasSumX / gyroBiasSamples;
          gyroBiasY = gyroBiasSumY / gyroBiasSamples;
          gyroBiasZ = gyroBiasSumZ / gyroBiasSamples;
          gyroBiasReady = true;
          warmupCompleteLedStart = filterNow;
          digitalWrite(LED_BUILTIN, HIGH);
        }
      }
      if (!angleInitialized || dt <= 0.0f || dt > 0.25f) {
        anglePitch = accPitch;
        angleRoll = accRoll;
        angleInitialized = true;
      } else if (!gyroBiasReady) {
        anglePitch = accPitch;
        angleRoll = accRoll;
      } else {
        const float gyroPitchRate = (((float)gyroRawY - gyroBiasY) / 131.0f) * PITCH_GYRO_SIGN;
        const float gyroRollRate = (((float)gyroRawX - gyroBiasX) / 131.0f) * ROLL_GYRO_SIGN;
        const float alpha = 0.98f;
        anglePitch = alpha * (anglePitch + gyroPitchRate * dt) + (1.0f - alpha) * accPitch;
        const float rollAccNearest = angleRoll + wrapAngle(accRoll - angleRoll);
        angleRoll = wrapAngle(alpha * (angleRoll + gyroRollRate * dt) + (1.0f - alpha) * rollAccNearest);
      }
      const float pitchRad = anglePitch * 0.01745329252f;
      const float rollRad = angleRoll * 0.01745329252f;
      const float rawX = -sinf(pitchRad);
      const float rawY = sinf(rollRad) * cosf(pitchRad);
      const float rawZ = -cosf(rollRad) * cosf(pitchRad);
      const float levelY = levelRollCos * rawY + levelRollSin * rawZ;
      const float levelZ = -levelRollSin * rawY + levelRollCos * rawZ;
      const float gravity[3] = {
        levelPitchCos * rawX - levelPitchSin * levelZ,
        levelY,
        levelPitchSin * rawX + levelPitchCos * levelZ
      };
      const float outX = gravity[SPORT_X_SOURCE] * SPORT_X_SIGN;
      const float outY = gravity[SPORT_Y_SOURCE] * SPORT_Y_SIGN;
      const float outZ = gravity[SPORT_Z_SOURCE] * SPORT_Z_SIGN;
      gyroSensor.setData(outX, outY, outZ);
    }
  }
#if USE_TESTDATA == 1
  static uint32_t loopCount = 0;
  static uint32_t lastTestUpdate = 0;
  if (now - lastTestUpdate >= 40UL) {
    lastTestUpdate = now;
    loopCount++;
    const float speedVariation = dummySpeed + sinf(loopCount / 10.0f) * 0.5f;
    const float altVariation = dummyAltitude + sinf(loopCount / 20.0f) * 5.0f;
    const float vertSpeedVariation = dummyVertSpeed + cosf(loopCount / 15.0f) * 0.3f;
    gpsSensor.setData(dummyLatitude, dummyLongitude, altVariation, speedVariation, dummyCourse,
                      dummyYear, dummyMonth, dummyDay, dummyHour, dummyMinute, dummySecond);
    varioSensor.setData(altVariation, vertSpeedVariation);
    rpmSensor.setData(0, (float)dummySatellites, (float)dummyFixType);
    if (ledPulseStart == 0) {
      digitalWrite(LED_BUILTIN, HIGH);
      ledPulseStart = now;
    }
  }
#endif
#if SERIAL_MONITOR == 1
  static uint32_t lastDebug = 0;
  if (now - lastDebug >= 500UL) {
    lastDebug = now;
    Serial.print(F("Pitch="));
    Serial.print(anglePitch, 1);
    Serial.print(F(" Roll="));
    Serial.print(angleRoll, 1);
    Serial.print(F(" Curr="));
    Serial.println(currFilteredAmps, 2);
  }
#endif
  serviceSport();
}