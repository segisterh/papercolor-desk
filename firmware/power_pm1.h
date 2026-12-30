#pragma once
#include <stdint.h>
#include <esp_system.h>

struct BootDiagnostics {
  bool pm1Ready;
  bool pwrSrcOk;
  uint8_t pwrSrc;
  bool vbatOk;
  uint16_t vbatMv;
  bool wakeSrcOk;
  uint8_t wakeSrc;
  esp_reset_reason_t resetReason;
};

BootDiagnostics initAndLogPowerDiagnostics();
bool readUsbPowerPresent(bool& usbPresent);
bool requestSystemShutdown();