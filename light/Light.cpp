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

#include "Light.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <numeric>
#include <unistd.h>

namespace android::hardware::light::V2_0::implementation {
namespace {

bool writable(const std::string& path) {
    return access(path.c_str(), W_OK) == 0;
}

bool writeValue(const std::string& path, const char* value, size_t length) {
    base::unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_WRONLY | O_CLOEXEC)));
    if (fd < 0) {
        PLOG(ERROR) << "Open " << path;
        return false;
    }
    const ssize_t written = TEMP_FAILURE_RETRY(write(fd.get(), value, length));
    if (written != static_cast<ssize_t>(length)) {
        PLOG(ERROR) << "Write " << path;
        return false;
    }
    return true;
}

bool writeNumber(const std::string& path, uint32_t value) {
    char buffer[32];
    const int length = snprintf(buffer, sizeof(buffer), "%u\n", value);
    return writeValue(path, buffer, length);
}

uint32_t brightness(const LightState& state) {
    return (77 * ((state.color >> 16) & 255) + 150 * ((state.color >> 8) & 255) +
            29 * (state.color & 255)) >> 8;
}

uint32_t component(const LightState& state, size_t index) {
    return (state.color >> (16 - 8 * index)) & 255;
}

bool lit(const LightState& state) {
    return (state.color & 0xffffff) != 0;
}

bool flashing(const LightState& state) {
    return state.flashMode != Flash::NONE && state.flashOnMs > 0 && state.flashOffMs > 0;
}

bool equivalent(const LightState& a, const LightState& b) {
    return (a.color & 0xffffff) == (b.color & 0xffffff) && flashing(a) == flashing(b) &&
            (!flashing(a) || (a.flashOnMs == b.flashOnMs && a.flashOffMs == b.flashOffMs));
}

uint32_t scaled(uint32_t value, uint32_t maximum) {
    return static_cast<uint64_t>(value) * maximum / 255;
}

}  // namespace

Light::Led Light::openLed(const char* name) {
    Led led;
    const std::string directory = std::string("/sys/class/leds/") + name + "/";
    led.brightness = directory + "brightness";
    led.available = writable(led.brightness);
    std::ifstream maximum(directory + "max_brightness");
    uint32_t value;
    if (maximum >> value && value > 0) led.maxBrightness = value;
    return led;
}

Light::Light(Model model) : mBacklight(openLed("lcd-backlight")) {
    switch (model) {
        case Model::EF56:
            mButtons = {openLed("gpled_0"), openLed("gpled_1"), openLed("gpled_2"), openLed("gpled_3")};
            break;
        case Model::EF63:
            mButtons[0] = openLed("pan_tm_led");
            break;
        case Model::EF65:
            mButtons[0] = openLed("kpdbl_menu");
            mButtons[1] = openLed("kpdbl_back");
            break;
    }
    std::ifstream panel(mBacklight.brightness);
    uint32_t panelBrightness = 0;
    if (panel >> panelBrightness) mPanelOn = panelBrightness != 0;
    for (const auto& led : mButtons) mHasButtons |= led.available;

    constexpr const char* names[] = {"led:rgb_red", "led:rgb_green", "led:rgb_blue"};
    mHasIndicator = true;
    mHasLpg = true;
    bool directPwm = model == Model::EF56;
    for (size_t i = 0; i < mRgb.size(); ++i) {
        auto& channel = mRgb[i];
        channel.led = openLed(names[i]);
        const std::string directory = std::string("/sys/class/leds/") + names[i] + "/";
        channel.pauseLo = directory + "pause_lo";
        channel.pauseHi = directory + "pause_hi";
        channel.startIndex = directory + "start_idx";
        channel.rampStep = directory + "ramp_step_ms";
        channel.flags = directory + "lut_flags";
        channel.duty = directory + "duty_pcts";
        mHasIndicator &= channel.led.available;
        directPwm &= access((directory + "pwm_us").c_str(), F_OK) == 0;
        mHasLpg &= writable(channel.pauseLo) && writable(channel.pauseHi) &&
                writable(channel.startIndex) && writable(channel.rampStep) &&
                writable(channel.flags) && writable(channel.duty);
    }
    if (!mHasIndicator) LOG(ERROR) << "RGB indicator ABI unavailable";
}

bool Light::hasBacklight() const {
    return mBacklight.available;
}

Return<void> Light::getSupportedTypes(getSupportedTypes_cb callback) {
    hidl_vec<Type> types;
    types.resize((mBacklight.available ? 1 : 0) + (mHasButtons ? 1 : 0) + (mHasIndicator ? 3 : 0));
    size_t index = 0;
    if (mBacklight.available) types[index++] = Type::BACKLIGHT;
    if (mHasButtons) types[index++] = Type::BUTTONS;
    if (mHasIndicator) {
        types[index++] = Type::BATTERY;
        types[index++] = Type::NOTIFICATIONS;
        types[index++] = Type::ATTENTION;
    }
    callback(types);
    return Void();
}

Return<Status> Light::setLight(Type type, const LightState& state) {
    std::lock_guard<std::mutex> lock(mLock);
    bool success;
    switch (type) {
        case Type::BACKLIGHT:
            if (!mBacklight.available) return Status::LIGHT_NOT_SUPPORTED;
            if (state.brightnessMode == Brightness::LOW_PERSISTENCE) return Status::BRIGHTNESS_NOT_SUPPORTED;
            success = writeNumber(mBacklight.brightness, scaled(brightness(state), mBacklight.maxBrightness));
            if (success && mPanelOn != (brightness(state) != 0)) {
                mPanelOn = brightness(state) != 0;
                success = setButtons(mPanelOn ? mButtonBrightness : 0);
            }
            break;
        case Type::BUTTONS:
            if (!mHasButtons) return Status::LIGHT_NOT_SUPPORTED;
            mButtonBrightness = brightness(state);
            success = setButtons(mPanelOn ? mButtonBrightness : 0);
            break;
        case Type::BATTERY:
        case Type::NOTIFICATIONS:
        case Type::ATTENTION:
            if (!mHasIndicator) return Status::LIGHT_NOT_SUPPORTED;
            if (type == Type::BATTERY) mBattery = state;
            if (type == Type::NOTIFICATIONS) mNotification = state;
            if (type == Type::ATTENTION) mAttention = state;
            success = applyIndicator();
            break;
        default:
            return Status::LIGHT_NOT_SUPPORTED;
    }
    return success ? Status::SUCCESS : Status::UNKNOWN;
}

bool Light::setButtons(uint32_t value) {
    bool success = true;
    for (const auto& led : mButtons) {
        if (led.available) success &= writeNumber(led.brightness, scaled(value, led.maxBrightness));
    }
    return success;
}

bool Light::applyIndicator() {
    const LightState off{};
    const LightState& state = lit(mNotification) ? mNotification :
            lit(mAttention) ? mAttention : lit(mBattery) ? mBattery : off;
    if (mAppliedValid && equivalent(state, mApplied)) return true;
    const bool success = setQpnp(state);
    mAppliedValid = success;
    if (success) {
        mApplied = state;
    } else {
        turnOffIndicator();
    }
    return success;
}

bool Light::turnOffIndicator() {
    bool success = true;
    for (const auto& channel : mRgb) success &= writeNumber(channel.led.brightness, 0);
    return success;
}

bool Light::setQpnp(const LightState& state) {
    if (!mHasLpg) {
        if (lit(state) && flashing(state)) {
            LOG(ERROR) << "RGB PWM backend has no timed-flash ABI";
            return false;
        }
        bool success = true;
        for (size_t i = 0; i < mRgb.size(); ++i) {
            success &= writeNumber(mRgb[i].led.brightness,
                                   scaled(component(state, i), mRgb[i].led.maxBrightness));
        }
        return success;
    }
    const bool blink = lit(state) && flashing(state);
    uint32_t step = 1;
    if (blink) {
        constexpr uint32_t maxStep = 499;
        constexpr uint32_t maxPause = 8191;
        const uint32_t on = state.flashOnMs;
        const uint32_t off = state.flashOffMs;
        const uint32_t minimum = (std::max(on, off) + maxPause - 1) / maxPause;
        if (minimum > maxStep) {
            LOG(ERROR) << "LPG interval out of range";
            return false;
        }
        const uint32_t divisor = std::gcd(on, off);
        step = std::min(divisor, maxStep);
        while (step > minimum && divisor % step != 0) --step;
        step = std::max(step, minimum);
    }
    if (!turnOffIndicator()) return false;
    // The three LPG channels share one LUT; shrink before moving their slices.
    for (const auto& channel : mRgb) {
        if (!writeValue(channel.duty, "0,0\n", 4)) return false;
    }
    for (size_t i = 0; i < mRgb.size(); ++i) {
        const auto& channel = mRgb[i];
        const uint32_t percent = (component(state, i) * 100 + 127) / 255;
        char duty[32];
        const int length = snprintf(duty, sizeof(duty), "%u,%u\n", percent, blink ? 0 : percent);
        if (!writeNumber(channel.startIndex, 1 + 2 * i) ||
            !writeNumber(channel.rampStep, step) ||
            !writeNumber(channel.pauseLo, blink ? std::max(0, state.flashOnMs - int(step)) : 0) ||
            !writeNumber(channel.pauseHi, blink ? std::max(0, state.flashOffMs - int(step)) : 0) ||
            !writeNumber(channel.flags, blink ? 27 : 3) ||
            !writeValue(channel.duty, duty, length)) return false;
    }
    for (size_t i = 0; i < mRgb.size(); ++i) {
        if (!writeNumber(mRgb[i].led.brightness, component(state, i) ? mRgb[i].led.maxBrightness : 0)) return false;
    }
    return true;
}

}  // namespace android::hardware::light::V2_0::implementation
