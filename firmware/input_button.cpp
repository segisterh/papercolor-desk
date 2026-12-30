#include "input_button.h"
#include "firmware_config.h"

void initButton(int buttonPin, ButtonState& state) {
  pinMode(buttonPin, INPUT);
  const int initialButton = digitalRead(buttonPin);
  state = {initialButton, initialButton, millis(), 0, 0, false, false, ButtonEvent::None};
}

ButtonEvent updateButton(int buttonPin, ButtonState& state, unsigned long now) {
  if (state.pendingEvent != ButtonEvent::None) {
    const ButtonEvent event = state.pendingEvent;
    state.pendingEvent = ButtonEvent::None;
    return event;
  }

  const int currentLevel = digitalRead(buttonPin);
  if (currentLevel != state.lastRawLevel) {
    state.lastRawLevel = currentLevel;
    state.rawChangedAt = now;
  }
  if (now - state.lastShortReleasedAt > doubleClickMs && state.hasShortRelease == true) {
    state.hasShortRelease = false;
    return ButtonEvent::SingleClick;
  }
  if (currentLevel != state.stableLevel && now - state.rawChangedAt >= debounceMs) {
    state.stableLevel = currentLevel;
    if (currentLevel == LOW) {
      state.secondPressInWindow = false;
      state.pressedAt = now;
      if (state.hasShortRelease) {
        state.hasShortRelease = false;
        state.secondPressInWindow = true;
      }
      return ButtonEvent::Pressed;
    }
    else {
      unsigned long releasedAt = now;
      unsigned long heldMs = releasedAt - state.pressedAt;
      if (heldMs >= longPressedMs) {
        if (state.secondPressInWindow) {
          state.pendingEvent = ButtonEvent::LongPress;
          return ButtonEvent::SingleClick;
        }
        return ButtonEvent::LongPress;
      }
      else {
        if (state.secondPressInWindow) {
          return ButtonEvent::DoubleClick;
        }
        else {
          state.lastShortReleasedAt = releasedAt;
          state.hasShortRelease = true;
        }
      }
    }
  }

  return ButtonEvent::None;
}