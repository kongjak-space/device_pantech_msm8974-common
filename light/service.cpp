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
#include <hidl/HidlTransportSupport.h>

using android::hardware::light::V2_0::implementation::Light;
using android::hardware::light::V2_0::implementation::Model;

int main(int argc, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger(android::base::SYSTEM));
    Model model;
    if (argc != 2) return 1;
    const std::string name(argv[1]);
    if (name == "ef56") model = Model::EF56;
    else if (name == "ef63") model = Model::EF63;
    else if (name == "ef65") model = Model::EF65;
    else return 1;

    android::hardware::configureRpcThreadpool(1, true);
    android::sp<Light> service = new Light(model);
    if (!service->hasBacklight()) {
        LOG(ERROR) << "Backlight ABI unavailable";
        return 1;
    }
    if (service->registerAsService() != android::OK) {
        LOG(ERROR) << "Cannot register light HAL";
        return 1;
    }
    android::hardware::joinRpcThreadpool();
    return 1;
}
