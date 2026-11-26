/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.livedisplay@2.0-service.pantech"

#include <android-base/logging.h>
#include <hidl/HidlTransportSupport.h>
#include <livedisplay/sysfs/DisplayColorCalibration.h>
#include <vendor/lineage/livedisplay/2.0/IAdaptiveBacklight.h>
#include <vendor/lineage/livedisplay/2.0/ISunlightEnhancement.h>

#include <cstdlib>

#include "PanelMode.h"

using ::android::OK;
using ::android::sp;
using ::android::hardware::configureRpcThreadpool;
using ::android::hardware::joinRpcThreadpool;
using ::vendor::lineage::livedisplay::V2_0::IAdaptiveBacklight;
using ::vendor::lineage::livedisplay::V2_0::ISunlightEnhancement;
using ::vendor::lineage::livedisplay::V2_0::pantech::PanelMode;
using ::vendor::lineage::livedisplay::V2_0::sysfs::DisplayColorCalibration;

int main() {
    configureRpcThreadpool(1, true);

    if (DisplayColorCalibration::isSupported()) {
        sp<DisplayColorCalibration> calibration = new DisplayColorCalibration();
        if (calibration->registerAsService() != OK) {
            LOG(ERROR) << "Cannot register display color calibration";
            return EXIT_FAILURE;
        }
    }

    sp<IAdaptiveBacklight> adaptive;
    if (access("/sys/class/graphics/fb0/cabc_ctl", R_OK | W_OK) == 0) {
        adaptive = new PanelMode<IAdaptiveBacklight>("/sys/class/graphics/fb0/cabc_ctl", "on");
    } else if (access("/sys/class/graphics/fb0/acl_ctl", R_OK | W_OK) == 0) {
        adaptive = new PanelMode<IAdaptiveBacklight>("/sys/class/graphics/fb0/acl_ctl", "25", true);
    }
    if (adaptive != nullptr && adaptive->registerAsService() != OK) {
        LOG(ERROR) << "Cannot register adaptive backlight";
        return EXIT_FAILURE;
    }

    if (access("/sys/class/graphics/fb0/hbm_ctl", R_OK | W_OK) == 0) {
        sp<ISunlightEnhancement> sunlight =
                new PanelMode<ISunlightEnhancement>("/sys/class/graphics/fb0/hbm_ctl", "on");
        if (sunlight->registerAsService() != OK) {
            LOG(ERROR) << "Cannot register sunlight enhancement";
            return EXIT_FAILURE;
        }
    }

    joinRpcThreadpool();
    return EXIT_FAILURE;
}
