/*
 * ESP32-S3 SuperMini: INA3221 (resistance) + GY-906 (IR temp) + MOSFET heater PWM (GPIO8).
 *
 * One PID drives the heater. Its process variable is chosen from 3 inputs:
 *   0 = IR temperature (degC), 1 = resistance (ohm), 2 = electrical power V*I (mW, from the INA3221)
 * Each input keeps its own setpoint and gains. out% = kp*e + ki*integral(e) + kd*(-dPV/dt),
 * e = setpoint - PV (heater heats when PV is below setpoint). Nothing is saved to flash:
 * the PC GUI pushes the settings after connecting. After a reset the heater is off / manual.
 *
 * Serial out (115200), every DATA_MS (50 ms); sensors are read and the PID runs every LOOP_MS (10 ms):
 *   DATA <ms> <V> <mA> <mW> <ohm> <ambient C> <IR C> <pwm %> <auto 0/1> <src 0-2>
 *   CFG <src> <kp> <ki> <kd> <sp>        (reply to "get")
 *   JW <mJ delivered> <ms>               (the jw energy target was reached, power PID now holds)
 *   OK ... / ERR ...
 * Serial in (newline terminated):
 *   pwm <0-100>             manual PWM %, leaves auto mode
 *   auto <0|1>              PID on/off
 *   src <0-2>               choose PID input
 *   sp <src> <value>        setpoint of that input
 *   pid <src> <kp> <ki> <kd>
 *   jw <mJ> <mW> [s]        100 % PWM until <mJ> are delivered (integrated V*I), then power PID at <mW> for [s]
 *                           (default 30 s), then heater off; replies JW <mJ> <ms> and JWDONE <ms>
 *   hb                      heartbeat; the GUI sends it every cycle
 *
 * Host watchdog: no complete line from the PC for HOST_TIMEOUT_MS -> auto off, heater 0.
 * The heater is also 0 at boot, so nothing is driven unless the GUI is connected.
 *   get
 */

#include <Arduino.h>
#include <Wire.h>

#define I2C_SDA 13
#define I2C_SCL 12

// ---------------- INA3221 (0x40) ----------------
#define INA3221_ADDR 0x40
#define INA3221_REG_CONFIG 0x00
#define INA3221_REG_SHUNTVOLTAGE_1 0x01
#define INA3221_REG_BUSVOLTAGE_1 0x02
#define SHUNT_RESISTANCE_OHMS 2.06

const float SHUNT_VOLTS_PER_LSB = 0.00004f; // 40uV
const float BUS_VOLTS_PER_LSB = 0.008f;     // 8mV

// ---------------- GY-906 / MLX90614 (0x5A) ----------------
#define MLX90614_ADDR 0x5A
#define MLX90614_REG_TA 0x06
#define MLX90614_REG_TOBJ1 0x07

// ---------------- Heater ----------------
#define HEATER_PIN 8
#define HEATER_PWM_FREQ_HZ 1000
#define HEATER_MAX_SAFE_TEMP_C 100.0f  // IR above this forces the heater off in every mode
#define HOST_TIMEOUT_MS 2000
#define PWM_BITS 12                   // finer than 8 bit
#define LOOP_MS 10   // sensor read + control; the PC gets a DATA line only every DATA_MS
#define DATA_MS 50
#define JW_KP 0.03f  // power PID gains while 'jw' holds: about 7-20 mW per % duty, so Kp must stay small
#define JW_KI 0.5f
// Smallest duty the 12 bit PWM can make (1 count, about 0.024 %). PID and manual never go below it while the heater is
// on; exactly 0 (pwm 0, auto 0, ALL OFF, watchdog, over-temperature) is still a real off.
#define MIN_PWM_PCT (100.0f / ((1 << PWM_BITS) - 1))

enum Src { SRC_IR, SRC_RES, SRC_POW, NUM_SRC };

struct Pid {
  float kp, ki, kd, sp;
  float integral, lastPv;
  bool hasLast;
};

Pid pid[NUM_SRC] = {
    {5.0f, 0.05f, 0.0f, 0.0f, 0, 0, false},  // IR
    {0.5f, 0.0f, 0.0f, 0.0f, 0, 0, false},   // resistance
    {0.3f, 0.5f, 0.0f, 0.0f, 0, 0, false},   // power (mW -> %: about 3 mW per % at the working point)
};
Src activeSrc = SRC_IR;
bool autoMode = false;
// "jw <mJ> <mW>": 100 % PWM until the measured power has delivered that energy, then the power PID at <mW>.
// Done here, not in the PC, so the switch is not late by the serial / GUI delay.
bool jwActive = false;
float jwTargetMj = 0, jwMj = 0, jwHoldMw = 0;  // jwMj: energy up to the last reading
float jwLastMw = 0;
uint32_t jwLastMs = 0;
bool jwHold = false;  // after the energy target: power PID for jwHoldMs, then heater off
uint32_t jwHoldMs = 30000, jwHoldEnd = 0;
float pwmPct = 0;
uint32_t lastRxMs = 0;

void setHeater(float pct) {
  pwmPct = constrain(pct, 0.0f, 100.0f);
  analogWrite(HEATER_PIN, (int)(pwmPct * ((1 << PWM_BITS) - 1) / 100.0f + 0.5f));
}

void resetPid(Pid &p) {
  p.integral = (p.ki > 0) ? 50.0f / p.ki : 0;  // start with the I term at mid range (50 %), not 0
  p.hasLast = false;
}

// Returns heater % for this sample; NAN pv = sensor lost -> off.
float runPid(Pid &p, float pv, float dt) {
  float e = p.sp - pv;

  // Derivative on measurement (no kick when the setpoint changes)
  float d = 0;
  if (p.hasLast && dt > 0) d = -(pv - p.lastPv) / dt;
  p.lastPv = pv;
  p.hasLast = true;

  // Integral with conditional anti-windup: stop integrating while the total output is
  // saturated and the error pushes further into saturation (clamping ki*I alone still winds up
  // to 100 % under a big kp*e and then overshoots).
  float prevI = p.integral;
  p.integral += e * dt;
  p.integral = (p.ki > 0) ? constrain(p.integral, 0.0f, 100.0f / p.ki) : 0;
  float out = p.kp * e + p.ki * p.integral + p.kd * d;
  if ((out > 100.0f && e > 0) || (out < 0.0f && e < 0)) {
    p.integral = prevI;
    out = p.kp * e + p.ki * p.integral + p.kd * d;
  }
  return out;
}

// ---------------- sensors ----------------
int16_t readRegister16(uint8_t i2cAddr, uint8_t reg) {
  Wire.beginTransmission(i2cAddr);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom((int)i2cAddr, 2);
  uint8_t msb = Wire.read();
  uint8_t lsb = Wire.read();
  return (int16_t)((msb << 8) | lsb);
}

void readIna3221Channel(uint8_t channel, float &busVoltage, float &current,
                        float &power, float &resistance) {
  uint8_t shuntReg = INA3221_REG_SHUNTVOLTAGE_1 + (channel - 1) * 2;
  uint8_t busReg = INA3221_REG_BUSVOLTAGE_1 + (channel - 1) * 2;

  int16_t shuntRaw = readRegister16(INA3221_ADDR, shuntReg) >> 3;
  int16_t busRaw = readRegister16(INA3221_ADDR, busReg) >> 3;

  float shuntVoltage = shuntRaw * SHUNT_VOLTS_PER_LSB;
  busVoltage = busRaw * BUS_VOLTS_PER_LSB;
  current = shuntVoltage / SHUNT_RESISTANCE_OHMS;
  power = busVoltage * current;
  resistance = (current > 0) ? busVoltage / current : NAN;
}

float readMlxTemperature(uint8_t reg) {
  Wire.beginTransmission(MLX90614_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  if (Wire.requestFrom((int)MLX90614_ADDR, 3) != 3) return NAN;  // sensor missing
  uint8_t lowByte = Wire.read();
  uint8_t highByte = Wire.read();
  Wire.read(); // PEC byte, not checked
  return ((highByte << 8) | lowByte) * 0.02f - 273.15f;
}

// ---------------- serial commands ----------------
void printCfg(int s) {
  Serial.printf("CFG %d %g %g %g %g\n", s, pid[s].kp, pid[s].ki, pid[s].kd, pid[s].sp);
}

void handleCommand(const char *line) {
  int s, n;
  float a, b, c;

  lastRxMs = millis();
  if (strcmp(line, "hb") == 0) return;
  if (sscanf(line, "pwm %f", &a) == 1 && a >= 0 && a <= 100) {
    autoMode = false;
    jwActive = jwHold = false;
    setHeater(a > 0 ? max(a, MIN_PWM_PCT) : 0);  // 0 stays a real off (ALL OFF, disconnect)
    Serial.printf("OK: pwm %g\n", pwmPct);
  } else if (sscanf(line, "auto %d", &n) == 1 && (n == 0 || n == 1)) {
    jwActive = jwHold = false;
    if (n && !autoMode) resetPid(pid[activeSrc]);
    autoMode = n;
    if (!autoMode) setHeater(0);
    Serial.printf("OK: auto %d\n", n);
  } else if (sscanf(line, "jw %f %f %f", &a, &b, &c) >= 2 && a > 0 && b > 0) {
    autoMode = false;
    jwHold = false;
    jwHoldMs = (c > 0) ? (uint32_t)(c * 1000) : 30000;
    jwActive = true;
    jwTargetMj = a;
    jwMj = 0;
    jwHoldMw = b;
    jwLastMw = 0;
    jwLastMs = millis();
    setHeater(100);
    Serial.printf("OK: jw %g mJ then %g mW for %g s\n", a, b, jwHoldMs / 1000.0f);
  } else if (sscanf(line, "src %d", &s) == 1 && s >= 0 && s < NUM_SRC) {
    activeSrc = (Src)s;
    resetPid(pid[s]);
    Serial.printf("OK: src %d\n", s);
  } else if (sscanf(line, "sp %d %f", &s, &a) == 2 && s >= 0 && s < NUM_SRC) {
    pid[s].sp = a;
    Serial.printf("OK: sp %d %g\n", s, a);
  } else if (sscanf(line, "pid %d %f %f %f", &s, &a, &b, &c) == 4 && s >= 0 &&
             s < NUM_SRC && a >= 0 && b >= 0 && c >= 0) {
    pid[s].kp = a;
    pid[s].ki = b;
    pid[s].kd = c;
    resetPid(pid[s]);
    Serial.printf("OK: pid %d %g %g %g\n", s, a, b, c);
  } else if (strncmp(line, "get", 3) == 0) {
    for (int i = 0; i < NUM_SRC; i++) printCfg(i);
    Serial.printf("MODE %d %d\n", activeSrc, autoMode ? 1 : 0);
  } else {
    Serial.println("ERR: bad command");
  }
}

void pollSerial() {
  static char buf[48];
  static uint8_t len = 0;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') {
      buf[len] = 0;
      if (len) handleCommand(buf);
      len = 0;
    } else if (len < sizeof buf - 1) {
      buf[len++] = ch;
    }
  }
}

// Energy target reached: hand over to the power PID right away, with its first output already applied
void finishJw(float mj, uint32_t ms) {
  jwActive = false;
  activeSrc = SRC_POW;
  Pid &p = pid[SRC_POW];
  p.sp = jwHoldMw;
  p.kp = JW_KP;
  p.ki = JW_KI;
  p.kd = 0;
  resetPid(p);
  // bumpless: duty that gives the hold power if P follows duty (measured at 100 %), the I term carries it
  float duty = constrain(100.0f * jwHoldMw / max(jwLastMw, 1.0f), 0.0f, 100.0f);
  p.integral = constrain((duty - p.kp * (p.sp - jwLastMw)) / p.ki, 0.0f, 100.0f / p.ki);
  autoMode = true;
  activeSrc = SRC_POW;
  setHeater(max(duty, MIN_PWM_PCT));
  jwHold = true;
  jwHoldEnd = ms + jwHoldMs;
  Serial.printf("JW %.1f %lu\n", mj, (unsigned long)ms);
}

void setup() {
  // No "while (!Serial)": the heater logic must run without a PC attached.
  Serial.begin(115200);
  Wire.begin(I2C_SDA, I2C_SCL);

  // INA3221: only channel 3 (the heater), continuous shunt+bus conversion, 1.1 ms each, averaged over 4 samples
  // (config 0x1327: CH3 only, AVG bits 11-9 = 001). One cycle = 2.2 ms * 4 = 8.8 ms, so every 10 ms loop gets a fresh
  // reading that is a mean over about 9 PWM periods; it lags the heater by roughly 5 ms.
  Wire.beginTransmission(INA3221_ADDR);
  Wire.write(INA3221_REG_CONFIG);
  Wire.write(0x13);
  Wire.write(0x27);
  Wire.endTransmission();

  analogWriteResolution(HEATER_PIN, PWM_BITS);
  analogWriteFrequency(HEATER_PIN, HEATER_PWM_FREQ_HZ);
  setHeater(0);
}

void loop() {
  static uint32_t next = millis(), lastCtrl = millis();

  // Wait out the period while listening for commands
  while ((int32_t)(millis() - next) < 0) {
    pollSerial();
    if (jwActive) {  // between readings: last power * elapsed time, checked every ms
      float est = jwMj + jwLastMw * (millis() - jwLastMs) / 1000.0f;
      if (est >= jwTargetMj) finishJw(est, millis());
    }
    delay(1);
  }
  uint32_t now = millis();
  float dt = (now - lastCtrl) / 1000.0f;
  lastCtrl = now;
  next += LOOP_MS;
  if ((int32_t)(now - next) > LOOP_MS) next = now;  // overrun

  float busVoltage, current, power, resistance;
  readIna3221Channel(3, busVoltage, current, power, resistance);
  static float ambientTemp = NAN, objectTemp = NAN;
  static uint32_t lastData = 0;
  bool dataDue = now - lastData >= DATA_MS;
  if (dataDue || (autoMode && activeSrc == SRC_IR)) {  // the IR sensor is slow anyway, skip it in the fast loop
    ambientTemp = readMlxTemperature(MLX90614_REG_TA);
    objectTemp = readMlxTemperature(MLX90614_REG_TOBJ1);
  }

  if (jwActive) {
    float mw = isnan(power) ? 0 : power * 1000.0f;
    jwMj += mw * dt;  // new reading: it replaces the estimate made since the last one
    jwLastMw = mw;
    jwLastMs = now;
    if (jwMj >= jwTargetMj) finishJw(jwMj, now);
  }
  if (autoMode) {
    float pv;
    switch (activeSrc) {
      case SRC_IR: pv = objectTemp; break;
      case SRC_RES: pv = resistance; break;
      default: pv = power * 1000.0f; break;  // SRC_POW, mW
    }
    if (!isnan(pv)) {
      setHeater(max(runPid(pid[activeSrc], pv, dt), MIN_PWM_PCT));
    } else if ((activeSrc == SRC_RES) && pid[activeSrc].sp > 0) {
      // resistance is only measurable while current flows: keep the minimum duty
      setHeater(MIN_PWM_PCT);
    } else {
      resetPid(pid[activeSrc]);
      setHeater(0);
    }
  }
  if (jwHold && now >= jwHoldEnd) {  // hold time over: heater off, tell the PC
    jwHold = false;
    autoMode = false;
    setHeater(0);
    Serial.printf("JWDONE %lu\n", (unsigned long)now);
  }
  if (!isnan(objectTemp) && objectTemp >= HEATER_MAX_SAFE_TEMP_C) setHeater(0);
  if (now - lastRxMs > HOST_TIMEOUT_MS) {  // PC gone: no PWM at all
    jwActive = jwHold = false;
    autoMode = false;
    setHeater(0);
  }

  if (!dataDue) return;
  lastData = now;
  Serial.printf("DATA %lu %.3f %.3f %.3f %.2f %.2f %.2f %.1f %d %d\n", (unsigned long)now,
                busVoltage, current * 1000.0f, power * 1000.0f, resistance, ambientTemp,
                objectTemp, pwmPct, autoMode ? 1 : 0, (int)activeSrc);
}
