#include <Arduino.h>

enum class ButtonEvent {
  None,
  Pressed, 
  SingleClick, 
  DoubleClick, 
  LongPress
};

struct ButtonState {
  int stableLevel;
  int lastRawLevel;
  unsigned long rawChangedAt;
  unsigned long pressedAt;
  unsigned long lastShortReleasedAt;
  bool hasShortRelease;
  bool secondPressInWindow;
  ButtonEvent pendingEvent;
};

void initButton(int buttonPin, ButtonState& state);
ButtonEvent updateButton(int buttonPin, ButtonState& state, unsigned long now);