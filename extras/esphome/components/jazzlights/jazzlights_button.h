#pragma once

#include "esphome/components/button/button.h"
#include "esphome/components/jazzlights/jazzlights_component.h"
#include "esphome/core/helpers.h"

namespace esphome::jazzlights_esphome {

// Switches to the next JazzLights pattern, leaving the default pattern if we were playing it.
class JazzLightsNextButton : public button::Button, public Parented<JazzLightsComponent> {
 protected:
  void press_action() override { this->parent_->player()->HomeAssistantLightNext(); }
};

}  // namespace esphome::jazzlights_esphome
