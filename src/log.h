#pragma once
#include <Arduino.h>
#include "config.h"

#if DEBUG_CDC
#include "USB.h"
#include "USBCDC.h"
// main.cpp で定義する、ログ専用の CDC ポート
extern USBCDC DebugSerial;
#define LOGF(fmt, ...) DebugSerial.printf("[%7lu] " fmt "\r\n", (unsigned long)millis(), ##__VA_ARGS__)
#else
#define LOGF(...) do {} while (0)
#endif
