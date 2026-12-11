#pragma once

#include <Arduino.h>

namespace nhos {

enum class ChargeState : uint8_t {
  NotCharging = 0,
  ChargingOrMissing,
  ChargeDone,
};

enum class ChargeProfile : uint8_t {
  Balanced = 0,
  Fast,
  UltraSlow,
  Slow,
  Extreme,
};

class PowerManager {
 public:
  void begin(const String& profileName = "balanced");
  void service(uint32_t nowMs);
  ChargeState chargeState() const;
  bool chargerDetected() const;
  bool softOffRecommended() const;
  bool supportsChargeProfiles() const;
  uint8_t lastStat0() const;
  bool applyProfile(ChargeProfile profile);
  bool applyProfileByName(const String& profileName);
  // Caps every charge profile at the battery's maximum charge current and
  // re-applies the current profile. actualMa is the resulting charge current.
  bool setChargeCeilingMa(uint16_t ceilingMa, uint16_t& actualMa);
  // Suspends charging (BQ25180 ICHG_CTRL.CHG_DIS) while VIN stays connected,
  // so the cell can relax before the fuel gauge takes an OCV reading.
  // begin() and every profile write keep the current setting; a reboot
  // always comes back charging.
  bool setChargingPaused(bool paused);
  // The USB link's hold (spec/PROTOCOL.md 9): charging stays off while a
  // host streams over the cable. Independent of the gauge's pause above;
  // charging resumes only when neither wants it off.
  bool setUsbChargeHold(bool hold);
  bool chargingPaused() const { return chargingPaused_; }
  String profileName() const;
  String statusJson() const;

  struct ChargeProfileConfig {
    ChargeProfile profile;
    const char* name;
    uint16_t chargeCurrentMa;
    uint16_t inputLimitMa;
    uint8_t inputLimitBits;
  };

 private:
  const ChargeProfileConfig& profileConfig() const;
  const ChargeProfileConfig& configForProfile(ChargeProfile profile) const;
  bool readRegister(uint8_t reg, uint8_t& value);
  bool writeRegister(uint8_t reg, uint8_t value);
  bool updateRegister(uint8_t reg, uint8_t mask, uint8_t value);
  bool readStat0(uint8_t& stat0);
  bool failProfile(const String& message);
  const char* chargeStateName() const;
  const char* chargeDetailName() const;

  ChargeState chargeState_ = ChargeState::NotCharging;
  ChargeProfile profile_ = ChargeProfile::Balanced;
  bool detected_ = false;
  bool configured_ = false;
  bool chargingPaused_ = false;  // what the charger was last set to
  bool gaugePause_ = false;
  bool usbHold_ = false;
  bool applyChargePause();
  uint16_t chargeCurrentMa_ = 250;
  uint16_t chargeCeilingMa_ = 0;  // 0 = no battery ceiling
  uint16_t inputLimitMa_ = 500;
  uint16_t vbatRegMv_ = 4200;
  uint8_t terminationPercent_ = 10;
  uint8_t prechargePercent_ = 20;
  uint8_t safetyTimerHours_ = 6;
  uint8_t stat0_ = 0;
  uint32_t lastReadMs_ = 0;
  String lastError_;
  String lastConfigError_;
};

}  // namespace nhos
