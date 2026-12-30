#include "power_pm1.h"
#include <M5PM1.h>
#include <M5Unified.h>

static M5PM1 pm1;
static bool pm1Initialized = false;

bool readUsbPowerPresent(bool& usbPresent) {
  uint8_t rawPwrSrc = 0;
  if (M5.In_I2C.readRegister(0x6E, 0x04, &rawPwrSrc, 1, 100000)) {
    usbPresent = (rawPwrSrc & 0x01) != 0;
    return true;
  } else {
    return false;
  }
}

bool requestSystemShutdown() {
  if (!pm1Initialized) {
    return false;
  } else {
    m5pm1_err_t shutErr = pm1.shutdown();
    if (shutErr != M5PM1_OK) {
      Serial.printf("[power] shutdown failed: err=%d\n", static_cast<int>(shutErr));
      return false;
    }
    return true;
  }
}

BootDiagnostics initAndLogPowerDiagnostics() {
  BootDiagnostics diag{};
  diag.resetReason = esp_reset_reason();
  m5pm1_err_t err = pm1.begin(&M5.In_I2C);
  diag.pm1Ready = (err == M5PM1_OK);
  if (err != M5PM1_OK) {
    Serial.printf("[power] M5PM1 init failed: err=%d\n", static_cast<int>(err));
    return diag;
  }

  Serial.print("[power] ");
  Serial.printf("rst=%d ", static_cast<int>(diag.resetReason));

  uint8_t rawPwrSrc = 0;
  bool pwrOk = M5.In_I2C.readRegister(0x6E, 0x04, &rawPwrSrc, 1, 100000);
  if (pwrOk) {
    diag.pwrSrcOk = true;
    diag.pwrSrc = rawPwrSrc;
    bool usbValid = (rawPwrSrc & 0x01) != 0;
    bool batValid = (rawPwrSrc & 0x04) != 0;
    Serial.printf("pwrSrc=0x%02X(usb=%d,bat=%d) ", diag.pwrSrc, usbValid, batValid);
  } else {
    Serial.printf("pwrSrc=ERR(%d) ", pwrOk);
  }

  uint16_t vbatMv = 0;
  m5pm1_err_t vbatErr = pm1.readVbat(&vbatMv);
  if (vbatErr == M5PM1_OK) {
    diag.vbatOk = true;
    diag.vbatMv = vbatMv;
    Serial.printf("vbat=%umV ", vbatMv);
  } else {
    diag.vbatOk = false;
    Serial.printf("vbat=ERR(%d) ", static_cast<int>(vbatErr));
  }

  uint8_t wakeSrc = 0;
  m5pm1_err_t wakeErr = pm1.getWakeSource(&wakeSrc, M5PM1_CLEAN_ALL);
  if (wakeErr == M5PM1_OK) {
    diag.wakeSrcOk = true;
    diag.wakeSrc = wakeSrc;
    Serial.printf("wakeSrc=0x%02X\n", wakeSrc);
  } else {
    diag.wakeSrcOk = false;
    Serial.printf("wakeSrc=ERR(%d)\n", static_cast<int>(wakeErr));
  }

  pm1Initialized = true;
  return diag;
}
