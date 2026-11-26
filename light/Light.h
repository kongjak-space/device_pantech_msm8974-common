/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <android/hardware/light/2.0/ILight.h>

#include <array>
#include <mutex>
#include <string>

namespace android::hardware::light::V2_0::implementation {

enum class Model { EF56, EF63, EF65 };

class Light final : public ILight {
  public:
    explicit Light(Model model);
    bool hasBacklight() const;

    Return<Status> setLight(Type type, const LightState& state) override;
    Return<void> getSupportedTypes(getSupportedTypes_cb callback) override;

  private:
    struct Led {
        std::string brightness;
        uint32_t maxBrightness = 255;
        bool available = false;
    };

    struct RgbLed {
        Led led;
        std::string pauseLo;
        std::string pauseHi;
        std::string startIndex;
        std::string rampStep;
        std::string flags;
        std::string duty;
    };

    static Led openLed(const char* name);
    bool setButtons(uint32_t brightness);
    bool applyIndicator();
    bool setQpnp(const LightState& state);
    bool turnOffIndicator();

    Led mBacklight;
    std::array<Led, 4> mButtons;
    std::array<RgbLed, 3> mRgb;
    uint32_t mButtonBrightness = 0;
    bool mPanelOn = false;
    bool mHasButtons = false;
    bool mHasIndicator = false;
    bool mHasLpg = false;
    LightState mNotification{};
    LightState mAttention{};
    LightState mBattery{};
    LightState mApplied{};
    bool mAppliedValid = false;
    std::mutex mLock;
};

}  // namespace android::hardware::light::V2_0::implementation
